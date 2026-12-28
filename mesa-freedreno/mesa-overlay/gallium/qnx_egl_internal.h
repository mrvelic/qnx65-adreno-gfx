/* Shared declarations for the QNX EGL 1.4 / GLESv2 shim.
 *
 * qnx_egl.c holds the EGL core (display lifecycle, config, API state and
 * every shared global); qnx_egl_screen.c the Gallium-side screen glue,
 * qnx_egl_surface.c the surface lifecycle, qnx_egl_swap.c the async
 * fence-then-post swap machinery and qnx_egl_context.c context /
 * current-state handling.  Everything shared lives here so all TUs see
 * identical struct layouts, constants and prototypes.
 */
#ifndef QNX_EGL_INTERNAL_H
#define QNX_EGL_INTERNAL_H

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __QNXNTO__
#include <sys/mman.h>
#include <sys/neutrino.h>
#endif

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "drm-uapi/drm_fourcc.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "frontend/api.h"
#include "frontend/winsys_handle.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "compiler/glsl_types.h"
#include "glapi/glapi/glapi.h"
#include "main/glthread.h"
#include "state_tracker/st_context.h"
#include "freedreno_screen.h"

#define QNX_EGL_EXPORT __attribute__((visibility("default")))
#define QNX_EGL_HIDDEN __attribute__((visibility("hidden")))

#define QNX_EGL_MAX_BUFFERS 3
/* Screen writes RENDER_BUFFER_COUNT pointers; size scratch arrays generously
 * so a window with more buffers can never overflow the stack. */
#define QNX_EGL_SCRATCH_BUFFERS 8
#define QNX_SWAP_Q_SIZE 4

/* Verified QNX 6.5 Screen property constants on Audi MHI2Q */
enum {
   QNX_SCREEN_PROPERTY_BUFFER_SIZE = 0x05,
   QNX_SCREEN_PROPERTY_FORMAT = 0x0e,
   QNX_SCREEN_PROPERTY_FRONT_BUFFER = 0x0f,
   QNX_SCREEN_PROPERTY_POINTER = 0x22,
   QNX_SCREEN_PROPERTY_RENDER_BUFFERS = 0x25,
   QNX_SCREEN_PROPERTY_SIZE = 0x28,
   QNX_SCREEN_PROPERTY_STRIDE = 0x2c,
   QNX_SCREEN_PROPERTY_SWAP_INTERVAL = 0x2d,
   QNX_SCREEN_PROPERTY_USAGE = 0x30,
   QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT = 0x35,
   QNX_SCREEN_PROPERTY_PHYSICAL_ADDRESS = 0x37,
   QNX_SCREEN_FORMAT_RGBA8888 = 8,
   QNX_SCREEN_POST_DIRECT = 0,
   QNX_SCREEN_POST_DEFER = 4,
   QNX_SCREEN_POST_FLUSH = 8,
   QNX_GSL_SMMU_FLAGS_SCREEN = 0x1600
};

typedef void *qnx_screen_window_t;
typedef void *qnx_screen_buffer_t;

typedef int (*qnx_screen_get_window_iv_fn)(qnx_screen_window_t, int, int *);
typedef int (*qnx_screen_set_window_iv_fn)(qnx_screen_window_t, int, const int *);
typedef int (*qnx_screen_get_window_pv_fn)(qnx_screen_window_t, int, void **);
typedef int (*qnx_screen_get_buffer_iv_fn)(qnx_screen_buffer_t, int, int *);
typedef int (*qnx_screen_get_buffer_pv_fn)(qnx_screen_buffer_t, int, void **);
typedef int (*qnx_screen_get_buffer_llv_fn)(qnx_screen_buffer_t, int,
                                            long long *);
typedef int (*qnx_screen_post_window_fn)(qnx_screen_window_t,
                                         qnx_screen_buffer_t, int,
                                         const int *, int);

struct qnx_screen_fns {
   void *lib;
   qnx_screen_get_window_iv_fn get_window_iv;
   qnx_screen_set_window_iv_fn set_window_iv;
   qnx_screen_get_window_pv_fn get_window_pv;
   qnx_screen_get_buffer_iv_fn get_buffer_iv;
   qnx_screen_get_buffer_pv_fn get_buffer_pv;
   qnx_screen_get_buffer_llv_fn get_buffer_llv;
   qnx_screen_post_window_fn post_window;
};

