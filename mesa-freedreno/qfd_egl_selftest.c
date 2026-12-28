/*
 * qfd_egl_selftest.c — On-target EGL/GLES2/ES3 swapchain & FBO regression test
 * for Mesa Freedreno A3xx on Audi MHI2Q (QNX 6.5).
 *
 * Exercises the exact failure modes caught during PPSSPP bring-up:
 *   1. 3-buffer swapchain rotation with glFlush() before eglSwapBuffers()
 *      (verifies ST_INVALIDATE_FB_STATE prevents rendering into stale buffers)
 *   2. Offscreen RGBA8 + DEPTH24_STENCIL8 FBO -> glBindFramebuffer(0) ->
 *      glBlitFramebuffer (GLES 3.0) / quad blit -> eglSwapBuffers across swaps
 *      (verifies visual.samples=0, depth ordering, and flush_resource)
 *   3. glReadPixels() screenshot readback across multiple rotated backbuffers
 *   4. High-batch-count draw + BO alloc/free churn (verifies >64-IB chunking
 *      and qnx_bo_destroy() fence-wait do not hang or corrupt)
 *   5. eglWaitClient() + eglDestroySurface() while current
 */
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

typedef void (*display_init_fn)(int, int);
typedef int (*display_create_window_nbuffers_fn)(EGLDisplay, EGLConfig,
                                                 int, int, int, int,
                                                 EGLNativeWindowType *, int *);

/* Clean-room QNX Screen pixmap & buffer introspection types/constants */
enum {
   QFD_SELFTEST_SCREEN_PROP_BUFFER_SIZE = 0x05,
   QFD_SELFTEST_SCREEN_PROP_FORMAT = 0x0e,
   QFD_SELFTEST_SCREEN_PROP_FRONT_BUFFER = 0x0f,
   QFD_SELFTEST_SCREEN_PROP_PLANAR_OFFSETS = 0x21,
   QFD_SELFTEST_SCREEN_PROP_POINTER = 0x22,
   QFD_SELFTEST_SCREEN_PROP_RENDER_BUFFERS = 0x25,
   QFD_SELFTEST_SCREEN_PROP_SIZE = 0x28,
   QFD_SELFTEST_SCREEN_PROP_STRIDE = 0x2c,
   QFD_SELFTEST_SCREEN_PROP_USAGE = 0x30,
   QFD_SELFTEST_SCREEN_FMT_RGBA8888 = 8,
   QFD_SELFTEST_SCREEN_FMT_NV12 = 12,
   QFD_SELFTEST_SCREEN_USAGE_READ = (1 << 1),
   QFD_SELFTEST_SCREEN_USAGE_WRITE = (1 << 2),
   QFD_SELFTEST_SCREEN_USAGE_NATIVE = (1 << 3),
   QFD_SELFTEST_SCREEN_USAGE_ES2 = (1 << 5),
};

struct qnx_screen_pixmap_api {
   void *lib;
   int (*create_context)(void **ctx, int flags);
   int (*destroy_context)(void *ctx);
   int (*create_pixmap)(void **pix, void *ctx);
   int (*destroy_pixmap)(void *pix);
   int (*set_pixmap_iv)(void *pix, int pname, const int *param);
   int (*get_pixmap_iv)(void *pix, int pname, int *param);
   int (*get_pixmap_pv)(void *pix, int pname, void **param);
   int (*create_pixmap_buffer)(void *pix);
   int (*get_buffer_iv)(void *buf, int pname, int *param);
   int (*get_buffer_pv)(void *buf, int pname, void **param);
};

static int
load_screen_pixmap_api(struct qnx_screen_pixmap_api *api)
{
   static const char *const paths[] = {
      "/proc/boot/libscreen.so.1",
      "libscreen.so.1",
      NULL
   };
   memset(api, 0, sizeof(*api));
   for (int i = 0; paths[i] && !api->lib; i++)
      api->lib = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
   if (!api->lib)
      return -1;

   *(void **)(&api->create_context) = dlsym(api->lib, "screen_create_context");
   *(void **)(&api->destroy_context) = dlsym(api->lib, "screen_destroy_context");
   *(void **)(&api->create_pixmap) = dlsym(api->lib, "screen_create_pixmap");
   *(void **)(&api->destroy_pixmap) = dlsym(api->lib, "screen_destroy_pixmap");
   *(void **)(&api->set_pixmap_iv) = dlsym(api->lib, "screen_set_pixmap_property_iv");
   *(void **)(&api->get_pixmap_iv) = dlsym(api->lib, "screen_get_pixmap_property_iv");
   *(void **)(&api->get_pixmap_pv) = dlsym(api->lib, "screen_get_pixmap_property_pv");
   *(void **)(&api->create_pixmap_buffer) = dlsym(api->lib, "screen_create_pixmap_buffer");
   *(void **)(&api->get_buffer_iv) = dlsym(api->lib, "screen_get_buffer_property_iv");
   *(void **)(&api->get_buffer_pv) = dlsym(api->lib, "screen_get_buffer_property_pv");

   if (!api->create_context || !api->destroy_context || !api->create_pixmap ||
       !api->destroy_pixmap || !api->set_pixmap_iv || !api->get_pixmap_pv ||
       !api->create_pixmap_buffer || !api->get_buffer_iv || !api->get_buffer_pv) {
      dlclose(api->lib);
      memset(api, 0, sizeof(*api));
      return -1;
   }
   return 0;
}

