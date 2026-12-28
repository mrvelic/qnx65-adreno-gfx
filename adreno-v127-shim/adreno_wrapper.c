#include "android_elf_loader.h"
#include "bionic_shim.h"
#include "gsl_shim.h"
#include "qnx_eglsub_screen.h"
#include "adreno_trampolines_table.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void *g_adreno_tramp_ptrs[ADRENO_TRAMP_COUNT];

static android_dso_t *g_dso_utils = NULL;
static android_dso_t *g_dso_sc    = NULL;
static android_dso_t *g_dso_gles2 = NULL;
static android_dso_t *g_dso_egl   = NULL;

typedef void *(*pfn_eglCreatePbufferSurface)(void *dpy, void *cfg, const int *attribs);
typedef const unsigned char *(*pfn_glGetString)(unsigned int name);
typedef void *(*pfn_eglGetProcAddress)(const char *procname);

static pfn_eglCreatePbufferSurface g_real_eglCreatePbufferSurface = NULL;
static pfn_glGetString g_real_glGetString = NULL;
static pfn_eglGetProcAddress g_real_eglGetProcAddress = NULL;
static int g_force_gles2 = 0;

/* Sanitize EGL_DONT_CARE (-1) width/height passed by QNX dEQP pbuffer harness. */
static void *wrap_eglCreatePbufferSurface(void *dpy, void *cfg, const int *attribs)
{
   if (!g_real_eglCreatePbufferSurface)
      return NULL;
   if (attribs) {
      int needs_fix = 0;
      int n = 0;
      while (n < 62 && attribs[n] != 0x3038 /* EGL_NONE */) {
         if ((attribs[n] == 0x3057 /* EGL_WIDTH */ || attribs[n] == 0x3056 /* EGL_HEIGHT */) &&
             attribs[n + 1] == -1) {
            needs_fix = 1;
         }
         n += 2;
      }
      if (needs_fix) {
         int copy[64];
         for (int i = 0; i < n; i += 2) {
            copy[i] = attribs[i];
            int val = attribs[i + 1];
            if ((copy[i] == 0x3057 || copy[i] == 0x3056) && val == -1)
               val = 64;
            copy[i + 1] = val;
         }
         copy[n] = 0x3038;
         return g_real_eglCreatePbufferSurface(dpy, cfg, copy);
      }
   }
   return g_real_eglCreatePbufferSurface(dpy, cfg, attribs);
}

static const unsigned char *wrap_glGetString(unsigned int name)
{
   if (g_force_gles2) {
      if (name == 0x1F02u /* GL_VERSION */)
         return (const unsigned char *)"OpenGL ES 2.0 V@127.0 AU@";
      if (name == 0x8B8Cu /* GL_SHADING_LANGUAGE_VERSION */)
         return (const unsigned char *)"OpenGL ES GLSL ES 1.00";
   }
   return g_real_glGetString ? g_real_glGetString(name) : NULL;
}

static void *wrap_eglGetProcAddress(const char *procname)
{
   void *fn;
   if (procname) {
      if (strcmp(procname, "glGetString") == 0)
         return (void *)(uintptr_t)wrap_glGetString;
      if (strcmp(procname, "eglCreatePbufferSurface") == 0)
         return (void *)(uintptr_t)wrap_eglCreatePbufferSurface;
      if (strcmp(procname, "eglGetProcAddress") == 0)
         return (void *)(uintptr_t)wrap_eglGetProcAddress;
   }
   fn = g_real_eglGetProcAddress ? g_real_eglGetProcAddress(procname) : NULL;
   if (!fn && procname) {
      /* Android V@127.0 libEGL_adreno.so lacks EGL_KHR_get_all_proc_addresses
       * and returns NULL for core GLES2/3 and EGL 1.4 entry points. Fall back
       * to direct ELF symbol lookup so libretro cores using eglGetProcAddress()
       * resolve core functions cleanly. */
      if (strncmp(procname, "egl", 3) == 0) {
         if (g_dso_egl)
            fn = android_elf_dlsym(g_dso_egl, procname);
         if (!fn && g_dso_gles2)
            fn = android_elf_dlsym(g_dso_gles2, procname);
      } else {
         if (g_dso_gles2)
            fn = android_elf_dlsym(g_dso_gles2, procname);
         if (!fn && g_dso_egl)
            fn = android_elf_dlsym(g_dso_egl, procname);
      }
   }
   return fn;
}

static void *const HANDLE_EGLSUB = (void *)(uintptr_t)0xCAFE0001u;

static void adreno_unimpl_trap(void)
{
   fprintf(stderr, "qnx_adreno: FATAL called uninitialized GL/EGL trampoline!\n");
   abort();
}

static void *hook_lib_open(const char *name)
{
   if (!name)
      return NULL;
   if (strstr(name, "eglsubAndroid"))
      return HANDLE_EGLSUB;
   if (strstr(name, "libGLESv2_adreno"))
      return g_dso_gles2;
   if (strstr(name, "libEGL_adreno"))
      return g_dso_egl;
   if (strstr(name, "libsc-a3xx"))
      return g_dso_sc;
   if (strstr(name, "libadreno_utils"))
      return g_dso_utils;
   return NULL;
}

