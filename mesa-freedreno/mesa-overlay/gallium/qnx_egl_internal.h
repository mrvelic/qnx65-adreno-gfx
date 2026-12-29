/* Shared declarations for the QNX EGL 1.4 / GLESv2 shim.
 *
 * qnx_egl.c holds the EGL core (display lifecycle, 27-entry EGLConfig matrix,
 * eglChooseConfig filtering/sorting, API-binding state and shared globals);
 * qnx_egl_screen.c holds QNX Screen dlopen/retry/introspection and buffer
 * import helpers; qnx_egl_surface.c holds window/pbuffer/pixmap surface
 * lifecycle and eglCopyBuffers/eglSurfaceAttrib; qnx_egl_swap.c holds the
 * async fence-then-post swap machinery; qnx_egl_context.c holds context /
 * current-state / ProcAddress / OES GL wrappers; qnx_egl_image.c holds
 * EGL_KHR_image / EGL_KHR_image_pixmap; qnx_egl_sync.c holds
 * EGL_KHR_fence_sync.
 *
 * Host-test seam (-DQFD_HOST_TEST):
 *   Compiling {qnx_egl.c, qnx_egl_screen.c, qnx_egl_image.c, qnx_egl_sync.c,
 *   qnx_egl_context.c, qnx_egl_stub.c} with -DQFD_HOST_TEST replaces Mesa/DRM
 *   internal headers with the minimal ABI stubs defined below. A host test
 *   harness (e.g. test_egl_host.c) must provide mock definitions for:
 *     - Mesa frontend/state-tracker symbols:
 *         glsl_type_singleton_init_or_ref, glsl_type_singleton_decref,
 *         fd_screen_create, st_screen_destroy, st_api_create_context,
 *         st_destroy_context, st_api_make_current, st_context_flush,
 *         _mesa_glthread_init, _mesa_glthread_finish,
 *         _mesa_glapi_get_context, _mesa_glapi_set_context,
 *         _mesa_glapi_set_dispatch, _mesa_glapi_get_proc_address
 *     - QNX DRM/GSL winsys symbols:
 *         fd_bo_handle, fd_bo_del, qnx_bo_from_external,
 *         qnx_device_send_swap_buffer_msg
 *     - Optional Screen mock injection:
 *         Populate g_default_dpy.screen function pointers (get_buffer_iv,
 *         get_buffer_pv, get_buffer_llv, get_pixmap_pv, get_pixmap_iv,
 *         ref_pixmap, unref_pixmap, get_window_iv, set_window_iv,
 *         get_window_pv, post_window) with owns_lib = 0 (and lib = (void *)1
 *         or get_buffer_iv != NULL); qnx_load_screen_fns() returns 0 without
 *         calling dlopen() and qnx_egl_Terminate() skips dlclose().
 */
#ifndef QNX_EGL_INTERNAL_H
#define QNX_EGL_INTERNAL_H

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __QNXNTO__
#include <sys/mman.h>
#include <sys/neutrino.h>
#endif

#ifndef EGL_EGLEXT_PROTOTYPES
#define EGL_EGLEXT_PROTOTYPES 1
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>

#ifndef QFD_HOST_TEST

#include "drm-uapi/drm_fourcc.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "frontend/api.h"
#include "frontend/winsys_handle.h"
#include "mesa_interface.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "util/format/u_format.h"
#include "compiler/glsl_types.h"
#include "glapi/glapi/glapi.h"
#include "main/glthread.h"
#include "state_tracker/st_context.h"
#include "freedreno_screen.h"

#else /* QFD_HOST_TEST */

/* Minimal Gallium / Mesa / Freedreno stubs for standalone host unit tests. */
#ifndef GL_RGB
#define GL_RGB  0x1907
#endif
#ifndef GL_RGBA
#define GL_RGBA 0x1908
#endif

#ifndef OS_TIMEOUT_INFINITE
#define OS_TIMEOUT_INFINITE 0xffffffffffffffffull
#endif

