/* Context and current-state handling for the QNX EGL shim: context
 * create/destroy, make-current tracking, context queries, wait/release,
 * explicit eglGetProcAddress dispatch, and OES GL entry-point wrappers. */
#include "qnx_egl_internal.h"

/* --- Internal helpers --- */

QNX_EGL_HIDDEN void
qnx_finish_cur_glthread(void)
{
   if (g_cur_ctx && g_cur_ctx->st && g_cur_ctx->st->ctx &&
       g_cur_ctx->st->ctx->GLThread.enabled)
      _mesa_glthread_finish(g_cur_ctx->st->ctx);
}

/* --- Exported QNX Mesa EGL 1.4 entry points (qnx_egl_*) --- */

QNX_EGL_EXPORT EGLContext
qnx_egl_CreateContext(EGLDisplay dpy_in, EGLConfig config,
                      EGLContext share_context, const EGLint *attrib_list)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_context *share = (struct qnx_egl_context *)share_context;
   struct qnx_egl_context *ctx;
   const struct qnx_egl_config *cfg;
   struct st_context_attribs attribs = {0};
   enum st_context_error st_err = ST_CONTEXT_SUCCESS;
   int client_ver = 2;
   int minor_ver = 0;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_NO_CONTEXT;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_CONTEXT;
   }
   cfg = qnx_lookup_config(config);
   if (!cfg) {
      set_error(EGL_BAD_CONFIG);
      return EGL_NO_CONTEXT;
   }
   if (share && share->dpy != dpy) {
      set_error(EGL_BAD_CONTEXT);
      return EGL_NO_CONTEXT;
   }
   if (attrib_list) {
      for (const EGLint *p = attrib_list; *p != EGL_NONE; p += 2) {
         if (p[0] == EGL_CONTEXT_CLIENT_VERSION ||
             p[0] == EGL_CONTEXT_MAJOR_VERSION_KHR) {
            if (p[1] < 2 || p[1] > 3) {
               set_error(EGL_BAD_ATTRIBUTE);
               return EGL_NO_CONTEXT;
            }
            client_ver = p[1];
         } else if (p[0] == EGL_CONTEXT_MINOR_VERSION_KHR) {
            if (p[1] < 0) {
               set_error(EGL_BAD_ATTRIBUTE);
               return EGL_NO_CONTEXT;
            }
            minor_ver = p[1];
         } else if (p[0] == EGL_CONTEXT_FLAGS_KHR) {
            if (p[1] & ~(EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR |
                         EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR |
                         EGL_CONTEXT_OPENGL_ROBUST_ACCESS_BIT_KHR)) {
               set_error(EGL_BAD_ATTRIBUTE);
               return EGL_NO_CONTEXT;
            }
         } else {
            set_error(EGL_BAD_ATTRIBUTE);
            return EGL_NO_CONTEXT;
         }
      }
   }

   ctx = (struct qnx_egl_context *)calloc(1, sizeof(*ctx));
   if (!ctx) {
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_CONTEXT;
   }
   ctx->dpy = dpy;
   ctx->config = cfg;
   ctx->client_version = client_ver;

   attribs.profile = API_OPENGLES2;
   attribs.major = client_ver;
   attribs.minor = minor_ver;
   {
      const char *ne = getenv("QFD_NO_ERROR");
      if (ne && strcmp(ne, "1") == 0)
         attribs.flags |= ST_CONTEXT_FLAG_NO_ERROR;
   }
   {
      const char *re = getenv("QFD_RELAXED_ES");
      if (re && strcmp(re, "1") == 0)
         attribs.options.allow_glsl_relaxed_es = true;
   }
   qnx_init_visual_for_config(&attribs.visual, cfg);

   ctx->st = st_api_create_context(&dpy->fscreen, &attribs, &st_err,
                                   share ? share->st : NULL);
   if (!ctx->st) {
      free(ctx);
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_CONTEXT;
   }

   {
      const char *gt = getenv("QFD_GLTHREAD");
      bool force_glthread = (gt && strcmp(gt, "force") == 0);
      bool disable_glthread = (gt && strcmp(gt, "0") == 0);
      bool enable_glthread = !disable_glthread && (share == NULL || force_glthread);

      if (enable_glthread && ctx->st->ctx) {
         if (ctx->st->ctx->screen) {
            struct pipe_caps *caps = (struct pipe_caps *)&ctx->st->ctx->screen->caps;
            caps->map_unsynchronized_thread_safe = true;
            caps->allow_mapped_buffers_during_execution = true;
         }
         _mesa_glthread_init(ctx->st->ctx);
         fprintf(stderr, "qnx_egl: glthread enabled=%d\n",
                 ctx->st->ctx->GLThread.enabled ? 1 : 0);
      }
   }
   if (qnx_egl_trace_enabled()) {
      fprintf(stderr,
              "qnx_egl_trace: CreateContext ver=%d.%d cfg=%d share=%p -> ctx=%p\n",
              client_ver, minor_ver, cfg->config_id, (void *)share, (void *)ctx);
   }
   set_error(EGL_SUCCESS);
   return (EGLContext)ctx;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_DestroyContext(EGLDisplay dpy_in, EGLContext ctx_in)
{
   struct qnx_egl_context *ctx = (struct qnx_egl_context *)ctx_in;

   if (dpy_in != (EGLDisplay)&g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!ctx) {
      set_error(EGL_BAD_CONTEXT);
      return EGL_FALSE;
   }
   if (g_cur_ctx == ctx) {
      qnx_finish_cur_glthread();
      st_api_make_current(NULL, NULL, NULL);
      g_cur_ctx = NULL;
      g_cur_draw = NULL;
      g_cur_read = NULL;
   }
   if (ctx->st)
      st_destroy_context(ctx->st);
   free(ctx);
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_MakeCurrent(EGLDisplay dpy_in, EGLSurface draw_in,
                    EGLSurface read_in, EGLContext ctx_in)
{
   struct qnx_egl_context *ctx = (struct qnx_egl_context *)ctx_in;
   struct qnx_egl_surface *draw = (struct qnx_egl_surface *)draw_in;
   struct qnx_egl_surface *read = (struct qnx_egl_surface *)read_in;

   if (dpy_in != (EGLDisplay)&g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!__atomic_load_n(&g_default_dpy.initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!ctx && !g_cur_ctx) {
      g_cur_draw = NULL;
      g_cur_read = NULL;
      if (qnx_egl_trace_enabled()) {
         fprintf(stderr,
                 "qnx_egl_trace: MakeCurrent(unbind-noop) draw=%p read=%p ctx=%p -> TRUE\n",
                 (void *)draw, (void *)read, (void *)ctx);
      }
      set_error(EGL_SUCCESS);
      return EGL_TRUE;
   }
   qnx_finish_cur_glthread();
   if (!st_api_make_current(ctx ? ctx->st : NULL,
                            draw ? &draw->base : NULL,
                            read ? &read->base : NULL)) {
      if (qnx_egl_trace_enabled()) {
         fprintf(stderr,
                 "qnx_egl_trace: MakeCurrent draw=%p read=%p ctx=%p -> BAD_MATCH\n",
                 (void *)draw, (void *)read, (void *)ctx);
      }
      set_error(EGL_BAD_MATCH);
      return EGL_FALSE;
   }
   g_cur_ctx = ctx;
   g_cur_draw = draw;
   g_cur_read = read;
   if (qnx_egl_trace_enabled()) {
      fprintf(stderr,
              "qnx_egl_trace: MakeCurrent draw=%p read=%p ctx=%p -> TRUE\n",
              (void *)draw, (void *)read, (void *)ctx);
   }
#ifdef __QNXNTO__
   if (ctx) {
      static __thread int render_cpu_applied = 0;
      if (!render_cpu_applied) {
         /* Optional CPU pinning via QFD_RENDER_CPU (default -1 unpinned;
          * pinning a thread that spawns child/core threads causes QNX
          * RUNMASK inheritance). */
         int cpu = qnx_parse_cpu_env("QFD_RENDER_CPU", -1);
         render_cpu_applied = 1;
         if (cpu >= 0) {
            int rc = ThreadCtl(_NTO_TCTL_RUNMASK,
                               (void *)(uintptr_t)(1u << (unsigned)cpu));
            fprintf(stderr, "qnx_egl: render thread pinned to cpu %d (rc=%d)\n",
                    cpu, rc);
         }
      }
   }
#endif
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLContext
qnx_egl_GetCurrentContext(void)
{
   return (EGLContext)g_cur_ctx;
}

QNX_EGL_EXPORT EGLSurface
qnx_egl_GetCurrentSurface(EGLint readdraw)
{
   if (readdraw == EGL_READ)
      return (EGLSurface)g_cur_read;
   if (readdraw == EGL_DRAW)
      return (EGLSurface)g_cur_draw;
   set_error(EGL_BAD_PARAMETER);
   return EGL_NO_SURFACE;
}

QNX_EGL_EXPORT EGLDisplay
qnx_egl_GetCurrentDisplay(void)
{
   return g_cur_ctx ? (EGLDisplay)g_cur_ctx->dpy : EGL_NO_DISPLAY;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_QueryContext(EGLDisplay dpy_in, EGLContext ctx_in,
                     EGLint attribute, EGLint *value)
{
   struct qnx_egl_context *ctx = (struct qnx_egl_context *)ctx_in;

   if (dpy_in != (EGLDisplay)&g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!ctx) {
      set_error(EGL_BAD_CONTEXT);
      return EGL_FALSE;
   }
   if (!value) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }
   set_error(EGL_SUCCESS);
   switch (attribute) {
   case EGL_CONFIG_ID:
      *value = ctx->config ? ctx->config->config_id : 1;
      break;
   case EGL_CONTEXT_CLIENT_TYPE:    *value = EGL_OPENGL_ES_API; break;
   case EGL_CONTEXT_CLIENT_VERSION: *value = ctx->client_version; break;
   case EGL_RENDER_BUFFER:          *value = EGL_BACK_BUFFER; break;
   default:
      set_error(EGL_BAD_ATTRIBUTE);
      return EGL_FALSE;
   }
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_WaitClient(void)
{
   if (g_cur_ctx && g_cur_ctx->st && g_cur_ctx->dpy &&
       g_cur_ctx->dpy->fscreen.screen) {
      qnx_finish_cur_glthread();
      if (g_cur_draw && g_cur_draw->is_pixmap && g_cur_draw->base.flush_front) {
         g_cur_draw->base.flush_front(g_cur_ctx->st, &g_cur_draw->base,
                                      ST_ATTACHMENT_BACK_LEFT);
      } else {
         struct pipe_screen *pscreen = g_cur_ctx->dpy->fscreen.screen;
         struct pipe_fence_handle *fence = NULL;
         st_context_flush(g_cur_ctx->st, ST_FLUSH_WAIT, &fence, NULL, NULL);
         if (fence) {
            pscreen->fence_finish(pscreen, g_cur_ctx->st->pipe, fence,
                                  5000000000ULL);
            pscreen->fence_reference(pscreen, &fence, NULL);
         }
      }
   }
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_WaitGL(void)
{
   return qnx_egl_WaitClient();
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_WaitNative(EGLint engine)
{
   (void)engine;
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_ReleaseThread(void)
{
   if (g_cur_ctx) {
      qnx_finish_cur_glthread();
      st_api_make_current(NULL, NULL, NULL);
      g_cur_ctx = NULL;
      g_cur_draw = NULL;
      g_cur_read = NULL;
   }
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

struct qnx_egl_proc_entry {
   const char *name;
   __eglMustCastToProperFunctionPointerType fn;
};

#define QNX_PROC_ENTRY(sym) \
   { "egl" #sym, (__eglMustCastToProperFunctionPointerType)qnx_egl_##sym }

QNX_EGL_EXPORT __eglMustCastToProperFunctionPointerType
qnx_egl_GetProcAddress(const char *procname)
{
   static const struct qnx_egl_proc_entry egl_procs[] = {
      QNX_PROC_ENTRY(GetError),
      QNX_PROC_ENTRY(GetDisplay),
      QNX_PROC_ENTRY(Initialize),
      QNX_PROC_ENTRY(Terminate),
      QNX_PROC_ENTRY(QueryString),
      QNX_PROC_ENTRY(GetConfigs),
      QNX_PROC_ENTRY(ChooseConfig),
      QNX_PROC_ENTRY(GetConfigAttrib),
      QNX_PROC_ENTRY(CreateWindowSurface),
      QNX_PROC_ENTRY(CreatePbufferSurface),
      QNX_PROC_ENTRY(CreatePixmapSurface),
      QNX_PROC_ENTRY(DestroySurface),
      QNX_PROC_ENTRY(QuerySurface),
      QNX_PROC_ENTRY(SurfaceAttrib),
      QNX_PROC_ENTRY(BindAPI),
      QNX_PROC_ENTRY(QueryAPI),
      QNX_PROC_ENTRY(CreateContext),
      QNX_PROC_ENTRY(DestroyContext),
      QNX_PROC_ENTRY(MakeCurrent),
      QNX_PROC_ENTRY(GetCurrentContext),
      QNX_PROC_ENTRY(GetCurrentSurface),
      QNX_PROC_ENTRY(GetCurrentDisplay),
      QNX_PROC_ENTRY(QueryContext),
      QNX_PROC_ENTRY(SwapInterval),
      QNX_PROC_ENTRY(SwapBuffers),
      QNX_PROC_ENTRY(CopyBuffers),
      QNX_PROC_ENTRY(WaitClient),
      QNX_PROC_ENTRY(WaitGL),
      QNX_PROC_ENTRY(WaitNative),
      QNX_PROC_ENTRY(ReleaseThread),
      QNX_PROC_ENTRY(GetProcAddress),
      QNX_PROC_ENTRY(CreateImageKHR),
      QNX_PROC_ENTRY(DestroyImageKHR),
      QNX_PROC_ENTRY(CreateSyncKHR),
      QNX_PROC_ENTRY(DestroySyncKHR),
      QNX_PROC_ENTRY(ClientWaitSyncKHR),
      QNX_PROC_ENTRY(GetSyncAttribKHR),
   };

   if (!procname)
      return NULL;

   if (strncmp(procname, "egl", 3) == 0) {
      for (unsigned i = 0; i < sizeof(egl_procs) / sizeof(egl_procs[0]); i++) {
         if (strcmp(procname, egl_procs[i].name) == 0)
            return egl_procs[i].fn;
      }
      return NULL;
   }

   if (strncmp(procname, "gl", 2) == 0) {
      return (__eglMustCastToProperFunctionPointerType)
         _mesa_glapi_get_proc_address(procname);
   }

   return NULL;
}

#ifndef QFD_HOST_TEST
extern void glProgramBinary(GLuint program, GLenum binaryFormat,
                            const void *binary, GLsizei length);
extern void glGetProgramBinary(GLuint program, GLsizei bufSize,
                               GLsizei *length, GLenum *binaryFormat,
                               void *binary);
QNX_EGL_EXPORT void glProgramBinaryOES(GLuint program, GLenum binaryFormat,
                                       const void *binary, GLint length);
QNX_EGL_EXPORT void glGetProgramBinaryOES(GLuint program, GLsizei bufSize,
                                          GLsizei *length,
                                          GLenum *binaryFormat, void *binary);
QNX_EGL_EXPORT void glEGLImageTargetTexture2DOES(GLenum target,
                                                 GLeglImageOES image);

QNX_EGL_EXPORT void
glProgramBinaryOES(GLuint program, GLenum binaryFormat,
                   const void *binary, GLint length)
{
   glProgramBinary(program, binaryFormat, binary, (GLsizei)length);
}

QNX_EGL_EXPORT void
glGetProgramBinaryOES(GLuint program, GLsizei bufSize, GLsizei *length,
                      GLenum *binaryFormat, void *binary)
{
   glGetProgramBinary(program, bufSize, length, binaryFormat, binary);
}

QNX_EGL_EXPORT void
glEGLImageTargetTexture2DOES(GLenum target, GLeglImageOES image)
{
   typedef void (*fn_t)(GLenum, GLeglImageOES);
   static fn_t fn = NULL;
   fn_t p = __atomic_load_n(&fn, __ATOMIC_ACQUIRE);

   if (!p) {
      p = (fn_t)_mesa_glapi_get_proc_address("glEGLImageTargetTexture2DOES");
      if (p)
         __atomic_store_n(&fn, p, __ATOMIC_RELEASE);
   }
   if (p)
      p(target, image);
}
#endif
