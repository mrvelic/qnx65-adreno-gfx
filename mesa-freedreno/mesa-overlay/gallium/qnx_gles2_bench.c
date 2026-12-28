#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <GLES2/gl2.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/u_inlines.h"
#include "compiler/glsl_types.h"
#include "frontend/api.h"
#include "state_tracker/st_context.h"
#include "freedreno_screen.h"

struct qnx_drawable {
   struct pipe_frontend_drawable base;
   struct st_visual visual;
   unsigned width;
   unsigned height;
   struct pipe_resource *color;
   struct pipe_resource *depth;
};

static uint64_t
now_ns(void)
{
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
      return 0;
   return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
qnx_fscreen_get_param(struct pipe_frontend_screen *fscreen,
                      enum st_manager_param param)
{
   (void)fscreen;
   (void)param;
   return 0;
}

static void
qnx_fscreen_set_background_context(struct st_context *st,
                                   struct util_queue_monitoring *queue_info)
{
   (void)st;
   (void)queue_info;
}

static bool
qnx_drawable_flush_front(struct st_context *st,
                         struct pipe_frontend_drawable *drawable,
                         enum st_attachment_type statt)
{
   (void)st;
   (void)drawable;
   (void)statt;
   return true;
}

static bool
qnx_drawable_validate(struct st_context *st,
                      struct pipe_frontend_drawable *fdrawable,
                      const enum st_attachment_type *statts,
                      unsigned count,
                      struct pipe_resource **out,
                      struct pipe_resource **resolve)
{
   struct qnx_drawable *d = (struct qnx_drawable *)fdrawable;
   struct pipe_screen *screen = fdrawable->fscreen->screen;

   (void)st;
   if (resolve)
      *resolve = NULL;

   for (unsigned i = 0; i < count; i++) {
      struct pipe_resource **slot = NULL;
      struct pipe_resource templ = {0};

      switch (statts[i]) {
      case ST_ATTACHMENT_FRONT_LEFT:
      case ST_ATTACHMENT_BACK_LEFT:
         slot = &d->color;
         templ.format = d->visual.color_format;
         templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
         break;
      case ST_ATTACHMENT_DEPTH_STENCIL:
         slot = &d->depth;
         templ.format = d->visual.depth_stencil_format;
         templ.bind = PIPE_BIND_DEPTH_STENCIL;
         break;
      default:
         out[i] = NULL;
         continue;
      }

      if (!*slot) {
         templ.target = PIPE_TEXTURE_2D;
         templ.width0 = d->width;
         templ.height0 = d->height;
         templ.depth0 = 1;
         templ.array_size = 1;
         templ.nr_samples = 1;
         templ.nr_storage_samples = 1;
         templ.usage = PIPE_USAGE_DEFAULT;
         *slot = screen->resource_create(screen, &templ);
         if (!*slot)
            return false;
      }

      out[i] = NULL;
      pipe_resource_reference(&out[i], *slot);
   }
   return true;
}

static GLuint
compile_shader(GLenum type, const char *source)
{
   GLuint shader = glCreateShader(type);
   GLint ok = GL_FALSE;

   glShaderSource(shader, 1, &source, NULL);
   glCompileShader(shader);
   glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[2048];
      GLsizei n = 0;
      glGetShaderInfoLog(shader, sizeof(log), &n, log);
      fprintf(stderr, "qnx_gles2_bench: shader compile failed: %.*s\n",
              (int)n, log);
      glDeleteShader(shader);
      return 0;
   }
   return shader;
}

