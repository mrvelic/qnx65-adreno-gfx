#include "android_elf_loader.h"
#include "bionic_shim.h"
#include "gsl_shim.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Minimal EGL / GLES constants so we don't depend on external Khronos headers */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef unsigned int EGLBoolean;
typedef int EGLint;
typedef unsigned int EGLenum;

#define EGL_DEFAULT_DISPLAY             ((void *)0)
#define EGL_NO_DISPLAY                  ((EGLDisplay)0)
#define EGL_NO_CONTEXT                  ((EGLContext)0)
#define EGL_NO_SURFACE                  ((EGLSurface)0)
#define EGL_NONE                        0x3038
#define EGL_RED_SIZE                    0x3024
#define EGL_GREEN_SIZE                  0x3023
#define EGL_BLUE_SIZE                   0x3022
#define EGL_ALPHA_SIZE                  0x3021
#define EGL_DEPTH_SIZE                  0x3025
#define EGL_SURFACE_TYPE                0x3033
#define EGL_PBUFFER_BIT                 0x0001
#define EGL_RENDERABLE_TYPE             0x3040
#define EGL_OPENGL_ES2_BIT              0x0004
#define EGL_OPENGL_ES3_BIT              0x0040
#define EGL_WIDTH                       0x3057
#define EGL_HEIGHT                      0x3056
#define EGL_CONTEXT_CLIENT_VERSION      0x3098
#define EGL_OPENGL_ES_API               0x30A0

#define GL_VENDOR                       0x1F00
#define GL_RENDERER                     0x1F01
#define GL_VERSION                      0x1F02
#define GL_SHADING_LANGUAGE_VERSION     0x8B8C
#define GL_COLOR_BUFFER_BIT             0x00004000
#define GL_TRIANGLES                    0x0004
#define GL_FLOAT                        0x1406
#define GL_UNSIGNED_BYTE                0x1401
#define GL_RGBA                         0x1908
#define GL_VERTEX_SHADER                0x8B31
#define GL_FRAGMENT_SHADER              0x8B30
#define GL_COMPILE_STATUS               0x8B81
#define GL_LINK_STATUS                  0x8B82

static android_dso_t *g_dso_utils = NULL;
static android_dso_t *g_dso_sc    = NULL;
static android_dso_t *g_dso_gles2 = NULL;
static android_dso_t *g_dso_egl   = NULL;

static void *const HANDLE_EGLSUB = (void *)(uintptr_t)0xCAFE0001u;

/* Minimal eglSubDriverMain for Pbuffer bring-up: libEGL_adreno.so auto-fills
 * all other slots from its built-in defaultFuncs table! */
static int stub_subdriver_init_display(void *subdrv, void *native_dpy, int a, int b)
{
   (void)subdrv; (void)native_dpy; (void)a; (void)b;
   fprintf(stderr, "qnx_eglsub: InitializeDisplay(native_dpy=%p, %d, %d) -> 1\n",
           native_dpy, a, b);
   return 1;
}

static int qnx_stub_eglSubDriverMain(uint32_t *drv)
{
   if (!drv || drv[0] != 0x01335241u) {
      fprintf(stderr, "qnx_eglsub: eglSubDriverMain version mismatch (got 0x%x)\n",
              drv ? drv[0] : 0u);
      return 0;
   }
   drv[2] = 0;
   drv[3] = 0x3000u; /* EGL_SUCCESS */
   drv[5] = (uint32_t)(uintptr_t)stub_subdriver_init_display;
   fprintf(stderr, "qnx_eglsub: eglSubDriverMain() -> 1 (defaultFuncs fallback)\n");
   return 1;
}

static void *hook_lib_open(const char *name)
{
   if (!name)
      return NULL;
   fprintf(stderr, "shim_dl: open('%s')\n", name);
   if (strstr(name, "eglsubAndroid"))
      return HANDLE_EGLSUB;
   if (strstr(name, "libGLESv2_adreno"))
      return g_dso_gles2;
   return NULL;
}