struct qnx_egl_display {
   struct pipe_frontend_screen fscreen;
   struct qnx_screen_fns screen;
   int initialized;
   uint32_t next_drawable_id;
};

struct qnx_swap_item {
   unsigned idx;
   struct pipe_fence_handle *fence;
};

struct qnx_egl_surface {
   struct pipe_frontend_drawable base;
   struct st_visual visual;
   struct qnx_egl_display *dpy;
   qnx_screen_window_t native_win;
   int is_pbuffer;
   int zero_copy;
   unsigned width;
   unsigned height;
   unsigned buf_count;
   unsigned cur_idx;
   int swap_interval;
   qnx_screen_buffer_t screen_bufs[QNX_EGL_MAX_BUFFERS];
   void *screen_vaddrs[QNX_EGL_MAX_BUFFERS];
   int screen_strides[QNX_EGL_MAX_BUFFERS];
   uint32_t screen_sizes[QNX_EGL_MAX_BUFFERS];
   struct pipe_resource *color_rscs[QNX_EGL_MAX_BUFFERS];
   struct pipe_fence_handle *buf_fences[QNX_EGL_MAX_BUFFERS];
   struct pipe_resource *depth_rsc;
   /* Async fence-then-post swap updater thread (mirrors eglsub-screen.so). */
   pthread_t swap_thread;
   int swap_thread_started;
   int swap_shutdown;
   pthread_mutex_t swap_mtx;
   pthread_cond_t swap_cond;
   struct qnx_swap_item swap_q[QNX_SWAP_Q_SIZE];
   unsigned swap_q_head;
   unsigned swap_q_tail;
   int buf_pending[QNX_EGL_MAX_BUFFERS];
   int swap_in_progress;
   int last_posted_idx;
   int updater_sleeping;
   int main_sleeping;
};

struct qnx_egl_context {
   struct qnx_egl_display *dpy;
   struct st_context *st;
   int client_version;
};

/* Device-side helpers implemented by the QNX DRM winsys. */
extern struct fd_bo *qnx_bo_from_external(struct fd_device *dev, void *vaddr,
                                          uint32_t paddr_lo, uint32_t size,
                                          uint32_t smmu_flags);
extern int qnx_device_send_swap_buffer_msg(struct fd_device *dev,
                                           int swap_interval);

/* Forward prototypes for -Werror=missing-prototypes */
QNX_EGL_EXPORT EGLint qnx_egl_GetError(void);
QNX_EGL_EXPORT EGLDisplay qnx_egl_GetDisplay(EGLNativeDisplayType display_id);
QNX_EGL_EXPORT EGLBoolean qnx_egl_Initialize(EGLDisplay dpy_in, EGLint *major, EGLint *minor);
QNX_EGL_EXPORT EGLBoolean qnx_egl_Terminate(EGLDisplay dpy_in);
QNX_EGL_EXPORT const char *qnx_egl_QueryString(EGLDisplay dpy_in, EGLint name);
QNX_EGL_EXPORT EGLBoolean qnx_egl_GetConfigs(EGLDisplay dpy_in, EGLConfig *configs, EGLint config_size, EGLint *num_config);
QNX_EGL_EXPORT EGLBoolean qnx_egl_ChooseConfig(EGLDisplay dpy_in, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config);
QNX_EGL_EXPORT EGLBoolean qnx_egl_GetConfigAttrib(EGLDisplay dpy_in, EGLConfig config, EGLint attribute, EGLint *value);
QNX_EGL_EXPORT EGLSurface qnx_egl_CreateWindowSurface(EGLDisplay dpy_in, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list);
QNX_EGL_EXPORT EGLSurface qnx_egl_CreatePbufferSurface(EGLDisplay dpy_in, EGLConfig config, const EGLint *attrib_list);
QNX_EGL_EXPORT EGLBoolean qnx_egl_DestroySurface(EGLDisplay dpy_in, EGLSurface surface);
QNX_EGL_EXPORT EGLBoolean qnx_egl_QuerySurface(EGLDisplay dpy_in, EGLSurface surface, EGLint attribute, EGLint *value);
QNX_EGL_EXPORT EGLBoolean qnx_egl_BindAPI(EGLenum api);
QNX_EGL_EXPORT EGLenum qnx_egl_QueryAPI(void);
QNX_EGL_EXPORT EGLContext qnx_egl_CreateContext(EGLDisplay dpy_in, EGLConfig config, EGLContext share_context, const EGLint *attrib_list);
QNX_EGL_EXPORT EGLBoolean qnx_egl_DestroyContext(EGLDisplay dpy_in, EGLContext ctx_in);
QNX_EGL_EXPORT EGLBoolean qnx_egl_MakeCurrent(EGLDisplay dpy_in, EGLSurface draw_in, EGLSurface read_in, EGLContext ctx_in);
QNX_EGL_EXPORT EGLContext qnx_egl_GetCurrentContext(void);
QNX_EGL_EXPORT EGLSurface qnx_egl_GetCurrentSurface(EGLint readdraw);
QNX_EGL_EXPORT EGLDisplay qnx_egl_GetCurrentDisplay(void);
QNX_EGL_EXPORT EGLBoolean qnx_egl_QueryContext(EGLDisplay dpy_in, EGLContext ctx_in, EGLint attribute, EGLint *value);
QNX_EGL_EXPORT EGLBoolean qnx_egl_SwapInterval(EGLDisplay dpy_in, EGLint interval);
QNX_EGL_EXPORT EGLBoolean qnx_egl_SwapBuffers(EGLDisplay dpy_in, EGLSurface surface);
QNX_EGL_EXPORT EGLBoolean qnx_egl_WaitClient(void);
QNX_EGL_EXPORT EGLBoolean qnx_egl_WaitGL(void);
QNX_EGL_EXPORT EGLBoolean qnx_egl_WaitNative(EGLint engine);
QNX_EGL_EXPORT EGLBoolean qnx_egl_ReleaseThread(void);
QNX_EGL_EXPORT __eglMustCastToProperFunctionPointerType qnx_egl_GetProcAddress(const char *procname);