static GLuint
create_program(bool batched_uniforms)
{
   static const char *vertex_source_separate =
      "attribute vec2 a_pos;\n"
      "attribute vec2 a_uv;\n"
      "uniform vec4 u_xform;\n"
      "uniform vec4 u_p1;\n"
      "uniform vec4 u_p2;\n"
      "uniform vec4 u_p3;\n"
      "varying vec2 v_uv;\n"
      "varying vec4 v_tint;\n"
      "void main() {\n"
      "  float tiny = (u_p1.x + u_p2.y + u_p3.z) * 0.000001;\n"
      "  vec2 p = a_pos * u_xform.xy + u_xform.zw + vec2(tiny);\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "  v_uv = a_uv + u_p2.zw * 0.000001;\n"
      "  v_tint = vec4(0.45, 0.55, 0.65, 1.0) +\n"
      "           (u_p1 + u_p2 + u_p3) * 0.000001;\n"
      "}\n";
   static const char *vertex_source_batched =
      "attribute vec2 a_pos;\n"
      "attribute vec2 a_uv;\n"
      "uniform vec4 u_data[4];\n"
      "varying vec2 v_uv;\n"
      "varying vec4 v_tint;\n"
      "void main() {\n"
      "  float tiny = (u_data[1].x + u_data[2].y +\n"
      "                u_data[3].z) * 0.000001;\n"
      "  vec2 p = a_pos * u_data[0].xy + u_data[0].zw + vec2(tiny);\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "  v_uv = a_uv + u_data[2].zw * 0.000001;\n"
      "  v_tint = vec4(0.45, 0.55, 0.65, 1.0) +\n"
      "           (u_data[1] + u_data[2] + u_data[3]) * 0.000001;\n"
      "}\n";
   static const char *fragment_source =
      "precision mediump float;\n"
      "uniform sampler2D u_tex;\n"
      "varying vec2 v_uv;\n"
      "varying vec4 v_tint;\n"
      "void main() {\n"
      "  vec4 t = texture2D(u_tex, v_uv);\n"
      "  gl_FragColor = vec4(t.rgb * v_tint.rgb + t.bgr * 0.05, 0.55);\n"
      "}\n";
   const char *vertex_source = batched_uniforms ? vertex_source_batched :
         vertex_source_separate;
   GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_source);
   GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
   GLuint program;
   GLint ok = GL_FALSE;

   if (!vs || !fs)
      return 0;
   program = glCreateProgram();
   glAttachShader(program, vs);
   glAttachShader(program, fs);
   glBindAttribLocation(program, 0, "a_pos");
   glBindAttribLocation(program, 1, "a_uv");
   glLinkProgram(program);
   glDeleteShader(vs);
   glDeleteShader(fs);
   glGetProgramiv(program, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[2048];
      GLsizei n = 0;
      glGetProgramInfoLog(program, sizeof(log), &n, log);
      fprintf(stderr, "qnx_gles2_bench: program link failed: %.*s\n",
              (int)n, log);
      glDeleteProgram(program);
      return 0;
   }
   return program;
}

static void
fill_texture(unsigned char *pixels, unsigned seed)
{
   for (unsigned y = 0; y < 64; y++) {
      for (unsigned x = 0; x < 64; x++) {
         size_t i = ((size_t)y * 64 + x) * 4;
         unsigned checker = ((x >> 3) ^ (y >> 3)) & 1;
         pixels[i + 0] = (unsigned char)(checker ? 220 : 30 + seed);
         pixels[i + 1] = (unsigned char)((x * 3 + seed) & 255);
         pixels[i + 2] = (unsigned char)((y * 5 + seed * 2) & 255);
         pixels[i + 3] = 255;
      }
   }
}

static void
uniform_data(unsigned index, GLfloat data[16])
{
   float x = -0.94f + (float)(index % 20) * 0.099f;
   float y = -0.90f + (float)((index / 20) % 10) * 0.195f;
   float f = (float)(index & 255);
   data[0] = 0.045f; data[1] = 0.085f; data[2] = x; data[3] = y;
   data[4] = f; data[5] = f * 0.5f; data[6] = 1.0f; data[7] = 2.0f;
   data[8] = 3.0f; data[9] = f * 0.25f; data[10] = 5.0f; data[11] = 6.0f;
   data[12] = 7.0f; data[13] = 8.0f; data[14] = f * 0.125f; data[15] = 10.0f;
}

struct bench_state {
   GLuint program;
   GLuint batch_program;
   GLuint vbo;
   GLuint textures[2];
   GLuint fbo_tex;
   GLuint fbo;
   GLint u_xform, u_p1, u_p2, u_p3, u_tex;
   GLint batch_u_data, batch_u_tex;
   unsigned width, height;
};