#ifndef __DRI_YUV_COLOR_SPACE_ITU_REC601
#define __DRI_YUV_COLOR_SPACE_ITU_REC601 0x327F
#endif
#ifndef __DRI_YUV_NARROW_RANGE
#define __DRI_YUV_NARROW_RANGE 0x3283
#endif

#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif

#ifndef WINSYS_HANDLE_TYPE_KMS
#define WINSYS_HANDLE_TYPE_KMS 3u
#endif

enum pipe_format {
   PIPE_FORMAT_NONE = 0,
   PIPE_FORMAT_B8G8R8A8_UNORM,
   PIPE_FORMAT_B8G8R8X8_UNORM,
   PIPE_FORMAT_B5G6R5_UNORM,
   PIPE_FORMAT_B5G5R5A1_UNORM,
   PIPE_FORMAT_B5G5R5X1_UNORM,
   PIPE_FORMAT_R8_UNORM,
   PIPE_FORMAT_R8G8_UNORM,
   PIPE_FORMAT_NV12,
   PIPE_FORMAT_Z24_UNORM_S8_UINT,
   PIPE_FORMAT_Z16_UNORM,
};

enum pipe_texture_target {
   PIPE_TEXTURE_2D = 2,
};

#define PIPE_USAGE_DEFAULT 0u
#define PIPE_BIND_DEPTH_STENCIL (1u << 0)
#define PIPE_BIND_RENDER_TARGET (1u << 1)
#define PIPE_BIND_SAMPLER_VIEW  (1u << 3)
#define PIPE_BIND_LINEAR        (1u << 21)
#define PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE (1u << 1)
#define PIPE_MAP_READ           (1u << 0)
#define PIPE_MASK_RGBA          0xfu
#define PIPE_TEX_FILTER_NEAREST 0u

enum st_attachment_type {
   ST_ATTACHMENT_FRONT_LEFT = 0,
   ST_ATTACHMENT_BACK_LEFT = 1,
   ST_ATTACHMENT_FRONT_RIGHT = 2,
   ST_ATTACHMENT_BACK_RIGHT = 3,
   ST_ATTACHMENT_DEPTH_STENCIL = 4,
   ST_ATTACHMENT_ACCUM = 5,
   ST_ATTACHMENT_COUNT = 6,
   ST_ATTACHMENT_INVALID = -1
};

#define ST_ATTACHMENT_BACK_LEFT_MASK     (1u << ST_ATTACHMENT_BACK_LEFT)
#define ST_ATTACHMENT_DEPTH_STENCIL_MASK (1u << ST_ATTACHMENT_DEPTH_STENCIL)

#define ST_FLUSH_FRONT        (1u << 0)
#define ST_FLUSH_END_OF_FRAME (1u << 1)
#define ST_FLUSH_WAIT         (1u << 2)

#define ST_INVALIDATE_FB_STATE (1u << 4)
#define ST_CONTEXT_FLAG_NO_ERROR (1u << 2)

enum st_context_error {
   ST_CONTEXT_SUCCESS = 0,
   ST_CONTEXT_ERROR_NO_MEMORY,
   ST_CONTEXT_ERROR_BAD_VERSION,
};

enum st_manager_param {
   ST_MANAGER_BROKEN_INVALIDATE = 0,
};

typedef int gl_api;
#define API_OPENGLES2 2

struct fd_device;
struct fd_bo;
struct st_context;
struct pipe_fence_handle;
struct util_queue_monitoring;

struct winsys_handle {
   unsigned type;
   unsigned handle;
   unsigned stride;
   unsigned offset;
   enum pipe_format format;
   uint64_t modifier;
};

struct pipe_caps {
   bool map_unsynchronized_thread_safe;
   bool allow_mapped_buffers_during_execution;
};

struct pipe_resource {
   int refcnt;
   enum pipe_texture_target target;
   enum pipe_format format;
   unsigned width0;
   unsigned height0;
   unsigned depth0;
   unsigned array_size;
   unsigned nr_samples;
   unsigned nr_storage_samples;
   unsigned usage;
   unsigned bind;
   struct pipe_screen *screen;
   struct pipe_resource *next;
};

