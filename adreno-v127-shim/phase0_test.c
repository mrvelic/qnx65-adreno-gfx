#include "android_elf_loader.h"
#include "bionic_shim.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

/* Extracted from libsc-a3xx.so / libGLESv2_adreno.so disassembly */
typedef uint32_t (*sc_get_isa_fn)(uint32_t chip_family);
typedef uint32_t (*calc_hash_fn)(const char *src);
typedef void *(*compile_shader_fn)(int shader_type,
                                   const char *src,
                                   int src_len,
                                   char *info_log,
                                   int info_log_max_len,
                                   const void *compiler_opts,
                                   const void *hw_limits);
typedef void (*free_shader_fn)(void *shader_obj);
typedef void (*free_linker_fn)(void *linker_data);
typedef void (*release_compiler_fn)(void);
typedef int (*link_shaders_fn)(void **out_linker_data,
                               char *info_log,
                               int info_log_max_len,
                               void **out_vs_hw,
                               void **out_fs_hw,
                               void *arg5,
                               void *arg6,
                               void *arg7,
                               void *arg8,
                               void *vs_obj,
                               void *fs_obj,
                               const void *compiler_opts,
                               const void *hw_limits,
                               const void *tf_info,
                               const void *ctx_info,
                               const void *extra_info);

typedef int (*oxili_padded_w_fn)(int width, int bpp, int samples, int tile_mode, int raster_mode);

/* Matches fields read by libsc-a3xx.so @ 0x10d6f4 (sh_compiler_init) */
struct sh_hw_limits {
   uint32_t gpu_family;           /* +0x00: 3 -> Oxili (A3xx, code 30) */
   uint32_t pad04[2];             /* +0x04..+0x08 */
   uint32_t max_vertex_attribs;   /* +0x0c */
   uint32_t max_vertex_tex_units; /* +0x10 */
   uint32_t pad14[2];             /* +0x14..+0x18 */
   uint32_t max_varying_vectors;  /* +0x1c */
   uint32_t max_frag_tex_units;   /* +0x20 */
   uint32_t pad24[3];             /* +0x24..+0x2c */
   uint32_t max_vs_uniforms;      /* +0x30 (divided by 4 internally) */
   uint32_t max_fs_uniforms;      /* +0x34 (divided by 4 internally) */
   uint32_t max_combined_tex;     /* +0x38 */
   uint32_t max_draw_buffers;     /* +0x3c */
   uint32_t pad40[240];           /* up to 1024 bytes */
};

static const char *kTestVS =
   "#version 300 es\n"
   "layout(location = 0) in vec4 aPos;\n"
   "layout(location = 1) in vec2 aUv;\n"
   "uniform mat4 uMvp;\n"
   "out vec2 vUv;\n"
   "void main() {\n"
   "   vUv = aUv;\n"
   "   gl_Position = uMvp * aPos;\n"
   "}\n";

static const char *kTestFS =
   "#version 300 es\n"
   "precision mediump float;\n"
   "uniform sampler2D uTex;\n"
   "uniform vec4 uColor;\n"
   "in vec2 vUv;\n"
   "out vec4 oColor;\n"
   "void main() {\n"
   "   vec4 t = texture(uTex, vUv);\n"
   "   oColor = t * uColor;\n"
   "}\n";

static const char *kTestES2FS =
   "precision mediump float;\n"
   "uniform sampler2D uTex;\n"
   "varying vec2 vUv;\n"
   "void main() {\n"
   "   gl_FragColor = texture2D(uTex, vUv);\n"
   "}\n";