static int
cmp_double(const void *a, const void *b)
{
   double da = *(const double *)a;
   double db = *(const double *)b;
   return (da > db) - (da < db);
}

enum bench_scenario {
   BENCH_DRAWS_1000,
   BENCH_UNIFORM_1000,
   BENCH_PPSSPP_LIKE,
   BENCH_PPSSPP_OPTIMIZED,
};

static void
run_frame(const struct bench_state *b, enum bench_scenario sc, unsigned count)
{
   glBindFramebuffer(GL_FRAMEBUFFER, b->fbo);
   glViewport(0, 0, (GLsizei)b->width, (GLsizei)b->height);
   glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);

   glBindBuffer(GL_ARRAY_BUFFER, b->vbo);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                         (const void *)0);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                         (const void *)(2 * sizeof(GLfloat)));
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, b->textures[0]);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_CULL_FACE);
   glDisable(GL_SCISSOR_TEST);
   glDisable(GL_BLEND);

   if (sc == BENCH_PPSSPP_OPTIMIZED) {
      glUseProgram(b->batch_program);
      glEnable(GL_BLEND);
      for (unsigned i = 0; i < count; i++) {
         if ((i & 7) == 0) {
            GLfloat data[16];
            glBindTexture(GL_TEXTURE_2D, b->textures[(i >> 3) & 1]);
            glBlendFunc((i & 8) ? GL_SRC_ALPHA : GL_ONE,
                        GL_ONE_MINUS_SRC_ALPHA);
            uniform_data(i, data);
            glUniform4fv(b->batch_u_data, 4, data);
         }
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      }
      glDisable(GL_BLEND);
      return;
   }

   glUseProgram(b->program);
   glUniform4f(b->u_xform, 0.05f, 0.05f, 0.0f, 0.0f);
   glUniform4f(b->u_p1, 0, 0, 0, 0);
   glUniform4f(b->u_p2, 0, 0, 0, 0);
   glUniform4f(b->u_p3, 0, 0, 0, 0);

   if (sc == BENCH_DRAWS_1000) {
      for (unsigned i = 0; i < count; i++)
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   } else if (sc == BENCH_UNIFORM_1000) {
      for (unsigned i = 0; i < count; i++) {
         GLfloat data[16];
         uniform_data(i, data);
         glUniform4f(b->u_xform, data[0], data[1], data[2], data[3]);
         glUniform4f(b->u_p1, data[4], data[5], data[6], data[7]);
         glUniform4f(b->u_p2, data[8], data[9], data[10], data[11]);
         glUniform4f(b->u_p3, data[12], data[13], data[14], data[15]);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      }
   } else if (sc == BENCH_PPSSPP_LIKE) {
      glEnable(GL_BLEND);
      for (unsigned i = 0; i < count; i++) {
         GLfloat data[16];
         if ((i & 7) == 0) {
            glBindTexture(GL_TEXTURE_2D, b->textures[(i >> 3) & 1]);
            glBlendFunc((i & 8) ? GL_SRC_ALPHA : GL_ONE,
                        GL_ONE_MINUS_SRC_ALPHA);
         }
         uniform_data(i, data);
         glUniform4f(b->u_xform, data[0], data[1], data[2], data[3]);
         glUniform4f(b->u_p1, data[4], data[5], data[6], data[7]);
         glUniform4f(b->u_p2, data[8], data[9], data[10], data[11]);
         glUniform4f(b->u_p3, data[12], data[13], data[14], data[15]);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      }
      glDisable(GL_BLEND);
   }
}