static void *hook_lib_sym(void *handle, const char *sym)
{
   if (!handle || !sym)
      return NULL;
   if (handle == HANDLE_EGLSUB) {
      if (strcmp(sym, "eglSubDriverMain") == 0)
         return (void *)(uintptr_t)qnx_stub_eglSubDriverMain;
      return NULL;
   }
   if (handle == g_dso_gles2)
      return android_elf_dlsym(g_dso_gles2, sym);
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
   /* Priority: 1. Real QNX GSL + Qualcomm OS layer, 2. Bionic/C++ shim */
   void *p = gsl_shim_resolve(name);
   if (p)
      return p;
   return bionic_shim_resolve(name, ctx);
}

static const char *kTriVS =
   "#version 300 es\n"
   "layout(location = 0) in vec2 aPos;\n"
   "layout(location = 1) in vec4 aCol;\n"
   "out vec4 vCol;\n"
   "void main() {\n"
   "   vCol = aCol;\n"
   "   gl_Position = vec4(aPos, 0.0, 1.0);\n"
   "}\n";

static const char *kTriFS =
   "#version 300 es\n"
   "precision mediump float;\n"
   "in vec4 vCol;\n"
   "out vec4 oCol;\n"
   "void main() {\n"
   "   oCol = vCol;\n"
   "}\n";