int main(int argc, char **argv)
{
   const char *dir = (argc > 1) ? argv[1] : "/tmp/adreno_v127";
   char path_utils[512];
   char path_sc[512];
   snprintf(path_utils, sizeof(path_utils), "%s/libadreno_utils.so", dir);
   snprintf(path_sc, sizeof(path_sc), "%s/libsc-a3xx.so", dir);

   bionic_shim_init();

   printf("=== Phase-0 Spike: Android Adreno 320 V@127.0 on QNX 6.5.0 ===\n");

   /* Step 1: Load libadreno_utils.so (standard DT_REL, 0 INIT_ARRAY) */
   printf("\n[1] Loading %s...\n", path_utils);
   android_dso_t *dso_utils = android_elf_load(path_utils, bionic_shim_resolve, NULL);
   if (!dso_utils) {
      fprintf(stderr, "FAIL: could not load libadreno_utils.so\n");
      return 1;
   }

   oxili_padded_w_fn padded_w =
      (oxili_padded_w_fn)android_elf_dlsym(dso_utils, "oxili_get_padded_width");
   if (padded_w) {
      int pw = padded_w(1024, 4, 1, 0, 0);
      printf("    oxili_get_padded_width(1024, 4, 1, 0, 0) = %d\n", pw);
   } else {
      printf("    WARN: oxili_get_padded_width not found\n");
   }

   /* Step 2: Load libsc-a3xx.so (4.5 MB, APS2 packed relocs, 144 INIT_ARRAY ctors) */
   printf("\n[2] Loading %s...\n", path_sc);
   uint64_t t0 = now_us();
   android_dso_t *dso_sc = android_elf_load(path_sc, bionic_shim_resolve, NULL);
   uint64_t t1 = now_us();
   if (!dso_sc) {
      fprintf(stderr, "FAIL: could not load libsc-a3xx.so\n");
      return 2;
   }
   printf("    Loaded + ran 144 static constructors in %.2f ms!\n",
          (double)(t1 - t0) / 1000.0);

   /* Step 3: Probe trivial functions */
   sc_get_isa_fn get_isa = (sc_get_isa_fn)android_elf_dlsym(dso_sc, "SCGetInstructionSet");
   calc_hash_fn calc_hash = (calc_hash_fn)android_elf_dlsym(dso_sc, "__calc_shader_source_hash");
   compile_shader_fn compile_sh =
      (compile_shader_fn)android_elf_dlsym(dso_sc, "__compile_shader_source");
   free_shader_fn free_sh =
      (free_shader_fn)android_elf_dlsym(dso_sc, "__free_shader_object");
   link_shaders_fn link_sh =
      (link_shaders_fn)android_elf_dlsym(dso_sc, "__link_shaders");
   free_linker_fn free_link =
      (free_linker_fn)android_elf_dlsym(dso_sc, "__free_linker_data");
   release_compiler_fn rel_comp =
      (release_compiler_fn)android_elf_dlsym(dso_sc, "__release_glsl_compiler");

   printf("\n[3] Resolved symbols: get_isa=%p calc_hash=%p compile=%p link=%p free=%p\n",
          (void *)(uintptr_t)get_isa, (void *)(uintptr_t)calc_hash,
          (void *)(uintptr_t)compile_sh, (void *)(uintptr_t)link_sh,
          (void *)(uintptr_t)free_sh);

   if (get_isa) {
      printf("    SCGetInstructionSet(55)=%u (expect 15), SCGetInstructionSet(100)=%u (expect 16)\n",
             get_isa(55), get_isa(100));
   }
   if (calc_hash) {
      printf("    __calc_shader_source_hash(VS) = 0x%08x\n", calc_hash(kTestVS));
      printf("    __calc_shader_source_hash(FS) = 0x%08x\n", calc_hash(kTestFS));
   }

   /* Step 4: Compile real GLSL ES 3.0 & ES 2.0 shaders through Android V@127.0 libsc-a3xx.so! */
   if (compile_sh && free_sh) {
      uint32_t compiler_opts[64];
      memset(compiler_opts, 0, sizeof(compiler_opts));

      struct sh_hw_limits limits;
      memset(&limits, 0, sizeof(limits));
      limits.gpu_family = 3; /* Oxili A3xx -> internal chip code 30 */
      limits.pad04[0] = 32;  /* +0x04 */
      limits.pad04[1] = 1;   /* +0x08 */
      limits.max_vertex_attribs = 16;   /* +0x0c */
      limits.max_vertex_tex_units = 16; /* +0x10 */
      limits.pad14[0] = 16;             /* +0x14 */
      limits.pad14[1] = 16;             /* +0x18 */
      limits.max_varying_vectors = 16;  /* +0x1c */
      limits.max_frag_tex_units = 16;   /* +0x20 */
      limits.pad24[0] = 224;            /* +0x24 -> [r8, #792] max const regs (<=272, >=1) */
      limits.pad24[1] = 256;            /* +0x28 */
      limits.pad24[2] = 256;            /* +0x2c */
      limits.max_vs_uniforms = 1024;
      limits.max_fs_uniforms = 1024;
      limits.max_combined_tex = 32;
      limits.max_draw_buffers = 4;

      char info_log[1024];

      printf("\n[4] Compiling GLSL ES 3.00 vertex shader...\n");
      memset(info_log, 0, sizeof(info_log));
      t0 = now_us();
      void *vs_obj = compile_sh(0, kTestVS, (int)strlen(kTestVS),
                                info_log, sizeof(info_log),
                                compiler_opts, &limits);
      t1 = now_us();
      printf("    VS compile: obj=%p time=%.2f ms log='%s'\n",
             vs_obj, (double)(t1 - t0) / 1000.0, info_log);

      printf("\n[5] Compiling GLSL ES 3.00 fragment shader...\n");
      memset(info_log, 0, sizeof(info_log));
      t0 = now_us();
      void *fs_obj = compile_sh(1, kTestFS, (int)strlen(kTestFS),
                                info_log, sizeof(info_log),
                                compiler_opts, &limits);
      t1 = now_us();
      printf("    FS compile: obj=%p time=%.2f ms log='%s'\n",
             fs_obj, (double)(t1 - t0) / 1000.0, info_log);

      printf("\n[6] Compiling GLSL ES 1.00 fragment shader...\n");
      memset(info_log, 0, sizeof(info_log));
      t0 = now_us();
      void *fs2_obj = compile_sh(1, kTestES2FS, (int)strlen(kTestES2FS),
                                 info_log, sizeof(info_log),
                                 compiler_opts, &limits);
      t1 = now_us();
      printf("    ES2 FS compile: obj=%p time=%.2f ms log='%s'\n",
             fs2_obj, (double)(t1 - t0) / 1000.0, info_log);

      printf("\n[7] Compiling intentionally broken shader (error log test)...\n");
      const char *bad_src = "void main() { undeclared_var = 1; }\n";
      memset(info_log, 0, sizeof(info_log));
      void *bad_obj = compile_sh(1, bad_src, (int)strlen(bad_src),
                                 info_log, sizeof(info_log),
                                 compiler_opts, &limits);
      printf("    Bad shader compile: obj=%p log='%s'\n", bad_obj, info_log);
      if (bad_obj) free_sh(bad_obj);

      int link_ok = 0;
      if (link_sh && vs_obj && fs_obj) {
         printf("\n[8] Linking ES 3.00 VS+FS (full LLVM Oxili A320 backend codegen)...\n");
         fflush(stdout);
         void *linker_data = NULL;
         static uint32_t vs_hw[1024];
         static uint32_t fs_hw[1024];
         static uint32_t tf_info[1024];
         static uint32_t ctx_info[1024];
         static uint32_t extra_info[128];
         memset(vs_hw, 0, sizeof(vs_hw));
         memset(fs_hw, 0, sizeof(fs_hw));
         memset(tf_info, 0, sizeof(tf_info));
         memset(ctx_info, 0, sizeof(ctx_info));
         memset(extra_info, 0, sizeof(extra_info));
         memset(info_log, 0, sizeof(info_log));
         /* Populate A320 constant register limits (must be >= 1, <= 272) */
         ((uint32_t *)&limits)[788 / 4] = 256;
         ((uint32_t *)&limits)[792 / 4] = 224;
         ((uint32_t *)&limits)[872 / 4] = 256;
         ctx_info[788 / 4] = 256;
         ctx_info[792 / 4] = 224;
         ctx_info[872 / 4] = 256;

         t0 = now_us();
         int lrc = link_sh(&linker_data, info_log, sizeof(info_log),
                           (void **)vs_hw, (void **)fs_hw, NULL, NULL, NULL, NULL,
                           vs_obj, fs_obj, compiler_opts, &limits,
                           tf_info, ctx_info, extra_info);
         t1 = now_us();
         printf("    Link: rc=%d linker_data=%p vs_hw[0]=0x%x fs_hw[0]=0x%x time=%.2f ms log='%s'\n",
                lrc, linker_data, vs_hw[0], fs_hw[0],
                (double)(t1 - t0) / 1000.0, info_log);
         if (lrc == 0 && linker_data) {
            link_ok = 1;
            if (free_link) free_link(linker_data);
         }
      }

      if (vs_obj) free_sh(vs_obj);
      if (fs_obj) free_sh(fs_obj);
      if (fs2_obj) free_sh(fs2_obj);
      if (rel_comp) rel_comp();

      if (vs_obj && fs_obj && fs2_obj && link_ok) {
         printf("\n=== PHASE-0 SPIKE: FULL COMPILE + A320 LINK PASS! ===\n");
      } else if (vs_obj && fs_obj && fs2_obj) {
         printf("\n=== PHASE-0 SPIKE: COMPILE PASS (link=%d) ===\n", link_ok);
      } else {
         printf("\n=== PHASE-0 SPIKE: PARTIAL (shader compile returned NULL) ===\n");
      }
   }

   android_elf_unload(dso_sc);
   android_elf_unload(dso_utils);
   return 0;
}