static void
measure_scenario(const struct bench_state *b, const char *name,
                 enum bench_scenario sc, unsigned draws,
                 unsigned warmup, unsigned frames)
{
   double *submit_ms = (double *)calloc(frames, sizeof(double));
   double *finish_ms = (double *)calloc(frames, sizeof(double));
   double *total_ms = (double *)calloc(frames, sizeof(double));
   double sum_submit = 0.0, sum_finish = 0.0, sum_total = 0.0;

   for (unsigned i = 0; i < warmup; i++) {
      run_frame(b, sc, draws);
      glFinish();
   }

   for (unsigned i = 0; i < frames; i++) {
      uint64_t t0 = now_ns();
      run_frame(b, sc, draws);
      glFlush();
      uint64_t t1 = now_ns();
      glFinish();
      uint64_t t2 = now_ns();

      submit_ms[i] = (double)(t1 - t0) / 1e6;
      finish_ms[i] = (double)(t2 - t1) / 1e6;
      total_ms[i] = (double)(t2 - t0) / 1e6;
      sum_submit += submit_ms[i];
      sum_finish += finish_ms[i];
      sum_total += total_ms[i];
   }

   qsort(submit_ms, frames, sizeof(double), cmp_double);
   qsort(finish_ms, frames, sizeof(double), cmp_double);
   qsort(total_ms, frames, sizeof(double), cmp_double);

   printf("bench %-18s draws=%u frames=%u  "
          "submit_avg=%.2fms (med=%.2fms)  "
          "finish_avg=%.2fms (med=%.2fms)  "
          "total_avg=%.2fms (med=%.2fms min=%.2fms)  fps=%.1f\n",
          name, draws, frames,
          sum_submit / frames, submit_ms[frames / 2],
          sum_finish / frames, finish_ms[frames / 2],
          sum_total / frames, total_ms[frames / 2], total_ms[0],
          1000.0 / (sum_total / frames));
   fflush(stdout);

   free(submit_ms);
   free(finish_ms);
   free(total_ms);
}