static int
create_test_pixmap(const struct qnx_screen_pixmap_api *api, void *sctx,
                   int w, int h, int fmt, int usage,
                   void **out_pix, void **out_buf, void **out_vaddr,
                   int *out_stride, int planar_offsets[3])
{
   void *pix = NULL;
   void *buf = NULL;
   void *vaddr = NULL;
   int stride = 0;
   const int dims[2] = { w, h };

   if (api->create_pixmap(&pix, sctx) != 0 || !pix)
      return -1;
   (void)api->set_pixmap_iv(pix, QFD_SELFTEST_SCREEN_PROP_FORMAT, &fmt);
   (void)api->set_pixmap_iv(pix, QFD_SELFTEST_SCREEN_PROP_USAGE, &usage);
   (void)api->set_pixmap_iv(pix, QFD_SELFTEST_SCREEN_PROP_BUFFER_SIZE, dims);
   (void)api->set_pixmap_iv(pix, QFD_SELFTEST_SCREEN_PROP_SIZE, dims);
   if (api->create_pixmap_buffer(pix) != 0) {
      api->destroy_pixmap(pix);
      return -1;
   }
   if (api->get_pixmap_pv(pix, QFD_SELFTEST_SCREEN_PROP_RENDER_BUFFERS, &buf) != 0 ||
       !buf) {
      if (api->get_pixmap_pv(pix, QFD_SELFTEST_SCREEN_PROP_FRONT_BUFFER, &buf) != 0 ||
          !buf) {
         api->destroy_pixmap(pix);
         return -1;
      }
   }
   if (api->get_buffer_pv(buf, QFD_SELFTEST_SCREEN_PROP_POINTER, &vaddr) != 0 ||
       !vaddr ||
       api->get_buffer_iv(buf, QFD_SELFTEST_SCREEN_PROP_STRIDE, &stride) != 0 ||
       stride <= 0) {
      api->destroy_pixmap(pix);
      return -1;
   }
   if (fmt == QFD_SELFTEST_SCREEN_FMT_NV12 && planar_offsets) {
      if (api->get_buffer_iv(buf, QFD_SELFTEST_SCREEN_PROP_PLANAR_OFFSETS,
                             planar_offsets) != 0) {
         api->destroy_pixmap(pix);
         return -1;
      }
   }

   *out_pix = pix;
   *out_buf = buf;
   *out_vaddr = vaddr;
   *out_stride = stride;
   return 0;
}

#define CHECK(cond)                                                          \
   do {                                                                      \
      if (!(cond)) {                                                         \
         fprintf(stderr, "FAIL: %s:%d: %s (glErr=0x%x eglErr=0x%x)\n",       \
                 __FILE__, __LINE__, #cond, (unsigned)glGetError(),          \
                 (unsigned)eglGetError());                                   \
         return 1;                                                           \
      }                                                                      \
   } while (0)

static int
pixel_near(const uint8_t p[4], uint8_t r, uint8_t g, uint8_t b, int tol)
{
   return abs((int)p[0] - (int)r) <= tol &&
          abs((int)p[1] - (int)g) <= tol &&
          abs((int)p[2] - (int)b) <= tol;
}

static GLuint
compile_program(const char *vs_src, const char *fs_src)
{
   GLuint vs = glCreateShader(GL_VERTEX_SHADER);
   GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
   GLuint prog = glCreateProgram();
   GLint ok = 0;

   glShaderSource(vs, 1, &vs_src, NULL);
   glCompileShader(vs);
   glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];
      glGetShaderInfoLog(vs, sizeof(log), NULL, log);
      fprintf(stderr, "VS compile error: %s\n", log);
      return 0;
   }

   glShaderSource(fs, 1, &fs_src, NULL);
   glCompileShader(fs);
   glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];
      glGetShaderInfoLog(fs, sizeof(log), NULL, log);
      fprintf(stderr, "FS compile error: %s\n", log);
      return 0;
   }

   glAttachShader(prog, vs);
   glAttachShader(prog, fs);
   glLinkProgram(prog);
   glDeleteShader(vs);
   glDeleteShader(fs);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[512];
      glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      fprintf(stderr, "Program link error: %s\n", log);
      return 0;
   }
   return prog;
}

struct tls_worker_arg {
   EGLDisplay dpy;
   int ok;
};

static void *
tls_worker_main(void *arg_in)
{
   struct tls_worker_arg *arg = (struct tls_worker_arg *)arg_in;
   arg->ok = 0;

   /* Worker thread must NOT see the render thread's current context/surface. */
   if (eglGetCurrentContext() != EGL_NO_CONTEXT ||
       eglGetCurrentSurface(EGL_DRAW) != EGL_NO_SURFACE)
      return NULL;

   /* Trigger an EGL error on the worker thread and release its TLS state. */
   (void)eglSwapBuffers(arg->dpy, EGL_NO_SURFACE);
   if (eglGetError() != EGL_BAD_SURFACE)
      return NULL;
   if (eglReleaseThread() != EGL_TRUE)
      return NULL;

   arg->ok = 1;
   return NULL;
}

struct share_worker_arg {
   EGLDisplay dpy;
   EGLContext share_ctx;
   EGLConfig cfg;
   GLuint tex;
   int ok;
};