struct pipe_box {
   int x, y, z, width, height, depth;
};

struct pipe_blit_info {
   struct {
      struct pipe_resource *resource;
      enum pipe_format format;
      struct pipe_box box;
   } dst, src;
   unsigned mask;
   unsigned filter;
};

struct pipe_transfer {
   unsigned stride;
};

struct pipe_context {
   struct pipe_screen *screen;
   void (*flush_resource)(struct pipe_context *ctx, struct pipe_resource *rsc);
   void (*invalidate_resource)(struct pipe_context *ctx, struct pipe_resource *rsc);
   void (*blit)(struct pipe_context *ctx, const struct pipe_blit_info *info);
};

struct pipe_screen {
   struct pipe_caps caps;
   void (*destroy)(struct pipe_screen *screen);
   struct pipe_resource *(*resource_create)(struct pipe_screen *screen,
                                            const struct pipe_resource *tmpl);
   struct pipe_resource *(*resource_from_handle)(struct pipe_screen *screen,
                                                 const struct pipe_resource *tmpl,
                                                 struct winsys_handle *handle,
                                                 unsigned usage);
   void (*resource_destroy)(struct pipe_screen *screen,
                            struct pipe_resource *rsc);
   void (*fence_reference)(struct pipe_screen *screen,
                           struct pipe_fence_handle **ptr,
                           struct pipe_fence_handle *fence);
   bool (*fence_finish)(struct pipe_screen *screen,
                        struct pipe_context *ctx,
                        struct pipe_fence_handle *fence,
                        uint64_t timeout);
};

struct fd_screen {
   struct pipe_screen base;
   struct fd_device *dev;
};

static inline struct fd_screen *
fd_screen(struct pipe_screen *pscreen)
{
   return (struct fd_screen *)pscreen;
}

struct st_visual {
   unsigned buffer_mask;
   enum pipe_format color_format;
   enum pipe_format depth_stencil_format;
   enum pipe_format accum_format;
   unsigned samples;
};

struct st_egl_image {
   struct pipe_resource *texture;
   enum pipe_format format;
   unsigned level;
   unsigned layer;
   unsigned internalformat;
   unsigned yuv_color_space;
   unsigned yuv_range;
   bool imported_dmabuf;
};

struct pipe_frontend_screen {
   struct pipe_screen *screen;
   bool (*get_egl_image)(struct pipe_frontend_screen *fscreen,
                         void *egl_image,
                         struct st_egl_image *out);
   bool (*validate_egl_image)(struct pipe_frontend_screen *fscreen,
                              void *egl_image);
   int (*get_param)(struct pipe_frontend_screen *fscreen,
                    enum st_manager_param param);
   void (*set_background_context)(struct st_context *st,
                                  struct util_queue_monitoring *queue_info);
   void *st_screen;
};

struct pipe_frontend_drawable {
   int32_t stamp;
   uint32_t ID;
   struct pipe_frontend_screen *fscreen;
   const struct st_visual *visual;
   bool (*flush_front)(struct st_context *st,
                       struct pipe_frontend_drawable *drawable,
                       enum st_attachment_type statt);
   bool (*validate)(struct st_context *st,
                    struct pipe_frontend_drawable *drawable,
                    const enum st_attachment_type *statts,
                    unsigned count,
                    struct pipe_resource **out,
                    struct pipe_resource **resolve);
   bool (*flush_swapbuffers)(struct st_context *st,
                             struct pipe_frontend_drawable *drawable);
};

struct gl_context {
   struct pipe_screen *screen;
   struct {
      int enabled;
   } GLThread;
};

struct st_context {
   struct gl_context *ctx;
   struct pipe_screen *screen;
   struct pipe_context *pipe;
};

struct st_config_options {
   bool allow_glsl_relaxed_es;
};

struct st_context_attribs {
   gl_api profile;
   int major;
   int minor;
   unsigned flags;
   unsigned context_flags;
   struct st_visual visual;
   struct st_config_options options;
};