int
main(int argc, char **argv)
{
   struct pipe_frontend_screen fscreen = {0};
   struct qnx_drawable drawable = {0};
   struct st_context_attribs attribs = {0};
   enum st_context_error st_err = ST_CONTEXT_SUCCESS;
   struct st_context *st = NULL;
   struct bench_state bench = {0};
   unsigned width = 480;
   unsigned height = 272;
   unsigned warmup = 10;
   unsigned frames = 30;
   int status = 1;

   for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
         frames = (unsigned)strtoul(argv[++i], NULL, 10);
      else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc)
         warmup = (unsigned)strtoul(argv[++i], NULL, 10);
   }

   glsl_type_singleton_init_or_ref();
   fscreen.screen = fd_screen_create(-1, NULL, NULL);
   fscreen.get_param = qnx_fscreen_get_param;
   fscreen.set_background_context = qnx_fscreen_set_background_context;
   if (!fscreen.screen) {
      fprintf(stderr, "qnx_gles2_bench: fd_screen_create failed\n");
      glsl_type_singleton_decref();
      return 1;
   }

   drawable.width = width;
   drawable.height = height;
   drawable.visual.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK |
                                 ST_ATTACHMENT_DEPTH_STENCIL_MASK;
   drawable.visual.color_format = PIPE_FORMAT_R8G8B8A8_UNORM;
   drawable.visual.depth_stencil_format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
   drawable.visual.samples = 1;
   drawable.base.stamp = 1;
   drawable.base.ID = 1;
   drawable.base.fscreen = &fscreen;
   drawable.base.visual = &drawable.visual;
   drawable.base.flush_front = qnx_drawable_flush_front;
   drawable.base.validate = qnx_drawable_validate;

   attribs.profile = API_OPENGLES2;
   attribs.major = 2;
   attribs.minor = 0;
   attribs.visual = drawable.visual;

   st = st_api_create_context(&fscreen, &attribs, &st_err, NULL);
   if (!st) {
      fprintf(stderr, "qnx_gles2_bench: st_api_create_context failed err=%d\n",
              (int)st_err);
      goto cleanup;
   }
   if (!st_api_make_current(st, &drawable.base, &drawable.base)) {
      fprintf(stderr, "qnx_gles2_bench: st_api_make_current failed\n");
      goto cleanup;
   }

   printf("GL_VENDOR=%s\n", (const char *)glGetString(GL_VENDOR));
   printf("GL_RENDERER=%s\n", (const char *)glGetString(GL_RENDERER));
   printf("GL_VERSION=%s\n", (const char *)glGetString(GL_VERSION));
   printf("GL_SHADING_LANGUAGE_VERSION=%s\n",
          (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
   fflush(stdout);

   bench.width = width;
   bench.height = height;
   bench.program = create_program(false);
   bench.batch_program = create_program(true);
   if (!bench.program || !bench.batch_program)
      goto cleanup;

   bench.u_xform = glGetUniformLocation(bench.program, "u_xform");
   bench.u_p1 = glGetUniformLocation(bench.program, "u_p1");
   bench.u_p2 = glGetUniformLocation(bench.program, "u_p2");
   bench.u_p3 = glGetUniformLocation(bench.program, "u_p3");
   bench.u_tex = glGetUniformLocation(bench.program, "u_tex");
   glUseProgram(bench.program);
   glUniform1i(bench.u_tex, 0);

   bench.batch_u_data = glGetUniformLocation(bench.batch_program, "u_data");
   bench.batch_u_tex = glGetUniformLocation(bench.batch_program, "u_tex");
   glUseProgram(bench.batch_program);
   glUniform1i(bench.batch_u_tex, 0);

   {
      static const GLfloat vertices[] = {
         -1.0f, -1.0f, 0.0f, 0.0f,
          1.0f, -1.0f, 1.0f, 0.0f,
         -1.0f,  1.0f, 0.0f, 1.0f,
          1.0f,  1.0f, 1.0f, 1.0f,
      };
      glGenBuffers(1, &bench.vbo);
      glBindBuffer(GL_ARRAY_BUFFER, bench.vbo);
      glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
   }

   {
      unsigned char pixels[64 * 64 * 4];
      glGenTextures(2, bench.textures);
      for (unsigned i = 0; i < 2; i++) {
         fill_texture(pixels, i * 47);
         glBindTexture(GL_TEXTURE_2D, bench.textures[i]);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, pixels);
      }
   }

   glGenTextures(1, &bench.fbo_tex);
   glBindTexture(GL_TEXTURE_2D, bench.fbo_tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)width, (GLsizei)height, 0,
                GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &bench.fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, bench.fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                          GL_TEXTURE_2D, bench.fbo_tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "qnx_gles2_bench: FBO incomplete\n");
      goto cleanup;
   }

   /* Verify real shader draw + hardware readback before timing. */
   {
      unsigned char px[4] = {0, 0, 0, 0};
      GLenum err;

      run_frame(&bench, BENCH_PPSSPP_LIKE, 4);
      glFinish();
      glReadPixels(24, 24, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      err = glGetError();
      printf("qnx_gles2_verify: pixel=%u,%u,%u,%u glError=0x%x\n",
             px[0], px[1], px[2], px[3], (unsigned)err);
      fflush(stdout);
      if (err != GL_NO_ERROR || (px[0] == 0 && px[1] == 0 && px[2] == 0)) {
         fprintf(stderr, "qnx_gles2_verify: FAIL\n");
         goto cleanup;
      }
      puts("qnx_gles2_verify: PASS");
   }

   measure_scenario(&bench, "draws_1000", BENCH_DRAWS_1000, 1000, warmup, frames);
   measure_scenario(&bench, "uniform_1000", BENCH_UNIFORM_1000, 1000, warmup, frames);
   measure_scenario(&bench, "ppsspp_like", BENCH_PPSSPP_LIKE, 1000, warmup, frames);
   measure_scenario(&bench, "ppsspp_optimized", BENCH_PPSSPP_OPTIMIZED, 1000, warmup, frames);

   puts("qnx_gles2_bench: PASS");
   status = 0;

cleanup:
   if (st) {
      st_api_make_current(NULL, NULL, NULL);
      st_destroy_context(st);
   }
   st_api_destroy_drawable(&drawable.base);
   pipe_resource_reference(&drawable.color, NULL);
   pipe_resource_reference(&drawable.depth, NULL);
   if (fscreen.st_screen)
      st_screen_destroy(&fscreen);
   if (fscreen.screen)
      fscreen.screen->destroy(fscreen.screen);
   glsl_type_singleton_decref();
   return status;
}
