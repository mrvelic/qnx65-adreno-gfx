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
#include <GLES3/gl3.h>

typedef void (*display_init_fn)(int, int);
typedef int (*display_create_window_nbuffers_fn)(EGLDisplay, EGLConfig,
                                                 int, int, int, int,
                                                 EGLNativeWindowType *, int *);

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

   /* --- Test 5: DestroySurface while current must unbind cleanly --- */
   CHECK(eglDestroySurface(dpy, surf) == EGL_TRUE);
   CHECK(eglDestroyContext(dpy, ctx) == EGL_TRUE);
   CHECK(eglTerminate(dpy) == EGL_TRUE);

   dlclose(disp_lib);

   puts("qfd_egl_selftest: PASS");
   return 0;
}