static inline void
pipe_resource_reference(struct pipe_resource **dst, struct pipe_resource *src)
{
   struct pipe_resource *old_dst = *dst;
   if (old_dst == src)
      return;
   if (src)
      __atomic_add_fetch(&src->refcnt, 1, __ATOMIC_RELAXED);
   if (old_dst && __atomic_sub_fetch(&old_dst->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
      struct pipe_resource *cur = old_dst;
      while (cur) {
         struct pipe_resource *next = cur->next;
         if (cur->screen && cur->screen->resource_destroy)
            cur->screen->resource_destroy(cur->screen, cur);
         if (!next || __atomic_sub_fetch(&next->refcnt, 1, __ATOMIC_ACQ_REL) != 0)
            break;
         cur = next;
      }
   }
   *dst = src;
}

static inline bool
util_format_has_alpha(enum pipe_format fmt)
{
   return fmt == PIPE_FORMAT_B8G8R8A8_UNORM ||
          fmt == PIPE_FORMAT_B5G5R5A1_UNORM;
}

static inline unsigned
util_format_get_blocksize(enum pipe_format fmt)
{
   switch (fmt) {
   case PIPE_FORMAT_B5G6R5_UNORM:
   case PIPE_FORMAT_B5G5R5A1_UNORM:
   case PIPE_FORMAT_B5G5R5X1_UNORM:
   case PIPE_FORMAT_Z16_UNORM:
   case PIPE_FORMAT_R8G8_UNORM:
      return 2u;
   case PIPE_FORMAT_R8_UNORM:
      return 1u;
   default:
      return 4u;
   }
}

static inline int32_t
p_atomic_inc_return(int32_t *v)
{
   return __atomic_add_fetch(v, 1, __ATOMIC_SEQ_CST);
}

#define p_atomic_inc(v) ((void)p_atomic_inc_return(v))

extern void glsl_type_singleton_init_or_ref(void);
extern void glsl_type_singleton_decref(void);
extern struct pipe_screen *fd_screen_create(int fd, const void *ro,
                                            const void *config);
extern void st_screen_destroy(struct pipe_frontend_screen *fscreen);
extern struct st_context *st_api_create_context(struct pipe_frontend_screen *fscreen,
                                                const struct st_context_attribs *attribs,
                                                enum st_context_error *error,
                                                struct st_context *shared_ctx);
extern void st_destroy_context(struct st_context *st);
extern bool st_api_make_current(struct st_context *st,
                                struct pipe_frontend_drawable *stdrawi,
                                struct pipe_frontend_drawable *streadi);
extern void st_context_flush(struct st_context *st, unsigned flags,
                             struct pipe_fence_handle **fence,
                             void (*before_flush_cb)(void *), void *args);
extern void _mesa_glthread_init(struct gl_context *ctx);
extern void _mesa_glthread_finish(struct gl_context *ctx);
extern void *_mesa_glapi_get_context(void);
extern void _mesa_glapi_set_context(void *ptr);
extern void _mesa_glapi_set_dispatch(void *ptr);
extern void *_mesa_glapi_get_proc_address(const char *name);
extern uint32_t fd_bo_handle(struct fd_bo *bo);
extern void fd_bo_del(struct fd_bo *bo);
extern void util_format_translate(enum pipe_format dst_format, void *dst,
                                  unsigned dst_stride, unsigned dst_x,
                                  unsigned dst_y, enum pipe_format src_format,
                                  const void *src, unsigned src_stride,
                                  unsigned src_x, unsigned src_y,
                                  unsigned width, unsigned height);
extern void *pipe_texture_map(struct pipe_context *pipe,
                              struct pipe_resource *resource,
                              unsigned level, unsigned layer, unsigned access,
                              unsigned x, unsigned y, unsigned w, unsigned h,
                              struct pipe_transfer **transfer);
extern void pipe_texture_unmap(struct pipe_context *pipe,
                               struct pipe_transfer *transfer);
extern void st_api_destroy_drawable(struct pipe_frontend_drawable *drawable);
extern void st_context_invalidate_state(struct st_context *st, unsigned flags);

#endif /* QFD_HOST_TEST */

#define QNX_EGL_EXPORT __attribute__((visibility("default")))
#define QNX_EGL_HIDDEN __attribute__((visibility("hidden")))

#define QNX_EGL_MAX_BUFFERS 3
/* Screen writes RENDER_BUFFER_COUNT pointers; size scratch arrays generously
 * so a window with more buffers can never overflow the stack. */
#define QNX_EGL_SCRATCH_BUFFERS 8
#define QNX_SWAP_Q_SIZE 4

/* Verified QNX 6.5 Screen property and format constants */
enum {
   QNX_SCREEN_PROPERTY_BUFFER_SIZE = 0x05,
   QNX_SCREEN_PROPERTY_FORMAT = 0x0e,
   QNX_SCREEN_PROPERTY_FRONT_BUFFER = 0x0f,
   QNX_SCREEN_PROPERTY_PLANAR_OFFSETS = 0x21,
   QNX_SCREEN_PROPERTY_POINTER = 0x22,
   QNX_SCREEN_PROPERTY_RENDER_BUFFERS = 0x25,
   QNX_SCREEN_PROPERTY_SIZE = 0x28,
   QNX_SCREEN_PROPERTY_STRIDE = 0x2c,
   QNX_SCREEN_PROPERTY_SWAP_INTERVAL = 0x2d,
   QNX_SCREEN_PROPERTY_USAGE = 0x30,
   QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT = 0x35,
   QNX_SCREEN_PROPERTY_PHYSICAL_ADDRESS = 0x37,
   QNX_SCREEN_FORMAT_RGBA5551 = 4,
   QNX_SCREEN_FORMAT_RGBX5551 = 5,
   QNX_SCREEN_FORMAT_RGB565 = 6,
   QNX_SCREEN_FORMAT_RGB888 = 7,
   QNX_SCREEN_FORMAT_RGBA8888 = 8,
   QNX_SCREEN_FORMAT_RGBX8888 = 9,
   QNX_SCREEN_FORMAT_NV12 = 12,
   QNX_SCREEN_POST_DIRECT = 0,
   QNX_SCREEN_POST_DEFER = 4,
   QNX_SCREEN_POST_FLUSH = 8,
   QNX_GSL_SMMU_FLAGS_SCREEN = 0x1600
};

typedef void *qnx_screen_window_t;
typedef void *qnx_screen_buffer_t;
typedef void *qnx_screen_pixmap_t;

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
   int owns_lib;
   qnx_screen_get_window_iv_fn get_window_iv;
   qnx_screen_set_window_iv_fn set_window_iv;
   qnx_screen_get_window_pv_fn get_window_pv;
   qnx_screen_get_buffer_iv_fn get_buffer_iv;
   qnx_screen_get_buffer_pv_fn get_buffer_pv;
   qnx_screen_get_buffer_llv_fn get_buffer_llv;
   qnx_screen_post_window_fn post_window;
   int (*ref_pixmap)(void *pix);
   int (*unref_pixmap)(void *pix);
   int (*get_pixmap_pv)(void *pix, int pname, void **param);
   int (*get_pixmap_iv)(void *pix, int pname, int *param);
};

