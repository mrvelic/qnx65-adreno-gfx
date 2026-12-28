#ifndef EGL_EGLEXT_PROTOTYPES
#define EGL_EGLEXT_PROTOTYPES 1
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>

#define QNX_EGL_EXPORT __attribute__((visibility("default")))

/* Implemented in libGLESv2.so.1 so Mesa/glapi has a single instance. */
extern EGLint qnx_egl_GetError(void);
extern EGLDisplay qnx_egl_GetDisplay(EGLNativeDisplayType display_id);
extern EGLBoolean qnx_egl_Initialize(EGLDisplay dpy, EGLint *major, EGLint *minor);
extern EGLBoolean qnx_egl_Terminate(EGLDisplay dpy);
extern const char *qnx_egl_QueryString(EGLDisplay dpy, EGLint name);
extern EGLBoolean qnx_egl_GetConfigs(EGLDisplay dpy, EGLConfig *configs,
                                     EGLint config_size, EGLint *num_config);
extern EGLBoolean qnx_egl_ChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                                       EGLConfig *configs, EGLint config_size,
                                       EGLint *num_config);
extern EGLBoolean qnx_egl_GetConfigAttrib(EGLDisplay dpy, EGLConfig config,
                                          EGLint attribute, EGLint *value);
extern EGLSurface qnx_egl_CreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                              EGLNativeWindowType win,
                                              const EGLint *attrib_list);
extern EGLSurface qnx_egl_CreatePbufferSurface(EGLDisplay dpy, EGLConfig config,
                                               const EGLint *attrib_list);
extern EGLSurface qnx_egl_CreatePixmapSurface(EGLDisplay dpy, EGLConfig config,
                                              EGLNativePixmapType pixmap,
                                              const EGLint *attrib_list);
extern EGLBoolean qnx_egl_DestroySurface(EGLDisplay dpy, EGLSurface surface);
extern EGLBoolean qnx_egl_QuerySurface(EGLDisplay dpy, EGLSurface surface,
                                       EGLint attribute, EGLint *value);
extern EGLBoolean qnx_egl_SurfaceAttrib(EGLDisplay dpy, EGLSurface surface,
                                        EGLint attribute, EGLint value);
extern EGLBoolean qnx_egl_BindAPI(EGLenum api);
extern EGLenum qnx_egl_QueryAPI(void);
extern EGLContext qnx_egl_CreateContext(EGLDisplay dpy, EGLConfig config,
                                        EGLContext share_context,
                                        const EGLint *attrib_list);
extern EGLBoolean qnx_egl_DestroyContext(EGLDisplay dpy, EGLContext ctx);
extern EGLBoolean qnx_egl_MakeCurrent(EGLDisplay dpy, EGLSurface draw,
                                      EGLSurface read, EGLContext ctx);
extern EGLContext qnx_egl_GetCurrentContext(void);
extern EGLSurface qnx_egl_GetCurrentSurface(EGLint readdraw);
extern EGLDisplay qnx_egl_GetCurrentDisplay(void);
extern EGLBoolean qnx_egl_QueryContext(EGLDisplay dpy, EGLContext ctx,
                                       EGLint attribute, EGLint *value);
extern EGLBoolean qnx_egl_SwapInterval(EGLDisplay dpy, EGLint interval);
extern EGLBoolean qnx_egl_SwapBuffers(EGLDisplay dpy, EGLSurface surface);
extern EGLBoolean qnx_egl_CopyBuffers(EGLDisplay dpy, EGLSurface surface,
                                      EGLNativePixmapType target);
extern EGLBoolean qnx_egl_WaitClient(void);
extern EGLBoolean qnx_egl_WaitGL(void);
extern EGLBoolean qnx_egl_WaitNative(EGLint engine);
extern EGLBoolean qnx_egl_ReleaseThread(void);
extern __eglMustCastToProperFunctionPointerType
qnx_egl_GetProcAddress(const char *procname);
extern EGLImageKHR qnx_egl_CreateImageKHR(EGLDisplay dpy, EGLContext ctx,
                                          EGLenum target, EGLClientBuffer buffer,
                                          const EGLint *attrib_list);
extern EGLBoolean qnx_egl_DestroyImageKHR(EGLDisplay dpy, EGLImageKHR image);
extern EGLSyncKHR qnx_egl_CreateSyncKHR(EGLDisplay dpy, EGLenum type,
                                        const EGLint *attrib_list);
extern EGLBoolean qnx_egl_DestroySyncKHR(EGLDisplay dpy, EGLSyncKHR sync);
extern EGLint qnx_egl_ClientWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync,
                                        EGLint flags, EGLTimeKHR timeout);
extern EGLBoolean qnx_egl_GetSyncAttribKHR(EGLDisplay dpy, EGLSyncKHR sync,
                                           EGLint attribute, EGLint *value);

QNX_EGL_EXPORT EGLint eglGetError(void)
{
   return qnx_egl_GetError();
}

QNX_EGL_EXPORT EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id)
{
   return qnx_egl_GetDisplay(display_id);
}

QNX_EGL_EXPORT EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
   return qnx_egl_Initialize(dpy, major, minor);
}

QNX_EGL_EXPORT EGLBoolean eglTerminate(EGLDisplay dpy)
{
   return qnx_egl_Terminate(dpy);
}

QNX_EGL_EXPORT const char *eglQueryString(EGLDisplay dpy, EGLint name)
{
   return qnx_egl_QueryString(dpy, name);
}

QNX_EGL_EXPORT EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs,
                                        EGLint config_size, EGLint *num_config)
{
   return qnx_egl_GetConfigs(dpy, configs, config_size, num_config);
}