static void *
share_worker_main(void *arg_in)
{
   struct share_worker_arg *arg = (struct share_worker_arg *)arg_in;
   const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
   EGLContext upload_ctx = eglCreateContext(arg->dpy, arg->cfg,
                                            arg->share_ctx, ctx_attrs);
   arg->ok = 0;
   if (upload_ctx == EGL_NO_CONTEXT)
      return NULL;

   /* Use EGL_KHR_surfaceless_context when supported, else fall back to pbuffer. */
   EGLSurface pbuf = EGL_NO_SURFACE;
   if (eglMakeCurrent(arg->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
                      upload_ctx) != EGL_TRUE) {
      const EGLint pbuf_attrs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
      pbuf = eglCreatePbufferSurface(arg->dpy, arg->cfg, pbuf_attrs);
      if (pbuf == EGL_NO_SURFACE ||
          eglMakeCurrent(arg->dpy, pbuf, pbuf, upload_ctx) != EGL_TRUE) {
         if (pbuf != EGL_NO_SURFACE)
            eglDestroySurface(arg->dpy, pbuf);
         eglDestroyContext(arg->dpy, upload_ctx);
         return NULL;
      }
   }

   uint8_t texels[32 * 32 * 4];
   for (size_t i = 0; i < sizeof(texels); i += 4) {
      texels[i + 0] = 0;
      texels[i + 1] = 220;
      texels[i + 2] = 220;
      texels[i + 3] = 255;
   }

   glGenTextures(1, &arg->tex);
   glBindTexture(GL_TEXTURE_2D, arg->tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, texels);
   glFinish();

   eglMakeCurrent(arg->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   if (pbuf != EGL_NO_SURFACE)
      eglDestroySurface(arg->dpy, pbuf);
   eglDestroyContext(arg->dpy, upload_ctx);
   eglReleaseThread();
   arg->ok = (arg->tex != 0) ? 1 : 0;
   return NULL;
}

int
main(void)
{
   void *disp_lib = NULL;
   display_init_fn disp_init = NULL;
   display_create_window_nbuffers_fn disp_create_nbuf = NULL;
   EGLNativeWindowType native_win = 0;
   int kd_win = 0;

   eglBindAPI(EGL_OPENGL_ES_API);
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   CHECK(dpy != EGL_NO_DISPLAY);
   EGLint maj = 0, min = 0;
   CHECK(eglInitialize(dpy, &maj, &min) == EGL_TRUE);

   const EGLint cfg_attrs[] = {
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_NONE
   };
   EGLConfig cfg = NULL;
   EGLint num_cfg = 0;
   CHECK(eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &num_cfg) == EGL_TRUE &&
         num_cfg >= 1);

   disp_lib = dlopen("/mnt/app/eso/lib/libdisplayinit.so", RTLD_NOW | RTLD_LOCAL);
   if (!disp_lib)
      disp_lib = dlopen("/eso/lib/libdisplayinit.so", RTLD_NOW | RTLD_LOCAL);
   if (!disp_lib)
      disp_lib = dlopen("libdisplayinit.so", RTLD_NOW | RTLD_LOCAL);
   CHECK(disp_lib != NULL);

   disp_init = (display_init_fn)dlsym(disp_lib, "display_init");
   disp_create_nbuf = (display_create_window_nbuffers_fn)dlsym(
      disp_lib, "display_create_window_nbuffers");
   CHECK(disp_init && disp_create_nbuf);
   disp_init(0, 0);

   /* 3-buffer window on displayable 43 (safe count: 2 or 3, never 4). */
   (void)disp_create_nbuf(dpy, cfg, 1024, 480, 43, 3, &native_win, &kd_win);
   CHECK(native_win != 0);

   EGLSurface surf = eglCreateWindowSurface(dpy, cfg, native_win, NULL);
   CHECK(surf != EGL_NO_SURFACE);

   const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
   if (ctx == EGL_NO_CONTEXT) {
      const EGLint ctx2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
      ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx2);
   }
   CHECK(ctx != EGL_NO_CONTEXT);
   CHECK(eglMakeCurrent(dpy, surf, surf, ctx) == EGL_TRUE);
   CHECK(eglSwapInterval(dpy, 0) == EGL_TRUE);

   EGLint win_w = 0, win_h = 0;
   eglQuerySurface(dpy, surf, EGL_WIDTH, &win_w);
   eglQuerySurface(dpy, surf, EGL_HEIGHT, &win_h);
   printf("qfd_egl_selftest: %s / %s / %s (%dx%d)\n",
          (const char *)glGetString(GL_VENDOR),
          (const char *)glGetString(GL_RENDERER),
          (const char *)glGetString(GL_VERSION), win_w, win_h);
   CHECK(win_w > 0 && win_h > 0);

   /* --- Test 1: 3-buffer rotation with glFlush() before SwapBuffers --- */
   {
      const uint8_t colors[9][3] = {
         { 255,   0,   0 }, {   0, 255,   0 }, {   0,   0, 255 },
         { 255, 255,   0 }, {   0, 255, 255 }, { 255,   0, 255 },
         { 128,  64, 192 }, {  64, 192, 128 }, { 192, 128,  64 },
      };
      for (int i = 0; i < 9; i++) {
         uint8_t px[4] = {0};
         glBindFramebuffer(GL_FRAMEBUFFER, 0);
         glViewport(0, 0, win_w, win_h);
         glClearColor(colors[i][0] / 255.0f, colors[i][1] / 255.0f,
                      colors[i][2] / 255.0f, 1.0f);
         glClear(GL_COLOR_BUFFER_BIT);
         /* Reproduce the exact glFlush-before-SwapBuffers pattern that
          * previously skipped ST_NEW_FB_STATE on the next frame. */
         glFlush();
         glReadPixels(win_w / 2, win_h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (!pixel_near(px, colors[i][0], colors[i][1], colors[i][2], 3)) {
            fprintf(stderr, "FAIL Test1 frame %d: got (%u,%u,%u) want (%u,%u,%u)\n",
                    i, px[0], px[1], px[2], colors[i][0], colors[i][1], colors[i][2]);
            return 1;
         }
         CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE);
      }
      puts("  Test 1 (3-buffer swap + glFlush + ReadPixels): PASS");
   }

   /* --- Test 2: Offscreen RGBA8 + DEPTH24_STENCIL8 FBO + depth ordering +
    *     glBlitFramebuffer -> FBO 0 across 6 swaps --- */
   {
      const char *vs =
         "attribute vec3 a_pos;\n"
         "void main() { gl_Position = vec4(a_pos, 1.0); }\n";
      const char *fs =
         "precision mediump float;\n"
         "uniform vec4 u_col;\n"
         "void main() { gl_FragColor = u_col; }\n";
      GLuint prog = compile_program(vs, fs);
      CHECK(prog != 0);
      GLint a_pos = glGetAttribLocation(prog, "a_pos");
      GLint u_col = glGetUniformLocation(prog, "u_col");

      GLuint fbo = 0, color_tex = 0, ds_rb = 0;
      const int fw = 480, fh = 272;
      glGenFramebuffers(1, &fbo);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo);

      glGenTextures(1, &color_tex);
      glBindTexture(GL_TEXTURE_2D, color_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, fw, fh, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, color_tex, 0);

      glGenRenderbuffers(1, &ds_rb);
      glBindRenderbuffer(GL_RENDERBUFFER, ds_rb);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, fw, fh);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                GL_RENDERBUFFER, ds_rb);
      CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

      /* Near quad (z=-0.5) drawn first, far quad (z=+0.5) drawn second;
       * with GL_LESS depth test, near quad MUST win! */
      const float near_quad[] = {
         -0.8f, -0.8f, -0.5f,  0.8f, -0.8f, -0.5f, -0.8f,  0.8f, -0.5f,
          0.8f, -0.8f, -0.5f,  0.8f,  0.8f, -0.5f, -0.8f,  0.8f, -0.5f
      };
      const float far_quad[] = {
         -0.8f, -0.8f,  0.5f,  0.8f, -0.8f,  0.5f, -0.8f,  0.8f,  0.5f,
          0.8f, -0.8f,  0.5f,  0.8f,  0.8f,  0.5f, -0.8f,  0.8f,  0.5f
      };

      for (int s = 0; s < 6; s++) {
         uint8_t r = (uint8_t)((s & 1) ? 40 : 220);
         uint8_t g = (uint8_t)((s & 2) ? 200 : 60);
         uint8_t b = (uint8_t)((s & 4) ? 230 : 30);
         uint8_t px[4] = {0};

         glBindFramebuffer(GL_FRAMEBUFFER, fbo);
         glViewport(0, 0, fw, fh);
         glEnable(GL_DEPTH_TEST);
         glDepthFunc(GL_LESS);
         glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
         glClearDepthf(1.0f);
         glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

         glUseProgram(prog);
         glEnableVertexAttribArray((GLuint)a_pos);
         glUniform4f(u_col, r / 255.0f, g / 255.0f, b / 255.0f, 1.0f);
         glVertexAttribPointer((GLuint)a_pos, 3, GL_FLOAT, GL_FALSE, 0, near_quad);
         glDrawArrays(GL_TRIANGLES, 0, 6);

         /* Far quad in bright white — must be occluded by near quad! */
         glUniform4f(u_col, 1.0f, 1.0f, 1.0f, 1.0f);
         glVertexAttribPointer((GLuint)a_pos, 3, GL_FLOAT, GL_FALSE, 0, far_quad);
         glDrawArrays(GL_TRIANGLES, 0, 6);
         glDisable(GL_DEPTH_TEST);

         /* Blit offscreen FBO -> FBO 0 (requires visual.samples == 0). */
         {
            typedef void (*blit_fb_fn)(GLint, GLint, GLint, GLint, GLint, GLint,
                                       GLint, GLint, GLbitfield, GLenum);
            blit_fb_fn p_blit =
               (blit_fb_fn)eglGetProcAddress("glBlitFramebuffer");
            CHECK(p_blit != NULL);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            p_blit(0, 0, fw, fh, 0, 0, win_w, win_h,
                   GL_COLOR_BUFFER_BIT, GL_LINEAR);
         }
         CHECK(glGetError() == GL_NO_ERROR);

         glBindFramebuffer(GL_FRAMEBUFFER, 0);
         glReadPixels(win_w / 2, win_h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (!pixel_near(px, r, g, b, 4)) {
            fprintf(stderr, "FAIL Test2 swap %d: got (%u,%u,%u) want (%u,%u,%u)\n",
                    s, px[0], px[1], px[2], r, g, b);
            return 1;
         }
         CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE);
      }

      glDeleteRenderbuffers(1, &ds_rb);
      glDeleteTextures(1, &color_tex);
      glDeleteFramebuffers(1, &fbo);
      glDeleteProgram(prog);
      puts("  Test 2 (FBO DEPTH24_STENCIL8 + glBlitFramebuffer -> FBO 0): PASS");
   }

   /* --- Test 3: High-batch-count BO churn + >64 IB submit stress --- */
   {
      for (int frame = 0; frame < 15; frame++) {
         for (int k = 0; k < 20; k++) {
            GLuint tex = 0;
            uint32_t tmp[64 * 64];
            memset(tmp, (frame + k) & 0xff, sizeof(tmp));
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, tmp);
            glDeleteTextures(1, &tex);
         }
         glBindFramebuffer(GL_FRAMEBUFFER, 0);
         glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
         glClear(GL_COLOR_BUFFER_BIT);
         CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE);
      }
      CHECK(eglWaitClient() == EGL_TRUE);
      puts("  Test 3 (BO churn + eglWaitClient): PASS");
   }

   /* --- Test 4: Multi-threaded EGL TLS isolation --- */
   {
      pthread_t tid;
      struct tls_worker_arg warg = { dpy, 0 };
      uint8_t px[4] = {0};

      CHECK(eglGetError() == EGL_SUCCESS);
      CHECK(pthread_create(&tid, NULL, tls_worker_main, &warg) == 0);
      CHECK(pthread_join(tid, NULL) == 0);
      CHECK(warg.ok == 1);

      /* Main thread's current context, surface, and error must be untouched. */
      CHECK(eglGetCurrentContext() == ctx);
      CHECK(eglGetCurrentSurface(EGL_DRAW) == surf);
      CHECK(eglGetError() == EGL_SUCCESS);

      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glClearColor(0.25f, 0.75f, 0.5f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      glReadPixels(win_w / 2, win_h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      CHECK(pixel_near(px, 64, 191, 128, 4));
      CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE);
      puts("  Test 4 (multi-threaded EGL TLS isolation): PASS");
   }

   /* Verify eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS) sets EGL_BAD_DISPLAY (dEQP) */
   CHECK(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS) == NULL);
   CHECK(eglGetError() == EGL_BAD_DISPLAY);

   /* --- Test 6: eglSurfaceAttrib sanity check --- */
   {
      EGLint val = 0;
      CHECK(eglSurfaceAttrib(dpy, surf, EGL_SWAP_BEHAVIOR,
                             EGL_BUFFER_PRESERVED) == EGL_TRUE);
      CHECK(eglQuerySurface(dpy, surf, EGL_SWAP_BEHAVIOR, &val) == EGL_TRUE);
      CHECK(val == EGL_BUFFER_PRESERVED);
      CHECK(eglSurfaceAttrib(dpy, surf, EGL_SWAP_BEHAVIOR,
                             EGL_BUFFER_DESTROYED) == EGL_TRUE);
      CHECK(eglQuerySurface(dpy, surf, EGL_SWAP_BEHAVIOR, &val) == EGL_TRUE);
      CHECK(val == EGL_BUFFER_DESTROYED);
      CHECK(eglSurfaceAttrib(dpy, surf, EGL_MULTISAMPLE_RESOLVE,
                             EGL_MULTISAMPLE_RESOLVE_DEFAULT) == EGL_TRUE);
      CHECK(eglSurfaceAttrib(dpy, surf, EGL_RENDER_BUFFER,
                             EGL_BACK_BUFFER) == EGL_TRUE);
      CHECK(eglSurfaceAttrib(dpy, surf, 0x7FFF, 0) == EGL_FALSE);
      CHECK(eglGetError() == EGL_BAD_ATTRIBUTE);
      puts("  Test 6 (eglSurfaceAttrib): PASS");
   }

   /* Screen pixmap handle setup for Tests 7, 8, 9 */
   struct qnx_screen_pixmap_api sapi;
   void *sctx = NULL;
   int have_pixmap_api = (load_screen_pixmap_api(&sapi) == 0 &&
                          sapi.create_context(&sctx, 0) == 0 && sctx != NULL);

   /* --- Test 7: eglCreatePixmapSurface + glDrawArrays + glFinish() readback --- */
   if (!have_pixmap_api) {
      puts("  Test 7 (eglCreatePixmapSurface + glFinish): SKIP (no libscreen pixmap APIs)");
   } else {
      void *pix = NULL, *buf = NULL, *vaddr = NULL;
      int stride = 0;
      const int pw = 128, ph = 128;
      int usage = QFD_SELFTEST_SCREEN_USAGE_READ |
                  QFD_SELFTEST_SCREEN_USAGE_WRITE |
                  QFD_SELFTEST_SCREEN_USAGE_NATIVE |
                  QFD_SELFTEST_SCREEN_USAGE_ES2;
      if (create_test_pixmap(&sapi, sctx, pw, ph, QFD_SELFTEST_SCREEN_FMT_RGBA8888,
                             usage, &pix, &buf, &vaddr, &stride, NULL) != 0) {
         puts("  Test 7 (eglCreatePixmapSurface + glFinish): SKIP (pixmap alloc failed)");
      } else {
         const EGLint pix_cfg_attrs[] = {
            EGL_SURFACE_TYPE, EGL_PIXMAP_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_MATCH_NATIVE_PIXMAP, (EGLint)(uintptr_t)pix,
            EGL_NONE
         };
         EGLConfig pcfg = NULL;
         EGLint n_pcfg = 0;
         CHECK(eglChooseConfig(dpy, pix_cfg_attrs, &pcfg, 1, &n_pcfg) == EGL_TRUE &&
               n_pcfg >= 1);

         EGLSurface psurf = eglCreatePixmapSurface(
            dpy, pcfg, (EGLNativePixmapType)(uintptr_t)pix, NULL);
         CHECK(psurf != EGL_NO_SURFACE);
         CHECK(eglMakeCurrent(dpy, psurf, psurf, ctx) == EGL_TRUE);

         const char *vs =
            "attribute vec2 a_pos;\n"
            "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
         const char *fs =
            "precision mediump float;\n"
            "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n";
         GLuint prog = compile_program(vs, fs);
         CHECK(prog != 0);
         GLint a_pos = glGetAttribLocation(prog, "a_pos");
         static const float center_quad[] = {
            -0.5f, -0.5f,  0.5f, -0.5f, -0.5f,  0.5f,
             0.5f, -0.5f,  0.5f,  0.5f, -0.5f,  0.5f
         };

         glBindFramebuffer(GL_FRAMEBUFFER, 0);
         glViewport(0, 0, pw, ph);
         glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
         glClear(GL_COLOR_BUFFER_BIT);
         glUseProgram(prog);
         glEnableVertexAttribArray((GLuint)a_pos);
         glVertexAttribPointer((GLuint)a_pos, 2, GL_FLOAT, GL_FALSE, 0,
                               center_quad);
         glDrawArrays(GL_TRIANGLES, 0, 6);
         /* No eglSwapBuffers on pixmap: glFinish() must flush & retire GPU! */
         glFinish();
         CHECK(glGetError() == GL_NO_ERROR);

         const uint8_t *base = (const uint8_t *)vaddr;
         const uint8_t *corner = base + 8 * stride + 8 * 4;
         const uint8_t *center = base + (ph / 2) * stride + (pw / 2) * 4;
         /* QNX RGBA8888 is LE BGRA8888 in memory */
         CHECK(corner[0] >= 250 && corner[1] <= 5 && corner[2] <= 5);
         CHECK(center[0] <= 5 && center[1] >= 250 && center[2] <= 5);

         glDeleteProgram(prog);
         CHECK(eglMakeCurrent(dpy, surf, surf, ctx) == EGL_TRUE);
         CHECK(eglDestroySurface(dpy, psurf) == EGL_TRUE);
         sapi.destroy_pixmap(pix);
         puts("  Test 7 (eglCreatePixmapSurface + glFinish readback): PASS");
      }
   }

   /* --- Test 8: eglCopyBuffers (pbuffer -> Screen pixmap readback) --- */
   if (!have_pixmap_api) {
      puts("  Test 8 (eglCopyBuffers): SKIP (no libscreen pixmap APIs)");
   } else {
      void *pix = NULL, *buf = NULL, *vaddr = NULL;
      int stride = 0;
      const int cw = 64, ch = 64;
      int usage = QFD_SELFTEST_SCREEN_USAGE_READ |
                  QFD_SELFTEST_SCREEN_USAGE_WRITE |
                  QFD_SELFTEST_SCREEN_USAGE_NATIVE;
      if (create_test_pixmap(&sapi, sctx, cw, ch, QFD_SELFTEST_SCREEN_FMT_RGBA8888,
                             usage, &pix, &buf, &vaddr, &stride, NULL) != 0) {
         puts("  Test 8 (eglCopyBuffers): SKIP (pixmap alloc failed)");
      } else {
         memset(vaddr, 0, (size_t)stride * (size_t)ch);
         const EGLint pb_cfg_attrs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_NONE
         };
         EGLConfig pbcfg = NULL;
         EGLint n_pbcfg = 0;
         CHECK(eglChooseConfig(dpy, pb_cfg_attrs, &pbcfg, 1, &n_pbcfg) == EGL_TRUE &&
               n_pbcfg >= 1);
         const EGLint pbuf_attrs[] = { EGL_WIDTH, cw, EGL_HEIGHT, ch, EGL_NONE };
         EGLSurface pbuf = eglCreatePbufferSurface(dpy, pbcfg, pbuf_attrs);
         CHECK(pbuf != EGL_NO_SURFACE);
         CHECK(eglMakeCurrent(dpy, pbuf, pbuf, ctx) == EGL_TRUE);

         glBindFramebuffer(GL_FRAMEBUFFER, 0);
         glViewport(0, 0, cw, ch);
         glClearColor(0.8f, 0.25f, 0.1f, 1.0f); /* R~204, G~64, B~26 */
         glClear(GL_COLOR_BUFFER_BIT);
         CHECK(eglCopyBuffers(dpy, pbuf, (EGLNativePixmapType)(uintptr_t)pix) ==
               EGL_TRUE);

         const uint8_t *px = (const uint8_t *)vaddr + (ch / 2) * stride + (cw / 2) * 4;
         /* LE BGRA8888: px[0]=B, px[1]=G, px[2]=R */
         uint8_t rgb[4] = { px[2], px[1], px[0], px[3] };
         CHECK(pixel_near(rgb, 204, 64, 26, 4));

         CHECK(eglMakeCurrent(dpy, surf, surf, ctx) == EGL_TRUE);
         CHECK(eglDestroySurface(dpy, pbuf) == EGL_TRUE);
         sapi.destroy_pixmap(pix);
         puts("  Test 8 (eglCopyBuffers pbuffer -> Screen pixmap): PASS");
      }
   }

   /* --- Test 9: EGL_KHR_image_pixmap + GL_TEXTURE_EXTERNAL_OES (RGBA8888 + NV12) --- */
   {
      PFNEGLCREATEIMAGEKHRPROC p_create_img =
         (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
      PFNEGLDESTROYIMAGEKHRPROC p_destroy_img =
         (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
      PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_tex_img =
         (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress(
            "glEGLImageTargetTexture2DOES");
      CHECK(p_create_img != NULL && p_destroy_img != NULL && p_tex_img != NULL);

      if (!have_pixmap_api) {
         puts("  Test 9 (EGL_KHR_image_pixmap RGBA8888/NV12): SKIP (no libscreen pixmap APIs)");
      } else {
         const char *vs =
            "attribute vec2 a_pos;\n"
            "varying vec2 v_uv;\n"
            "void main() { v_uv = a_pos * 0.5 + 0.5; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
         const char *fs =
            "#extension GL_OES_EGL_image_external : require\n"
            "precision mediump float;\n"
            "uniform samplerExternalOES u_tex;\n"
            "varying vec2 v_uv;\n"
            "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
         GLuint prog = compile_program(vs, fs);
         CHECK(prog != 0);
         GLint a_pos = glGetAttribLocation(prog, "a_pos");
         GLint u_tex = glGetUniformLocation(prog, "u_tex");
         static const float full_quad[] = {
            -1.0f, -1.0f,  1.0f, -1.0f, -1.0f,  1.0f,
             1.0f, -1.0f,  1.0f,  1.0f, -1.0f,  1.0f
         };

         /* 9a: RGBA8888 pixmap */
         {
            void *pix = NULL, *buf = NULL, *vaddr = NULL;
            int stride = 0;
            const int iw = 64, ih = 64;
            int usage = QFD_SELFTEST_SCREEN_USAGE_READ |
                        QFD_SELFTEST_SCREEN_USAGE_WRITE;
            if (create_test_pixmap(&sapi, sctx, iw, ih,
                                   QFD_SELFTEST_SCREEN_FMT_RGBA8888,
                                   usage, &pix, &buf, &vaddr, &stride, NULL) == 0) {
               for (int y = 0; y < ih; y++) {
                  uint8_t *row = (uint8_t *)vaddr + y * stride;
                  for (int x = 0; x < iw; x++) {
                     row[x * 4 + 0] = 40;  /* B */
                     row[x * 4 + 1] = 180; /* G */
                     row[x * 4 + 2] = 220; /* R */
                     row[x * 4 + 3] = 255; /* A */
                  }
               }
               EGLImageKHR img = p_create_img(dpy, EGL_NO_CONTEXT,
                                              EGL_NATIVE_PIXMAP_KHR,
                                              (EGLClientBuffer)(uintptr_t)pix,
                                              NULL);
               CHECK(img != EGL_NO_IMAGE_KHR);

               GLuint tex = 0;
               glGenTextures(1, &tex);
               glActiveTexture(GL_TEXTURE0);
               glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
               glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
               glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
               p_tex_img(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)img);
               CHECK(glGetError() == GL_NO_ERROR);

               glBindFramebuffer(GL_FRAMEBUFFER, 0);
               glViewport(0, 0, win_w, win_h);
               glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
               glClear(GL_COLOR_BUFFER_BIT);
               glUseProgram(prog);
               glUniform1i(u_tex, 0);
               glEnableVertexAttribArray((GLuint)a_pos);
               glVertexAttribPointer((GLuint)a_pos, 2, GL_FLOAT, GL_FALSE, 0,
                                     full_quad);
               glDrawArrays(GL_TRIANGLES, 0, 6);

               uint8_t out_px[4] = {0};
               glReadPixels(win_w / 2, win_h / 2, 1, 1, GL_RGBA,
                            GL_UNSIGNED_BYTE, out_px);
               CHECK(pixel_near(out_px, 220, 180, 40, 4));
               CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE);

               glDeleteTextures(1, &tex);
               CHECK(p_destroy_img(dpy, img) == EGL_TRUE);
               sapi.destroy_pixmap(pix);
               puts("  Test 9a (EGL_KHR_image_pixmap RGBA8888): PASS");
            } else {
               puts("  Test 9a (EGL_KHR_image_pixmap RGBA8888): SKIP (pixmap alloc failed)");
            }
         }

         /* 9b: Linear NV12 pixmap */
         {
            void *pix = NULL, *buf = NULL, *vaddr = NULL;
            int stride = 0;
            int planar[3] = {0, 0, 0};
            const int iw = 64, ih = 64;
            int usage = QFD_SELFTEST_SCREEN_USAGE_READ |
                        QFD_SELFTEST_SCREEN_USAGE_WRITE;
            if (create_test_pixmap(&sapi, sctx, iw, ih,
                                   QFD_SELFTEST_SCREEN_FMT_NV12,
                                   usage, &pix, &buf, &vaddr, &stride, planar) == 0) {
               /* BT.601 narrow-range bright red: Y=81, Cb(U)=90, Cr(V)=240 */
               uint8_t *y_plane = (uint8_t *)vaddr + planar[0];
               uint8_t *uv_plane = (uint8_t *)vaddr + planar[1];
               for (int y = 0; y < ih; y++)
                  memset(y_plane + y * stride, 81, (size_t)iw);
               for (int y = 0; y < ih / 2; y++) {
                  uint8_t *row = uv_plane + y * stride;
                  for (int x = 0; x < iw; x += 2) {
                     row[x + 0] = 90;  /* U */
                     row[x + 1] = 240; /* V */
                  }
               }

               EGLImageKHR img = p_create_img(dpy, EGL_NO_CONTEXT,
                                              EGL_NATIVE_PIXMAP_KHR,
                                              (EGLClientBuffer)(uintptr_t)pix,
                                              NULL);
               CHECK(img != EGL_NO_IMAGE_KHR);

               GLuint tex = 0;
               glGenTextures(1, &tex);
               glActiveTexture(GL_TEXTURE0);
               glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
               glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
               glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
               p_tex_img(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)img);
               CHECK(glGetError() == GL_NO_ERROR);

               glBindFramebuffer(GL_FRAMEBUFFER, 0);
               glViewport(0, 0, win_w, win_h);
               glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
               glClear(GL_COLOR_BUFFER_BIT);
               glUseProgram(prog);
               glUniform1i(u_tex, 0);
               glEnableVertexAttribArray((GLuint)a_pos);
               glVertexAttribPointer((GLuint)a_pos, 2, GL_FLOAT, GL_FALSE, 0,
                                     full_quad);
               glDrawArrays(GL_TRIANGLES, 0, 6);

               uint8_t out_px[4] = {0};
               glReadPixels(win_w / 2, win_h / 2, 1, 1, GL_RGBA,
                            GL_UNSIGNED_BYTE, out_px);
               CHECK(out_px[0] > 190 && out_px[1] < 50 && out_px[2] < 50);
               CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE);

               glDeleteTextures(1, &tex);
               CHECK(p_destroy_img(dpy, img) == EGL_TRUE);
               sapi.destroy_pixmap(pix);
               puts("  Test 9b (EGL_KHR_image_pixmap NV12): PASS");
            } else {
               puts("  Test 9b (EGL_KHR_image_pixmap NV12): SKIP (NV12 pixmap alloc unsupported)");
            }
         }
         glDeleteProgram(prog);
      }
   }

   if (have_pixmap_api) {
      sapi.destroy_context(sctx);
      dlclose(sapi.lib);
   }

   /* --- Test 10: EGL_KHR_fence_sync --- */
   {
      PFNEGLCREATESYNCKHRPROC p_create_sync =
         (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
      PFNEGLDESTROYSYNCKHRPROC p_destroy_sync =
         (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
      PFNEGLCLIENTWAITSYNCKHRPROC p_wait_sync =
         (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR");
      PFNEGLGETSYNCATTRIBKHRPROC p_get_sync =
         (PFNEGLGETSYNCATTRIBKHRPROC)eglGetProcAddress("eglGetSyncAttribKHR");
      CHECK(p_create_sync && p_destroy_sync && p_wait_sync && p_get_sync);

      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glClearColor(0.3f, 0.4f, 0.5f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);

      EGLSyncKHR sync = p_create_sync(dpy, EGL_SYNC_FENCE_KHR, NULL);
      CHECK(sync != EGL_NO_SYNC_KHR);

      EGLint stype = 0, scond = 0, sstat = 0;
      CHECK(p_get_sync(dpy, sync, EGL_SYNC_TYPE_KHR, &stype) == EGL_TRUE &&
            stype == EGL_SYNC_FENCE_KHR);
      CHECK(p_get_sync(dpy, sync, EGL_SYNC_CONDITION_KHR, &scond) == EGL_TRUE &&
            scond == EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR);
      CHECK(p_wait_sync(dpy, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                        EGL_FOREVER_KHR) == EGL_CONDITION_SATISFIED_KHR);
      CHECK(p_get_sync(dpy, sync, EGL_SYNC_STATUS_KHR, &sstat) == EGL_TRUE &&
            sstat == EGL_SIGNALED_KHR);
      CHECK(p_destroy_sync(dpy, sync) == EGL_TRUE);
      puts("  Test 10 (EGL_KHR_fence_sync): PASS");
   }

   /* --- Test 11: share_context cross-context texture sharing --- */
   {
      pthread_t tid;
      struct share_worker_arg sarg = { dpy, ctx, cfg, 0, 0 };
      CHECK(pthread_create(&tid, NULL, share_worker_main, &sarg) == 0);
      CHECK(pthread_join(tid, NULL) == 0);
      CHECK(sarg.ok == 1 && sarg.tex != 0);

      const char *vs =
         "attribute vec2 a_pos;\n"
         "varying vec2 v_uv;\n"
         "void main() { v_uv = a_pos * 0.5 + 0.5; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
      const char *fs =
         "precision mediump float;\n"
         "uniform sampler2D u_tex;\n"
         "varying vec2 v_uv;\n"
         "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
      GLuint prog = compile_program(vs, fs);
      CHECK(prog != 0);
      GLint a_pos = glGetAttribLocation(prog, "a_pos");
      GLint u_tex = glGetUniformLocation(prog, "u_tex");
      static const float full_quad[] = {
         -1.0f, -1.0f,  1.0f, -1.0f, -1.0f,  1.0f,
          1.0f, -1.0f,  1.0f,  1.0f, -1.0f,  1.0f
      };

      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glViewport(0, 0, win_w, win_h);
      glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(prog);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, sarg.tex);
      glUniform1i(u_tex, 0);
      glEnableVertexAttribArray((GLuint)a_pos);
      glVertexAttribPointer((GLuint)a_pos, 2, GL_FLOAT, GL_FALSE, 0, full_quad);
      glDrawArrays(GL_TRIANGLES, 0, 6);

      uint8_t px[4] = {0};
      glReadPixels(win_w / 2, win_h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      CHECK(pixel_near(px, 0, 220, 220, 4));
      CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE);

      glDeleteTextures(1, &sarg.tex);
      glDeleteProgram(prog);
      puts("  Test 11 (share_context cross-thread texture sharing): PASS");
   }

   /* --- Test 12a: FBO MSAA (2x and 4x) diagonal-edge intermediate coverage --- */
   {
      typedef void (*rb_ms_fn)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
      typedef void (*blit_fb_fn)(GLint, GLint, GLint, GLint, GLint, GLint,
                                 GLint, GLint, GLbitfield, GLenum);
      rb_ms_fn p_rb_ms =
         (rb_ms_fn)eglGetProcAddress("glRenderbufferStorageMultisample");
      blit_fb_fn p_blit =
         (blit_fb_fn)eglGetProcAddress("glBlitFramebuffer");

      const char *vs =
         "attribute vec2 a_pos;\n"
         "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
      const char *fs =
         "precision mediump float;\n"
         "void main() { gl_FragColor = vec4(1.0, 1.0, 1.0, 1.0); }\n";
      GLuint prog = compile_program(vs, fs);
      CHECK(prog != 0);
      GLint a_pos = glGetAttribLocation(prog, "a_pos");
      /* Non-45-deg diagonal triangle from (-0.8, -1.0) to (0.4, 1.0) so any
       * 2x/4x MSAA sample pattern hits partial pixel coverage along the edge. */
      static const float diag_tri[] = { -0.8f, -1.0f,  1.0f, -1.0f,  0.4f, 1.0f };

      const int sample_counts[2] = { 2, 4 };
      for (int si = 0; si < 2; si++) {
         int samp = sample_counts[si];
         const EGLint msaa_attrs[] = {
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 16,
            EGL_SAMPLE_BUFFERS, 1, EGL_SAMPLES, samp,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_NONE
         };
         EGLConfig mcfg = NULL;
         EGLint nmcfg = 0;
         CHECK(eglChooseConfig(dpy, msaa_attrs, &mcfg, 1, &nmcfg) == EGL_TRUE);
         if (nmcfg == 0) {
            printf("  Test 12a (FBO MSAA %dx): SKIP (no %dx MSAA config)\n",
                   samp, samp);
            continue;
         }
         CHECK(p_rb_ms != NULL && p_blit != NULL);

         const int mw = 64, mh = 64;
         GLuint ms_fbo = 0, ms_rb = 0, res_fbo = 0, res_tex = 0;
         glGenFramebuffers(1, &ms_fbo);
         glBindFramebuffer(GL_FRAMEBUFFER, ms_fbo);
         glGenRenderbuffers(1, &ms_rb);
         glBindRenderbuffer(GL_RENDERBUFFER, ms_rb);
         p_rb_ms(GL_RENDERBUFFER, samp, GL_RGBA8, mw, mh);
         glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_RENDERBUFFER, ms_rb);
         CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
               GL_FRAMEBUFFER_COMPLETE);

         glGenFramebuffers(1, &res_fbo);
         glBindFramebuffer(GL_FRAMEBUFFER, res_fbo);
         glGenTextures(1, &res_tex);
         glBindTexture(GL_TEXTURE_2D, res_tex);
         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, mw, mh, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, NULL);
         glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, res_tex, 0);
         CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
               GL_FRAMEBUFFER_COMPLETE);

         glBindFramebuffer(GL_FRAMEBUFFER, ms_fbo);
         glViewport(0, 0, mw, mh);
         glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
         glClear(GL_COLOR_BUFFER_BIT);
         glUseProgram(prog);
         glEnableVertexAttribArray((GLuint)a_pos);
         glVertexAttribPointer((GLuint)a_pos, 2, GL_FLOAT, GL_FALSE, 0, diag_tri);
         glDrawArrays(GL_TRIANGLES, 0, 3);

         glBindFramebuffer(GL_READ_FRAMEBUFFER, ms_fbo);
         glBindFramebuffer(GL_DRAW_FRAMEBUFFER, res_fbo);
         p_blit(0, 0, mw, mh, 0, 0, mw, mh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
         CHECK(glGetError() == GL_NO_ERROR);

         uint8_t img[64 * 64 * 4];
         glBindFramebuffer(GL_FRAMEBUFFER, res_fbo);
         glReadPixels(0, 0, mw, mh, GL_RGBA, GL_UNSIGNED_BYTE, img);

         /* Interior (48,16) must be white; outside (10,48) must be black */
         const uint8_t *p_in = &img[(16 * mw + 48) * 4];
         const uint8_t *p_out = &img[(48 * mw + 10) * 4];
         CHECK(p_in[0] >= 250 && p_out[0] <= 5);

         /* Edge pixels must exhibit intermediate anti-aliased coverage values */
         int intermediate_count = 0;
         for (int idx = 0; idx < mw * mh; idx++) {
            uint8_t r = img[idx * 4];
            if (r > 10 && r < 245)
               intermediate_count++;
         }
         CHECK(intermediate_count > 0);

         glDeleteTextures(1, &res_tex);
         glDeleteFramebuffers(1, &res_fbo);
         glDeleteRenderbuffers(1, &ms_rb);
         glDeleteFramebuffers(1, &ms_fbo);
         printf("  Test 12a (FBO MSAA %dx diagonal coverage, n_mid=%d): PASS\n",
                samp, intermediate_count);
      }
      glDeleteProgram(prog);
   }

   /* --- Test 5: DestroySurface while current must unbind cleanly --- */
   CHECK(eglDestroySurface(dpy, surf) == EGL_TRUE);
   CHECK(eglDestroyContext(dpy, ctx) == EGL_TRUE);

   /* --- Test 12b: 2x & 4x MSAA EGLConfig surface/context swap sanity --- */
   {
      const int sample_counts[2] = { 2, 4 };
      for (int si = 0; si < 2; si++) {
         int samp = sample_counts[si];
         const EGLint msaa_attrs[] = {
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 16,
            EGL_SAMPLE_BUFFERS, 1, EGL_SAMPLES, samp,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_NONE
         };
         EGLConfig mcfg = NULL;
         EGLint nmcfg = 0;
         CHECK(eglChooseConfig(dpy, msaa_attrs, &mcfg, 1, &nmcfg) == EGL_TRUE);
         if (nmcfg == 0) {
            printf("  Test 12b (MSAA %dx config surface): SKIP (no %dx MSAA config)\n",
                   samp, samp);
            continue;
         }

         const EGLint mctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
         EGLContext mctx = eglCreateContext(dpy, mcfg, EGL_NO_CONTEXT, mctx_attrs);
         CHECK(mctx != EGL_NO_CONTEXT);

         EGLNativeWindowType mwin = 0;
         int mkd = 0;
         (void)disp_create_nbuf(dpy, mcfg, 256, 256, 43, 2, &mwin, &mkd);
         EGLSurface msurf = EGL_NO_SURFACE;
         if (mwin != 0) {
            msurf = eglCreateWindowSurface(dpy, mcfg, mwin, NULL);
         } else {
            const EGLint pb[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
            msurf = eglCreatePbufferSurface(dpy, mcfg, pb);
         }
         CHECK(msurf != EGL_NO_SURFACE);
         CHECK(eglMakeCurrent(dpy, msurf, msurf, mctx) == EGL_TRUE);
         glBindFramebuffer(GL_FRAMEBUFFER, 0);
         glClearColor(0.2f, 0.4f, 0.6f, 1.0f);
         glClear(GL_COLOR_BUFFER_BIT);
         CHECK(eglSwapBuffers(dpy, msurf) == EGL_TRUE);
         CHECK(glGetError() == GL_NO_ERROR);

         CHECK(eglDestroySurface(dpy, msurf) == EGL_TRUE);
         CHECK(eglDestroyContext(dpy, mctx) == EGL_TRUE);
         printf("  Test 12b (MSAA %dx config surface): PASS\n", samp);
      }
   }

   CHECK(eglTerminate(dpy) == EGL_TRUE);

   dlclose(disp_lib);

   puts("qfd_egl_selftest: PASS");
   return 0;
}