struct qnx_screen_buf_info {
   int dims[2];            /* width, height */
   int screen_format;      /* QNX_SCREEN_FORMAT_* */
   int stride;             /* plane 0 row stride in bytes */
   int usage;              /* QNX_SCREEN_PROPERTY_USAGE (0x30) */
   int size;               /* computed mapped buffer size in bytes */
   int planar_offsets[3];  /* byte offsets for multi-planar (NV12) */
   void *vaddr;            /* QNX_SCREEN_PROPERTY_POINTER */
   uint32_t paddr_lo;      /* low 32 bits of QNX_SCREEN_PROPERTY_PHYSICAL_ADDRESS */
};

struct qnx_egl_config {
   EGLint config_id;
   EGLint red_size, green_size, blue_size, alpha_size, buffer_size;
   EGLint depth_size, stencil_size;
   EGLint samples, sample_buffers;
   EGLint surface_type;
   EGLint renderable_type;
   EGLint native_visual_id;
   enum pipe_format color_format;
   enum pipe_format depth_format;
};

struct qnx_egl_display {
   struct pipe_frontend_screen fscreen;
   struct qnx_screen_fns screen;
   int initialized;
   int init_count;
   EGLNativeDisplayType native_display;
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
   bool is_pixmap;
   void *native_pixmap;
   EGLint config_id;
   EGLint swap_behavior;
   unsigned samples;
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
   struct pipe_resource *msaa_color_rsc;
   /* Async fence-then-post swap updater thread. */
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
   unsigned swap_count;
   int resize_needed;
};