QNX_EGL_EXPORT EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                                          EGLConfig *configs, EGLint config_size,
                                          EGLint *num_config)
{
   return qnx_egl_ChooseConfig(dpy, attrib_list, configs, config_size, num_config);
}

QNX_EGL_EXPORT EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config,
                                             EGLint attribute, EGLint *value)
{
   return qnx_egl_GetConfigAttrib(dpy, config, attribute, value);
}

QNX_EGL_EXPORT EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                                 EGLNativeWindowType win,
                                                 const EGLint *attrib_list)
{
   return qnx_egl_CreateWindowSurface(dpy, config, win, attrib_list);
}

QNX_EGL_EXPORT EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config,
                                                  const EGLint *attrib_list)
{
   return qnx_egl_CreatePbufferSurface(dpy, config, attrib_list);
}

QNX_EGL_EXPORT EGLSurface eglCreatePixmapSurface(EGLDisplay dpy, EGLConfig config,
                                                 EGLNativePixmapType pixmap,
                                                 const EGLint *attrib_list)
{
   return qnx_egl_CreatePixmapSurface(dpy, config, pixmap, attrib_list);
}

QNX_EGL_EXPORT EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface)
{
   return qnx_egl_DestroySurface(dpy, surface);
}

QNX_EGL_EXPORT EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface,
                                          EGLint attribute, EGLint *value)
{
   return qnx_egl_QuerySurface(dpy, surface, attribute, value);
}

QNX_EGL_EXPORT EGLBoolean eglSurfaceAttrib(EGLDisplay dpy, EGLSurface surface,
                                           EGLint attribute, EGLint value)
{
   return qnx_egl_SurfaceAttrib(dpy, surface, attribute, value);
}

QNX_EGL_EXPORT EGLBoolean eglBindAPI(EGLenum api)
{
   return qnx_egl_BindAPI(api);
}

QNX_EGL_EXPORT EGLenum eglQueryAPI(void)
{
   return qnx_egl_QueryAPI();
}

QNX_EGL_EXPORT EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config,
                                           EGLContext share_context,
                                           const EGLint *attrib_list)
{
   return qnx_egl_CreateContext(dpy, config, share_context, attrib_list);
}

QNX_EGL_EXPORT EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
   return qnx_egl_DestroyContext(dpy, ctx);
}

QNX_EGL_EXPORT EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw,
                                         EGLSurface read, EGLContext ctx)
{
   return qnx_egl_MakeCurrent(dpy, draw, read, ctx);
}

QNX_EGL_EXPORT EGLContext eglGetCurrentContext(void)
{
   return qnx_egl_GetCurrentContext();
}

QNX_EGL_EXPORT EGLSurface eglGetCurrentSurface(EGLint readdraw)
{
   return qnx_egl_GetCurrentSurface(readdraw);
}

QNX_EGL_EXPORT EGLDisplay eglGetCurrentDisplay(void)
{
   return qnx_egl_GetCurrentDisplay();
}

QNX_EGL_EXPORT EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx,
                                          EGLint attribute, EGLint *value)
{
   return qnx_egl_QueryContext(dpy, ctx, attribute, value);
}

QNX_EGL_EXPORT EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval)
{
   return qnx_egl_SwapInterval(dpy, interval);
}

QNX_EGL_EXPORT EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
{
   return qnx_egl_SwapBuffers(dpy, surface);
}

QNX_EGL_EXPORT EGLBoolean eglCopyBuffers(EGLDisplay dpy, EGLSurface surface,
                                         EGLNativePixmapType target)
{
   return qnx_egl_CopyBuffers(dpy, surface, target);
}

QNX_EGL_EXPORT EGLBoolean eglWaitClient(void)
{
   return qnx_egl_WaitClient();
}

QNX_EGL_EXPORT EGLBoolean eglWaitGL(void)
{
   return qnx_egl_WaitGL();
}

QNX_EGL_EXPORT EGLBoolean eglWaitNative(EGLint engine)
{
   return qnx_egl_WaitNative(engine);
}

QNX_EGL_EXPORT EGLBoolean eglReleaseThread(void)
{
   return qnx_egl_ReleaseThread();
}

QNX_EGL_EXPORT __eglMustCastToProperFunctionPointerType
eglGetProcAddress(const char *procname)
{
   return qnx_egl_GetProcAddress(procname);
}

QNX_EGL_EXPORT EGLImageKHR eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx,
                                             EGLenum target, EGLClientBuffer buffer,
                                             const EGLint *attrib_list)
{
   return qnx_egl_CreateImageKHR(dpy, ctx, target, buffer, attrib_list);
}

QNX_EGL_EXPORT EGLBoolean eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR image)
{
   return qnx_egl_DestroyImageKHR(dpy, image);
}

QNX_EGL_EXPORT EGLSyncKHR eglCreateSyncKHR(EGLDisplay dpy, EGLenum type,
                                           const EGLint *attrib_list)
{
   return qnx_egl_CreateSyncKHR(dpy, type, attrib_list);
}

QNX_EGL_EXPORT EGLBoolean eglDestroySyncKHR(EGLDisplay dpy, EGLSyncKHR sync)
{
   return qnx_egl_DestroySyncKHR(dpy, sync);
}

QNX_EGL_EXPORT EGLint eglClientWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync,
                                           EGLint flags, EGLTimeKHR timeout)
{
   return qnx_egl_ClientWaitSyncKHR(dpy, sync, flags, timeout);
}

QNX_EGL_EXPORT EGLBoolean eglGetSyncAttribKHR(EGLDisplay dpy, EGLSyncKHR sync,
                                              EGLint attribute, EGLint *value)
{
   return qnx_egl_GetSyncAttribKHR(dpy, sync, attribute, value);
}