static void *hook_lib_sym(void *handle, const char *sym)
{
   if (!handle || !sym)
      return NULL;
   if (handle == HANDLE_EGLSUB) {
      if (strcmp(sym, "eglSubDriverMain") == 0)
         return (void *)(uintptr_t)qnx_screen_eglSubDriverMain;
      return NULL;
   }
   if (handle == g_dso_gles2 || handle == g_dso_egl ||
       handle == g_dso_sc || handle == g_dso_utils) {
      return android_elf_dlsym((const android_dso_t *)handle, sym);
   }
   return NULL;
}

static int hook_lib_close(void *handle)
{
   (void)handle;
   return 0;
}

static void *hook_dlopen(const char *name, int flags)
{
   (void)flags;
   return hook_lib_open(name);
}

static void *combined_resolver(const char *name, void *ctx)
{
   void *p = gsl_shim_resolve(name);
   if (p)
      return p;
   return bionic_shim_resolve(name, ctx);
}

static const char *find_adreno_dir(void)
{
   const char *env = getenv("QFD_ADRENO_DIR");
   if (env && *env)
      return env;

   static char self_dir[512];
   Dl_info dli;
   if (dladdr((void *)(uintptr_t)find_adreno_dir, &dli) && dli.dli_fname) {
      const char *slash = strrchr(dli.dli_fname, '/');
      if (slash && (size_t)(slash - dli.dli_fname) < sizeof(self_dir) - 32) {
         size_t len = (size_t)(slash - dli.dli_fname);
         memcpy(self_dir, dli.dli_fname, len);
         self_dir[len] = '\0';
         char probe[544];
         snprintf(probe, sizeof(probe), "%s/libGLESv2_adreno.so", self_dir);
         if (access(probe, R_OK) == 0)
            return self_dir;
      }
   }

   static const char *const candidates[] = {
      "/ramdisk/adreno_v127",
      "/opt/adreno_v127",
   };
   char probe[512];
   for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
      snprintf(probe, sizeof(probe), "%s/libGLESv2_adreno.so", candidates[i]);
      if (access(probe, R_OK) == 0)
         return candidates[i];
   }
   return candidates[0];
}

__attribute__((constructor))
static void adreno_shim_bootstrap(void)
{
   for (int i = 0; i < ADRENO_TRAMP_COUNT; i++)
      g_adreno_tramp_ptrs[i] = (void *)(uintptr_t)adreno_unimpl_trap;

   const char *dir = find_adreno_dir();
   fprintf(stderr, "qnx_adreno: bootstrapping Android V@127.0 shim from '%s'\n", dir);

   bionic_shim_init();
   bionic_shim_set_dl_hooks(hook_dlopen, hook_lib_sym, hook_lib_close);
   gsl_shim_set_lib_hooks(hook_lib_open, hook_lib_sym, hook_lib_close);

   if (gsl_shim_init() != 0) {
      fprintf(stderr, "qnx_adreno: FATAL gsl_shim_init failed\n");
      return;
   }

   char path[512];
   snprintf(path, sizeof(path), "%s/libadreno_utils.so", dir);
   g_dso_utils = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_utils) return;

   snprintf(path, sizeof(path), "%s/libsc-a3xx.so", dir);
   g_dso_sc = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_sc) return;

   snprintf(path, sizeof(path), "%s/libGLESv2_adreno.so", dir);
   g_dso_gles2 = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_gles2) return;

   snprintf(path, sizeof(path), "%s/libEGL_adreno.so", dir);
   g_dso_egl = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_egl) return;

   const char *fg2 = getenv("QFD_FORCE_GLES2");
   g_force_gles2 = (fg2 && strcmp(fg2, "1") == 0);

   int resolved = 0;
   for (int i = 0; i < ADRENO_TRAMP_COUNT; i++) {
      const android_dso_t *src = g_adreno_tramp_descs[i].is_gles ? g_dso_gles2 : g_dso_egl;
      void *addr = android_elf_dlsym(src, g_adreno_tramp_descs[i].name);
      if (addr) {
         if (strcmp(g_adreno_tramp_descs[i].name, "eglCreatePbufferSurface") == 0) {
            g_real_eglCreatePbufferSurface = (pfn_eglCreatePbufferSurface)(uintptr_t)addr;
            addr = (void *)(uintptr_t)wrap_eglCreatePbufferSurface;
         } else if (strcmp(g_adreno_tramp_descs[i].name, "glGetString") == 0) {
            g_real_glGetString = (pfn_glGetString)(uintptr_t)addr;
            addr = (void *)(uintptr_t)wrap_glGetString;
         } else if (strcmp(g_adreno_tramp_descs[i].name, "eglGetProcAddress") == 0) {
            g_real_eglGetProcAddress = (pfn_eglGetProcAddress)(uintptr_t)addr;
            addr = (void *)(uintptr_t)wrap_eglGetProcAddress;
         }
         g_adreno_tramp_ptrs[i] = addr;
         resolved++;
      } else {
         fprintf(stderr, "qnx_adreno: WARN missing export %s\n", g_adreno_tramp_descs[i].name);
      }
   }

   fprintf(stderr, "qnx_adreno: READY (%d/%d EGL+GLES3 entrypoints bound)\n",
           resolved, ADRENO_TRAMP_COUNT);
}