struct qnx_egl_context {
   struct qnx_egl_display *dpy;
   struct st_context *st;
   const struct qnx_egl_config *config;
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
QNX_EGL_EXPORT EGLSurface qnx_egl_CreatePixmapSurface(EGLDisplay dpy_in, EGLConfig config, EGLNativePixmapType pixmap, const EGLint *attrib_list);
QNX_EGL_EXPORT EGLBoolean qnx_egl_DestroySurface(EGLDisplay dpy_in, EGLSurface surface);
QNX_EGL_EXPORT EGLBoolean qnx_egl_QuerySurface(EGLDisplay dpy_in, EGLSurface surface, EGLint attribute, EGLint *value);
QNX_EGL_EXPORT EGLBoolean qnx_egl_SurfaceAttrib(EGLDisplay dpy_in, EGLSurface surface, EGLint attribute, EGLint value);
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
QNX_EGL_EXPORT EGLBoolean qnx_egl_CopyBuffers(EGLDisplay dpy_in, EGLSurface surface, EGLNativePixmapType target);
QNX_EGL_EXPORT EGLBoolean qnx_egl_WaitClient(void);
QNX_EGL_EXPORT EGLBoolean qnx_egl_WaitGL(void);
QNX_EGL_EXPORT EGLBoolean qnx_egl_WaitNative(EGLint engine);
QNX_EGL_EXPORT EGLBoolean qnx_egl_ReleaseThread(void);
QNX_EGL_EXPORT __eglMustCastToProperFunctionPointerType qnx_egl_GetProcAddress(const char *procname);
QNX_EGL_EXPORT EGLImageKHR qnx_egl_CreateImageKHR(EGLDisplay dpy_in, EGLContext ctx_in, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list);
QNX_EGL_EXPORT EGLBoolean qnx_egl_DestroyImageKHR(EGLDisplay dpy_in, EGLImageKHR image);
QNX_EGL_EXPORT EGLSyncKHR qnx_egl_CreateSyncKHR(EGLDisplay dpy_in, EGLenum type, const EGLint *attrib_list);
QNX_EGL_EXPORT EGLBoolean qnx_egl_DestroySyncKHR(EGLDisplay dpy_in, EGLSyncKHR sync);
QNX_EGL_EXPORT EGLint qnx_egl_ClientWaitSyncKHR(EGLDisplay dpy_in, EGLSyncKHR sync, EGLint flags, EGLTimeKHR timeout);
QNX_EGL_EXPORT EGLBoolean qnx_egl_GetSyncAttribKHR(EGLDisplay dpy_in, EGLSyncKHR sync, EGLint attribute, EGLint *value);

/* Shared EGL state; defined in qnx_egl.c. */
extern QNX_EGL_HIDDEN struct qnx_egl_display g_default_dpy;
extern QNX_EGL_HIDDEN __thread EGLint g_last_error;
extern QNX_EGL_HIDDEN __thread struct qnx_egl_context *g_cur_ctx;
extern QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_draw;
extern QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_read;

/* Shared internal helpers; hidden visibility keeps them out of the
 * dynamic symbol table next to the qnx_egl_* exports. */
QNX_EGL_HIDDEN void set_error(EGLint err);
QNX_EGL_HIDDEN int qnx_msaa_enabled(void);
QNX_EGL_HIDDEN int qnx_egl_trace_enabled(void);
QNX_EGL_HIDDEN const struct qnx_egl_config *qnx_lookup_config(EGLConfig cfg);
static inline int
qnx_async_pipeline_enabled(void)
{
   const char *env = getenv("QFD_ASYNC_PIPELINE");
   return (!env || strcmp(env, "0") != 0) ? 1 : 0;
}

static inline int
qnx_is_valid_config(EGLConfig cfg)
{
   return qnx_lookup_config(cfg) != NULL;
}

QNX_EGL_HIDDEN int qnx_load_screen_fns(struct qnx_screen_fns *fns);
QNX_EGL_HIDDEN int qnx_screen_init(struct qnx_screen_fns *fns);
QNX_EGL_HIDDEN int qnx_screen_retry_get_window_iv(const struct qnx_screen_fns *fns,
                                                  qnx_screen_window_t win,
                                                  int pname, int *param);
QNX_EGL_HIDDEN int qnx_screen_retry_get_window_pv(const struct qnx_screen_fns *fns,
                                                  qnx_screen_window_t win,
                                                  int pname, void **param);
QNX_EGL_HIDDEN int qnx_screen_retry_get_pixmap_pv(const struct qnx_screen_fns *fns,
                                                  void *pix, int pname,
                                                  void **param);
QNX_EGL_HIDDEN int qnx_screen_retry_get_pixmap_iv(const struct qnx_screen_fns *fns,
                                                  void *pix, int pname,
                                                  int *param);
QNX_EGL_HIDDEN int qnx_screen_retry_ref_pixmap(const struct qnx_screen_fns *fns,
                                               void *pix);
QNX_EGL_HIDDEN enum pipe_format qnx_screen_format_to_pipe(int screen_fmt);
QNX_EGL_HIDDEN int qnx_query_screen_buffer(const struct qnx_screen_fns *fns,
                                           void *screen_buf,
                                           struct qnx_screen_buf_info *out);
QNX_EGL_HIDDEN struct pipe_resource *qnx_import_screen_buf(
   struct pipe_screen *pscreen, const struct qnx_screen_buf_info *info,
   enum pipe_format fmt, unsigned bind, uint32_t smmu_flags);
QNX_EGL_HIDDEN struct pipe_resource *qnx_import_screen_buf_plane(
   struct pipe_screen *pscreen, struct fd_bo **shared_bo,
   const struct qnx_screen_buf_info *info, enum pipe_format fmt,
   unsigned width, unsigned height, unsigned stride, unsigned offset,
   unsigned bind, uint32_t smmu_flags);

QNX_EGL_HIDDEN int qnx_fscreen_get_param(struct pipe_frontend_screen *fscreen,
                                         enum st_manager_param param);
QNX_EGL_HIDDEN void qnx_fscreen_set_background_context(struct st_context *st,
                                                       struct util_queue_monitoring *queue_info);
QNX_EGL_HIDDEN bool qnx_fscreen_validate_egl_image(struct pipe_frontend_screen *fscreen,
                                                   void *egl_image);
QNX_EGL_HIDDEN bool qnx_fscreen_get_egl_image(struct pipe_frontend_screen *fscreen,
                                              void *egl_image,
                                              struct st_egl_image *out);
QNX_EGL_HIDDEN void qnx_egl_images_cleanup(struct qnx_egl_display *dpy);
QNX_EGL_HIDDEN void qnx_egl_syncs_cleanup(struct qnx_egl_display *dpy);
QNX_EGL_HIDDEN struct pipe_resource *qnx_create_linear_color(struct pipe_screen *pscreen,
                                                             unsigned width,
                                                             unsigned height,
                                                             enum pipe_format fmt);
QNX_EGL_HIDDEN void qnx_init_default_visual(struct st_visual *v);
QNX_EGL_HIDDEN void qnx_init_visual_for_config(struct st_visual *v,
                                               const struct qnx_egl_config *cfg);
QNX_EGL_HIDDEN bool qnx_surface_flush_front(struct st_context *st,
                                            struct pipe_frontend_drawable *drawable,
                                            enum st_attachment_type statt);
QNX_EGL_HIDDEN void qnx_surface_check_resize(struct qnx_egl_surface *surf);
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