/* Shared EGL state; defined in qnx_egl.c. */
extern QNX_EGL_HIDDEN struct qnx_egl_display g_default_dpy;
extern QNX_EGL_HIDDEN __thread EGLint g_last_error;
extern QNX_EGL_HIDDEN __thread struct qnx_egl_context *g_cur_ctx;
extern QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_draw;
extern QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_read;
extern QNX_EGL_HIDDEN int g_single_config_token;
extern QNX_EGL_HIDDEN int g_nods_config_token;

static inline int
qnx_is_valid_config(EGLConfig cfg)
{
   return cfg == (EGLConfig)&g_single_config_token ||
          cfg == (EGLConfig)&g_nods_config_token;
}

static inline int
qnx_config_has_ds(EGLConfig cfg)
{
   return cfg == (EGLConfig)&g_single_config_token;
}

/* Shared internal helpers; hidden visibility keeps them out of the
 * dynamic symbol table next to the qnx_egl_* exports. */
QNX_EGL_HIDDEN void set_error(EGLint err);
QNX_EGL_HIDDEN int qnx_load_screen_fns(struct qnx_screen_fns *fns);
QNX_EGL_HIDDEN int qnx_fscreen_get_param(struct pipe_frontend_screen *fscreen,
                                         enum st_manager_param param);
QNX_EGL_HIDDEN void qnx_fscreen_set_background_context(struct st_context *st,
                                                       struct util_queue_monitoring *queue_info);
QNX_EGL_HIDDEN struct pipe_resource *qnx_create_linear_color(struct pipe_screen *pscreen,
                                                             unsigned width,
                                                             unsigned height,
                                                             enum pipe_format fmt);
QNX_EGL_HIDDEN void qnx_init_default_visual(struct st_visual *v);
QNX_EGL_HIDDEN void qnx_init_visual_for_config(struct st_visual *v, int has_ds);
QNX_EGL_HIDDEN void *qnx_swap_updater_main(void *arg);
QNX_EGL_HIDDEN void qnx_swap_updater_stop(struct qnx_egl_surface *surf);
QNX_EGL_HIDDEN void qnx_swap_updater_start(struct qnx_egl_surface *surf);
QNX_EGL_HIDDEN void qnx_finish_cur_glthread(void);

#ifdef __QNXNTO__
static inline int
qnx_parse_cpu_env(const char *name, int default_cpu)
{
   const char *env = getenv(name);
   char *end = NULL;
   long v;

   if (!env || !*env)
      return default_cpu;
   errno = 0;
   v = strtol(env, &end, 0);
   if (errno != 0 || end == env || *end != '\0')
      return default_cpu;
   if (v < 0 || v > 3)
      return -1;
   return (int)v;
}
#endif

#endif /* QNX_EGL_INTERNAL_H */