int main(int argc, char **argv)
{
   const char *dir = (argc > 1) ? argv[1] : "/ramdisk/adreno_v127";
   char path[512];

   printf("=== Phase-1A: Android V@127.0 libEGL+libGLESv2 Real Adreno 320 Render Test ===\n");
   fflush(stdout);

   bionic_shim_init();
   bionic_shim_set_dl_hooks(hook_dlopen, hook_lib_sym, hook_lib_close);
   gsl_shim_set_lib_hooks(hook_lib_open, hook_lib_sym, hook_lib_close);

   if (gsl_shim_init() != 0) {
      fprintf(stderr, "FAIL: gsl_shim_init failed\n");
      return 1;
   }

   /* Load all 4 Android V@127.0 libraries in dependency order */
   snprintf(path, sizeof(path), "%s/libadreno_utils.so", dir);
   g_dso_utils = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_utils) return 2;

   snprintf(path, sizeof(path), "%s/libsc-a3xx.so", dir);
   g_dso_sc = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_sc) return 3;

   snprintf(path, sizeof(path), "%s/libGLESv2_adreno.so", dir);
   g_dso_gles2 = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_gles2) return 4;

   snprintf(path, sizeof(path), "%s/libEGL_adreno.so", dir);
   g_dso_egl = android_elf_load(path, combined_resolver, NULL);
   if (!g_dso_egl) return 5;

   printf("[1] All 4 Android V@127.0 DSOs loaded cleanly!\n");
   fflush(stdout);

   /* Resolve EGL functions from libEGL_adreno.so */
   typedef EGLDisplay (*pfn_eglGetDisplay)(void *);
   typedef EGLBoolean (*pfn_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
   typedef EGLBoolean (*pfn_eglBindAPI)(EGLenum);
   typedef EGLBoolean (*pfn_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
   typedef EGLSurface (*pfn_eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
   typedef EGLContext (*pfn_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
   typedef EGLBoolean (*pfn_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
   typedef EGLint     (*pfn_eglGetError)(void);
   typedef EGLBoolean (*pfn_eglDestroyContext)(EGLDisplay, EGLContext);
   typedef EGLBoolean (*pfn_eglDestroySurface)(EGLDisplay, EGLSurface);
   typedef EGLBoolean (*pfn_eglTerminate)(EGLDisplay);

   #define RESOLVE_EGL(fn) pfn_##fn fn = (pfn_##fn)android_elf_dlsym(g_dso_egl, #fn); \
      if (!fn) { fprintf(stderr, "missing EGL sym %s\n", #fn); return 6; }

   RESOLVE_EGL(eglGetDisplay);
   RESOLVE_EGL(eglInitialize);
   RESOLVE_EGL(eglBindAPI);
   RESOLVE_EGL(eglChooseConfig);
   RESOLVE_EGL(eglCreatePbufferSurface);
   RESOLVE_EGL(eglCreateContext);
   RESOLVE_EGL(eglMakeCurrent);
   RESOLVE_EGL(eglGetError);
   RESOLVE_EGL(eglDestroyContext);
   RESOLVE_EGL(eglDestroySurface);
   RESOLVE_EGL(eglTerminate);

   /* Resolve GL functions from libGLESv2_adreno.so */
   typedef const unsigned char *(*pfn_glGetString)(uint32_t);
   typedef uint32_t (*pfn_glGetError)(void);
   typedef void (*pfn_glViewport)(int, int, int, int);
   typedef void (*pfn_glClearColor)(float, float, float, float);
   typedef void (*pfn_glClear)(uint32_t);
   typedef void (*pfn_glFinish)(void);
   typedef void (*pfn_glReadPixels)(int, int, int, int, uint32_t, uint32_t, void *);
   typedef uint32_t (*pfn_glCreateShader)(uint32_t);
   typedef void (*pfn_glShaderSource)(uint32_t, int, const char *const *, const int *);
   typedef void (*pfn_glCompileShader)(uint32_t);
   typedef void (*pfn_glGetShaderiv)(uint32_t, uint32_t, int *);
   typedef uint32_t (*pfn_glCreateProgram)(void);
   typedef void (*pfn_glAttachShader)(uint32_t, uint32_t);
   typedef void (*pfn_glLinkProgram)(uint32_t);
   typedef void (*pfn_glGetProgramiv)(uint32_t, uint32_t, int *);
   typedef void (*pfn_glUseProgram)(uint32_t);
   typedef void (*pfn_glEnableVertexAttribArray)(uint32_t);
   typedef void (*pfn_glVertexAttribPointer)(uint32_t, int, uint32_t, unsigned char, int, const void *);
   typedef void (*pfn_glDrawArrays)(uint32_t, int, int);

   #define RESOLVE_GL(fn) pfn_##fn fn = (pfn_##fn)android_elf_dlsym(g_dso_gles2, #fn); \
      if (!fn) { fprintf(stderr, "missing GL sym %s\n", #fn); return 7; }

   RESOLVE_GL(glGetString);
   RESOLVE_GL(glGetError);
   RESOLVE_GL(glViewport);
   RESOLVE_GL(glClearColor);
   RESOLVE_GL(glClear);
   RESOLVE_GL(glFinish);
   RESOLVE_GL(glReadPixels);
   RESOLVE_GL(glCreateShader);
   RESOLVE_GL(glShaderSource);
   RESOLVE_GL(glCompileShader);
   RESOLVE_GL(glGetShaderiv);
   RESOLVE_GL(glCreateProgram);
   RESOLVE_GL(glAttachShader);
   RESOLVE_GL(glLinkProgram);
   RESOLVE_GL(glGetProgramiv);
   RESOLVE_GL(glUseProgram);
   RESOLVE_GL(glEnableVertexAttribArray);
   RESOLVE_GL(glVertexAttribPointer);
   RESOLVE_GL(glDrawArrays);

   /* Step 2: EGL init + Pbuffer + GLES 3.0 context */
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   printf("[2] eglGetDisplay -> %p (err=0x%x)\n", dpy, eglGetError());
   fflush(stdout);
   if (dpy == EGL_NO_DISPLAY) return 10;

   EGLint maj = 0, min = 0;
   if (!eglInitialize(dpy, &maj, &min)) {
      fprintf(stderr, "FAIL: eglInitialize err=0x%x\n", eglGetError());
      return 11;
   }
   printf("    eglInitialize PASS: EGL %d.%d\n", maj, min);
   fflush(stdout);

   eglBindAPI(EGL_OPENGL_ES_API);

   const EGLint cfg_attr[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 24,
      EGL_NONE
   };
   EGLConfig cfg = NULL;
   EGLint ncfg = 0;
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
      fprintf(stderr, "FAIL: eglChooseConfig ncfg=%d err=0x%x\n", ncfg, eglGetError());
      return 12;
   }
   printf("    eglChooseConfig PASS: cfg=%p (ncfg=%d)\n", cfg, ncfg);

   const EGLint pb_attr[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   if (surf == EGL_NO_SURFACE) {
      fprintf(stderr, "FAIL: eglCreatePbufferSurface err=0x%x\n", eglGetError());
      return 13;
   }
   printf("    eglCreatePbufferSurface(64x64) PASS: surf=%p\n", surf);

   const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT) {
      fprintf(stderr, "FAIL: eglCreateContext(GLES3) err=0x%x\n", eglGetError());
      return 14;
   }
   printf("    eglCreateContext(GLES3) PASS: ctx=%p\n", ctx);
   fflush(stdout);

   if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "FAIL: eglMakeCurrent err=0x%x\n", eglGetError());
      return 15;
   }
   printf("[3] eglMakeCurrent PASS!\n");
   printf("    GL_VENDOR:   %s\n", (const char *)glGetString(GL_VENDOR));
   printf("    GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
   printf("    GL_VERSION:  %s\n", (const char *)glGetString(GL_VERSION));
   printf("    GL_SL:       %s\n", (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
   fflush(stdout);

   /* Step 3: Clear + Draw solid red triangle on real Adreno 320 GPU + glReadPixels! */
   glViewport(0, 0, 64, 64);
   glClearColor(0.25f, 0.50f, 0.75f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);

   uint32_t vs = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(vs, 1, &kTriVS, NULL);
   glCompileShader(vs);
   int vs_ok = 0; glGetShaderiv(vs, GL_COMPILE_STATUS, &vs_ok);

   uint32_t fs = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(fs, 1, &kTriFS, NULL);
   glCompileShader(fs);
   int fs_ok = 0; glGetShaderiv(fs, GL_COMPILE_STATUS, &fs_ok);

   uint32_t prog = glCreateProgram();
   glAttachShader(prog, vs);
   glAttachShader(prog, fs);
   glLinkProgram(prog);
   int link_ok = 0; glGetProgramiv(prog, GL_LINK_STATUS, &link_ok);
   printf("[4] Shader compile/link: vs_ok=%d fs_ok=%d link_ok=%d glErr=0x%x\n",
          vs_ok, fs_ok, link_ok, glGetError());
   fflush(stdout);

   /* Draw a bright green triangle covering the center of the 64x64 pbuffer */
   static const float verts[3][2] = {
      {  0.0f,  0.6f },
      { -0.6f, -0.6f },
      {  0.6f, -0.6f },
   };
   static const float cols[3][4] = {
      { 0.0f, 1.0f, 0.0f, 1.0f },
      { 0.0f, 1.0f, 0.0f, 1.0f },
      { 0.0f, 1.0f, 0.0f, 1.0f },
   };
   glUseProgram(prog);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, verts);
   glVertexAttribPointer(1, 4, GL_FLOAT, 0, 0, cols);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glFinish();

   uint8_t px[64 * 64 * 4];
   memset(px, 0xaa, sizeof(px));
   glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, px);

   /* Corner pixel (2,2) should be clear color ~(64, 128, 191, 255)
    * Center pixel (32,32) should be green triangle ~(0, 255, 0, 255) */
   uint8_t *bg = &px[(2 * 64 + 2) * 4];
   uint8_t *fg = &px[(32 * 64 + 32) * 4];
   printf("[5] glReadPixels PASS! glErr=0x%x\n", glGetError());
   printf("    Corner (2,2)   RGBA = (%u, %u, %u, %u)  [expect ~(64, 128, 191, 255)]\n",
          bg[0], bg[1], bg[2], bg[3]);
   printf("    Center (32,32) RGBA = (%u, %u, %u, %u)  [expect ~(0, 255, 0, 255)]\n",
          fg[0], fg[1], fg[2], fg[3]);

   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);

   if (bg[0] >= 58 && bg[0] <= 70 && bg[1] >= 122 && bg[1] <= 134 && bg[2] >= 185 && bg[2] <= 198 &&
       fg[0] <= 5 && fg[1] >= 250 && fg[2] <= 5) {
      printf("\n=== PHASE-1A: REAL ADRENO 320 HARDWARE RENDER PASS!! ===\n");
      return 0;
   }
   printf("\n=== PHASE-1A: PIXEL MISMATCH (check output above) ===\n");
   return 20;
}
