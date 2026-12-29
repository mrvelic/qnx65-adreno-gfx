/*
 * test_egl_host.c — Standalone host unit test suite for Phase A QNX EGL shim.
 *
 * Compiles with -DQFD_HOST_TEST against the Phase A + surface units:
 *   qnx_egl.c, qnx_egl_screen.c, qnx_egl_surface.c, qnx_egl_image.c,
 *   qnx_egl_sync.c, qnx_egl_context.c, qnx_egl_stub.c
 *
 * Exercises display refcounting & concurrency, 27-entry EGLConfig matrix &
 * EGL 1.4 Table 3.4 sorting, QFD_MSAA=0/1 gating, QNX Screen buffer/pixmap
 * introspection + 1x retry + NV12 2-plane shared fd_bo refcounting,
 * scaled-window resize churn prevention & fallback, EGL_KHR_image_pixmap,
 * EGL_KHR_fence_sync, share_context + QFD_GLTHREAD, TLS context/error
 * isolation, and eglGetProcAddress.
 */
#include "qnx_egl_internal.h"

#include <assert.h>
#include <stdarg.h>
#include <sys/mman.h>

/* -------------------------------------------------------------------------- */
/* Test assertion helpers                                                     */
/* -------------------------------------------------------------------------- */

static int g_failures = 0;

static void
fail_msg(const char *file, int line, const char *fmt, ...)
{
   va_list ap;
   fprintf(stderr, "FAIL %s:%d: ", file, line);
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
   fprintf(stderr, "\n");
   g_failures++;
   exit(1);
}

#define CHECK(cond)                                                          \
   do {                                                                      \
      if (!(cond))                                                           \
         fail_msg(__FILE__, __LINE__, "assertion failed: %s", #cond);        \
   } while (0)

#define CHECK_EQ_INT(a, b)                                                   \
   do {                                                                      \
      long long _va = (long long)(a);                                        \
      long long _vb = (long long)(b);                                        \
      if (_va != _vb)                                                        \
         fail_msg(__FILE__, __LINE__, "%s (%lld) != %s (%lld)",              \
                  #a, _va, #b, _vb);                                         \
   } while (0)

#define CHECK_EQ_PTR(a, b)                                                   \
   do {                                                                      \
      const void *_pa = (const void *)(a);                                   \
      const void *_pb = (const void *)(b);                                   \
      if (_pa != _pb)                                                        \
         fail_msg(__FILE__, __LINE__, "%s (%p) != %s (%p)",                  \
                  #a, _pa, #b, _pb);                                         \
   } while (0)

#define CHECK_STREQ(a, b)                                                    \
   do {                                                                      \
      const char *_sa = (a);                                                 \
      const char *_sb = (b);                                                 \
      if (!_sa || !_sb || strcmp(_sa, _sb) != 0)                             \
         fail_msg(__FILE__, __LINE__, "%s (\"%s\") != %s (\"%s\")",          \
                  #a, _sa ? _sa : "(null)", #b, _sb ? _sb : "(null)");       \
   } while (0)

/* -------------------------------------------------------------------------- */
/* Mock Mesa / Freedreno / QNX DRM / Screen state                             */
/* -------------------------------------------------------------------------- */

struct fd_device {
   int id;
};

struct fd_bo {
   uint32_t handle;
   int refcnt;
   void *vaddr;
   uint32_t paddr_lo;
   uint32_t size;
   uint32_t smmu_flags;
};

struct pipe_fence_handle {
   int refcnt;
   bool signaled;
   int finish_calls;
};

struct mock_pipe_resource {
   struct pipe_resource base;
   struct fd_bo *bo;
   struct winsys_handle whandle;
};

struct mock_screen_buf {
   uint32_t magic;
   int dims[2];
   int format;
   int stride;
   int usage;
   int planar_offsets[3];
   void *vaddr;
   long long paddr_ll;
   int fail_once_iv;
   int fail_once_pv;
   int fail_once_llv;
   int fail_always_iv;
   int queried_0x28;
   int queried_usage;
};

struct mock_screen_pixmap {
   uint32_t magic;
   struct mock_screen_buf *buf;
   int format;
   int refcnt;
   int fail_once_pv;
   int fail_once_iv;
   int fail_once_ref;
   int fail_format_iv;
   int use_front_buffer_only;
};

struct mock_screen_window {
   uint32_t magic;
   int buffer_size[2];
   int window_size[2];
   int buf_count;
   qnx_screen_buffer_t bufs[QNX_EGL_MAX_BUFFERS];
   int swap_interval;
   int fail_buffer_size;
   int fail_window_size;
   int queried_buffer_size;
   int queried_window_size;
   int queried_render_buffers;
   int queried_render_buffer_count;
};

#define MOCK_BUF_MAGIC 0x4D425546u
#define MOCK_PIX_MAGIC 0x4D504958u
#define MOCK_WIN_MAGIC 0x4D57494Eu
#define MAX_MOCK_BOS   64

static struct fd_device g_mock_dev = { .id = 42 };
static struct fd_bo *g_bo_table[MAX_MOCK_BOS];
static uint32_t g_next_bo_handle = 100;
static int g_bo_allocs = 0;
static int g_bo_dels = 0;
static int g_bo_live = 0;
static bool g_fail_next_bo_import = false;

static int g_glsl_refcnt = 0;
static int g_screen_create_calls = 0;
static int g_screen_destroy_calls = 0;
static int g_st_screen_destroy_calls = 0;
static bool g_fail_fd_screen_create = false;

static int g_glthread_init_calls = 0;
static int g_glthread_finish_calls = 0;
static struct st_context *g_last_shared_st = NULL;
static struct st_visual g_last_create_visual;
static int g_st_create_calls = 0;
static int g_st_destroy_calls = 0;

static unsigned g_last_flush_flags = 0xdeadbeefu;
static int g_flush_calls = 0;
static bool g_next_flush_creates_fence = false;
static bool g_next_fence_signaled = true;
static struct pipe_fence_handle *g_last_created_fence = NULL;

static int g_swap_updater_start_calls = 0;
static int g_swap_updater_stop_calls = 0;
static int g_invalidate_state_calls = 0;

static void *g_glapi_ctx = NULL;
static void *g_glapi_dispatch = NULL;
static pthread_mutex_t g_mock_mtx = PTHREAD_MUTEX_INITIALIZER;

static struct fd_bo *
find_bo_by_handle(uint32_t handle)
{
   for (unsigned i = 0; i < MAX_MOCK_BOS; i++) {
      if (g_bo_table[i] && g_bo_table[i]->handle == handle)
         return g_bo_table[i];
   }
   return NULL;
}

static void
reset_mock_counters(void)
{
   memset(g_bo_table, 0, sizeof(g_bo_table));
   g_next_bo_handle = 100;
   g_bo_allocs = 0;
   g_bo_dels = 0;
   g_bo_live = 0;
   g_fail_next_bo_import = false;
   g_glsl_refcnt = 0;
   g_screen_create_calls = 0;
   g_screen_destroy_calls = 0;
   g_st_screen_destroy_calls = 0;
   g_fail_fd_screen_create = false;
   g_glthread_init_calls = 0;
   g_glthread_finish_calls = 0;
   g_last_shared_st = NULL;
   memset(&g_last_create_visual, 0, sizeof(g_last_create_visual));
   g_st_create_calls = 0;
   g_st_destroy_calls = 0;
   g_last_flush_flags = 0xdeadbeefu;
   g_flush_calls = 0;
   g_next_flush_creates_fence = false;
   g_next_fence_signaled = true;
   g_last_created_fence = NULL;
   g_swap_updater_start_calls = 0;
   g_swap_updater_stop_calls = 0;
   g_invalidate_state_calls = 0;
   g_glapi_ctx = NULL;
   g_glapi_dispatch = NULL;
}

/* --- Mock QNX DRM / GSL winsys symbols --- */

struct fd_bo *
qnx_bo_from_external(struct fd_device *dev, void *vaddr, uint32_t paddr_lo,
                     uint32_t size, uint32_t smmu_flags)
{
   CHECK_EQ_PTR(dev, &g_mock_dev);
   if (g_fail_next_bo_import) {
      g_fail_next_bo_import = false;
      return NULL;
   }
   struct fd_bo *bo = (struct fd_bo *)calloc(1, sizeof(*bo));
   CHECK(bo != NULL);
   bo->handle = g_next_bo_handle++;
   bo->refcnt = 1;
   bo->vaddr = vaddr;
   bo->paddr_lo = paddr_lo;
   bo->size = size;
   bo->smmu_flags = smmu_flags;
   bool stored = false;
   for (unsigned i = 0; i < MAX_MOCK_BOS; i++) {
      if (!g_bo_table[i]) {
         g_bo_table[i] = bo;
         stored = true;
         break;
      }
   }
   CHECK(stored);
   g_bo_allocs++;
   g_bo_live++;
   return bo;
}

uint32_t
fd_bo_handle(struct fd_bo *bo)
{
   return bo ? bo->handle : 0u;
}

void
fd_bo_del(struct fd_bo *bo)
{
   if (!bo)
      return;
   if (--bo->refcnt == 0) {
      for (unsigned i = 0; i < MAX_MOCK_BOS; i++) {
         if (g_bo_table[i] == bo) {
            g_bo_table[i] = NULL;
            break;
         }
      }
      g_bo_dels++;
      g_bo_live--;
      free(bo);
   }
}

int
qnx_device_send_swap_buffer_msg(struct fd_device *dev, int swap_interval)
{
   (void)dev;
   (void)swap_interval;
   return 0;
}

/* --- Mock Gallium pipe_screen callbacks --- */

static void
mock_screen_destroy(struct pipe_screen *pscreen)
{
   pthread_mutex_lock(&g_mock_mtx);
   g_screen_destroy_calls++;
   pthread_mutex_unlock(&g_mock_mtx);
   free(pscreen);
}

static struct pipe_resource *
mock_resource_create(struct pipe_screen *pscreen,
                     const struct pipe_resource *tmpl)
{
   struct mock_pipe_resource *mrsc =
      (struct mock_pipe_resource *)calloc(1, sizeof(*mrsc));
   CHECK(mrsc != NULL);
   mrsc->base = *tmpl;
   mrsc->base.refcnt = 1;
   mrsc->base.screen = pscreen;
   mrsc->base.next = NULL;
   return &mrsc->base;
}

static struct pipe_resource *
mock_resource_from_handle(struct pipe_screen *pscreen,
                          const struct pipe_resource *tmpl,
                          struct winsys_handle *handle, unsigned usage)
{
   (void)usage;
   struct fd_bo *bo = find_bo_by_handle(handle->handle);
   CHECK(bo != NULL);
   bo->refcnt++; /* Mirrors fd_screen_bo_from_handle() taking its own ref. */

   struct mock_pipe_resource *mrsc =
      (struct mock_pipe_resource *)calloc(1, sizeof(*mrsc));
   CHECK(mrsc != NULL);
   mrsc->base = *tmpl;
   mrsc->base.refcnt = 1;
   mrsc->base.screen = pscreen;
   mrsc->base.next = NULL;
   mrsc->bo = bo;
   mrsc->whandle = *handle;
   return &mrsc->base;
}

static void
mock_resource_destroy(struct pipe_screen *pscreen, struct pipe_resource *rsc)
{
   (void)pscreen;
   struct mock_pipe_resource *mrsc = (struct mock_pipe_resource *)rsc;
   if (mrsc->bo)
      fd_bo_del(mrsc->bo);
   free(mrsc);
}

static void
mock_fence_reference(struct pipe_screen *pscreen,
                     struct pipe_fence_handle **ptr,
                     struct pipe_fence_handle *fence)
{
   (void)pscreen;
   if (*ptr == fence)
      return;
   if (fence)
      fence->refcnt++;
   if (*ptr && --(*ptr)->refcnt == 0) {
      if (g_last_created_fence == *ptr)
         g_last_created_fence = NULL;
      free(*ptr);
   }
   *ptr = fence;
}

static bool
mock_fence_finish(struct pipe_screen *pscreen, struct pipe_context *ctx,
                  struct pipe_fence_handle *fence, uint64_t timeout)
{
   (void)pscreen;
   (void)ctx;
   (void)timeout;
   if (!fence)
      return true;
   fence->finish_calls++;
   return fence->signaled;
}

/* --- Mock Mesa frontend / state-tracker symbols --- */

void
glsl_type_singleton_init_or_ref(void)
{
   pthread_mutex_lock(&g_mock_mtx);
   g_glsl_refcnt++;
   pthread_mutex_unlock(&g_mock_mtx);
}

void
glsl_type_singleton_decref(void)
{
   pthread_mutex_lock(&g_mock_mtx);
   g_glsl_refcnt--;
   pthread_mutex_unlock(&g_mock_mtx);
}

struct pipe_screen *
fd_screen_create(int fd, const void *ro, const void *config)
{
   (void)fd;
   (void)ro;
   (void)config;
   pthread_mutex_lock(&g_mock_mtx);
   g_screen_create_calls++;
   bool fail = g_fail_fd_screen_create;
   pthread_mutex_unlock(&g_mock_mtx);
   if (fail)
      return NULL;

   struct fd_screen *fscreen =
      (struct fd_screen *)calloc(1, sizeof(*fscreen));
   CHECK(fscreen != NULL);
   fscreen->dev = &g_mock_dev;
   fscreen->base.destroy = mock_screen_destroy;
   fscreen->base.resource_create = mock_resource_create;
   fscreen->base.resource_from_handle = mock_resource_from_handle;
   fscreen->base.resource_destroy = mock_resource_destroy;
   fscreen->base.fence_reference = mock_fence_reference;
   fscreen->base.fence_finish = mock_fence_finish;
   return &fscreen->base;
}

void
st_screen_destroy(struct pipe_frontend_screen *fscreen)
{
   (void)fscreen;
   pthread_mutex_lock(&g_mock_mtx);
   g_st_screen_destroy_calls++;
   pthread_mutex_unlock(&g_mock_mtx);
}

struct st_context *
st_api_create_context(struct pipe_frontend_screen *fscreen,
                      const struct st_context_attribs *attribs,
                      enum st_context_error *error,
                      struct st_context *shared_ctx)
{
   struct st_context *st = (struct st_context *)calloc(1, sizeof(*st));
   struct gl_context *gl = (struct gl_context *)calloc(1, sizeof(*gl));
   struct pipe_context *pipe = (struct pipe_context *)calloc(1, sizeof(*pipe));
   CHECK(st && gl && pipe);
   gl->screen = fscreen ? fscreen->screen : NULL;
   pipe->screen = gl->screen;
   st->ctx = gl;
   st->screen = gl->screen;
   st->pipe = pipe;
   g_last_shared_st = shared_ctx;
   g_last_create_visual = attribs->visual;
   g_st_create_calls++;
   if (error)
      *error = ST_CONTEXT_SUCCESS;
   return st;
}

void
st_destroy_context(struct st_context *st)
{
   if (!st)
      return;
   g_st_destroy_calls++;
   free(st->pipe);
   free(st->ctx);
   free(st);
}

bool
st_api_make_current(struct st_context *st,
                    struct pipe_frontend_drawable *stdrawi,
                    struct pipe_frontend_drawable *streadi)
{
   (void)stdrawi;
   (void)streadi;
   g_glapi_ctx = st;
   return true;
}

void
st_context_flush(struct st_context *st, unsigned flags,
                 struct pipe_fence_handle **fence,
                 void (*before_flush_cb)(void *), void *args)
{
   (void)st;
   if (before_flush_cb)
      before_flush_cb(args);
   g_last_flush_flags = flags;
   g_flush_calls++;
   if (fence) {
      if (g_next_flush_creates_fence) {
         struct pipe_fence_handle *f =
            (struct pipe_fence_handle *)calloc(1, sizeof(*f));
         CHECK(f != NULL);
         f->refcnt = 1;
         f->signaled = g_next_fence_signaled;
         *fence = f;
         g_last_created_fence = f;
      } else {
         *fence = NULL;
      }
   }
}

void
_mesa_glthread_init(struct gl_context *ctx)
{
   g_glthread_init_calls++;
   if (ctx)
      ctx->GLThread.enabled = 1;
}

void
_mesa_glthread_finish(struct gl_context *ctx)
{
   (void)ctx;
   g_glthread_finish_calls++;
}

void *
_mesa_glapi_get_context(void)
{
   return g_glapi_ctx;
}

void
_mesa_glapi_set_context(void *ptr)
{
   g_glapi_ctx = ptr;
}

void
_mesa_glapi_set_dispatch(void *ptr)
{
   g_glapi_dispatch = ptr;
}

static void
mock_gl_dummy_1(void) {}
static void
mock_gl_dummy_2(void) {}

void *
_mesa_glapi_get_proc_address(const char *name)
{
   if (!name)
      return NULL;
   if (strcmp(name, "glProgramBinaryOES") == 0)
      return (void *)(uintptr_t)mock_gl_dummy_1;
   if (strcmp(name, "glEGLImageTargetTexture2DOES") == 0)
      return (void *)(uintptr_t)mock_gl_dummy_2;
   return NULL;
}

/* --- Stubs for swap/gallium helpers required by qnx_egl_surface.c --- */

QNX_EGL_HIDDEN void
qnx_swap_updater_start(struct qnx_egl_surface *surf)
{
   g_swap_updater_start_calls++;
   if (!surf || surf->swap_thread_started)
      return;
   const char *ss = getenv("QFD_SYNC_SWAP");
   int sync_only = (ss && strcmp(ss, "1") == 0);
   if (!sync_only && surf->zero_copy && surf->buf_count >= 2 &&
       surf->dpy && surf->dpy->screen.post_window && surf->native_win) {
      if (pthread_mutex_init(&surf->swap_mtx, NULL) == 0) {
         if (pthread_cond_init(&surf->swap_cond, NULL) == 0) {
            surf->swap_thread_started = 1;
         } else {
            pthread_mutex_destroy(&surf->swap_mtx);
         }
      }
   }
}

QNX_EGL_HIDDEN void
qnx_swap_updater_stop(struct qnx_egl_surface *surf)
{
   if (!surf || !surf->swap_thread_started)
      return;
   g_swap_updater_stop_calls++;
   pthread_cond_destroy(&surf->swap_cond);
   pthread_mutex_destroy(&surf->swap_mtx);
   surf->swap_thread_started = 0;
}

void
st_api_destroy_drawable(struct pipe_frontend_drawable *drawable)
{
   (void)drawable;
}

void
st_context_invalidate_state(struct st_context *st, unsigned flags)
{
   (void)st;
   (void)flags;
   g_invalidate_state_calls++;
}

void *
pipe_texture_map(struct pipe_context *pipe, struct pipe_resource *resource,
                 unsigned level, unsigned layer, unsigned access,
                 unsigned x, unsigned y, unsigned w, unsigned h,
                 struct pipe_transfer **transfer)
{
   (void)pipe; (void)resource; (void)level; (void)layer;
   (void)access; (void)x; (void)y; (void)w; (void)h;
   if (transfer)
      *transfer = NULL;
   return NULL;
}

void
pipe_texture_unmap(struct pipe_context *pipe, struct pipe_transfer *transfer)
{
   (void)pipe; (void)transfer;
}

void
util_format_translate(enum pipe_format dst_format, void *dst,
                      unsigned dst_stride, unsigned dst_x, unsigned dst_y,
                      enum pipe_format src_format, const void *src,
                      unsigned src_stride, unsigned src_x, unsigned src_y,
                      unsigned width, unsigned height)
{
   (void)dst_format; (void)dst; (void)dst_stride; (void)dst_x; (void)dst_y;
   (void)src_format; (void)src; (void)src_stride; (void)src_x; (void)src_y;
   (void)width; (void)height;
}

/* --- Stubs for swap functions in qnx_egl_swap.c --- */

QNX_EGL_EXPORT EGLBoolean
qnx_egl_SwapInterval(EGLDisplay dpy_in, EGLint interval)
{
   (void)dpy_in; (void)interval;
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_SwapBuffers(EGLDisplay dpy_in, EGLSurface surface)
{
   (void)dpy_in; (void)surface;
   return EGL_TRUE;
}

/* --- Mock QNX Screen functions --- */

static int
mock_get_buffer_iv(qnx_screen_buffer_t buf_in, int pname, int *param)
{
   struct mock_screen_buf *b = (struct mock_screen_buf *)buf_in;
   if (!b || b->magic != MOCK_BUF_MAGIC || !param)
      return -1;
   if (pname == QNX_SCREEN_PROPERTY_SIZE) {
      b->queried_0x28++;
      return -1;
   }
   if (b->fail_always_iv)
      return -1;
   if (b->fail_once_iv > 0) {
      b->fail_once_iv--;
      return -1;
   }
   switch (pname) {
   case QNX_SCREEN_PROPERTY_FORMAT:
      *param = b->format;
      return 0;
   case QNX_SCREEN_PROPERTY_STRIDE:
      *param = b->stride;
      return 0;
   case QNX_SCREEN_PROPERTY_BUFFER_SIZE:
      param[0] = b->dims[0];
      param[1] = b->dims[1];
      return 0;
   case QNX_SCREEN_PROPERTY_USAGE:
      b->queried_usage++;
      *param = b->usage;
      return 0;
   case QNX_SCREEN_PROPERTY_PLANAR_OFFSETS:
      param[0] = b->planar_offsets[0];
      param[1] = b->planar_offsets[1];
      param[2] = b->planar_offsets[2];
      return 0;
   default:
      return -1;
   }
}

static int
mock_get_buffer_pv(qnx_screen_buffer_t buf_in, int pname, void **param)
{
   struct mock_screen_buf *b = (struct mock_screen_buf *)buf_in;
   if (!b || b->magic != MOCK_BUF_MAGIC || !param)
      return -1;
   if (b->fail_once_pv > 0) {
      b->fail_once_pv--;
      return -1;
   }
   if (pname == QNX_SCREEN_PROPERTY_POINTER) {
      *param = b->vaddr;
      return 0;
   }
   return -1;
}

static int
mock_get_buffer_llv(qnx_screen_buffer_t buf_in, int pname, long long *param)
{
   struct mock_screen_buf *b = (struct mock_screen_buf *)buf_in;
   if (!b || b->magic != MOCK_BUF_MAGIC || !param)
      return -1;
   if (b->fail_once_llv > 0) {
      b->fail_once_llv--;
      return -1;
   }
   if (pname == QNX_SCREEN_PROPERTY_PHYSICAL_ADDRESS) {
      *param = b->paddr_ll;
      return 0;
   }
   return -1;
}

static int
mock_ref_pixmap(void *pix_in)
{
   struct mock_screen_pixmap *p = (struct mock_screen_pixmap *)pix_in;
   if (!p || p->magic != MOCK_PIX_MAGIC)
      return -1;
   if (p->fail_once_ref > 0) {
      p->fail_once_ref--;
      return -1;
   }
   p->refcnt++;
   return 0;
}

static int
mock_unref_pixmap(void *pix_in)
{
   struct mock_screen_pixmap *p = (struct mock_screen_pixmap *)pix_in;
   if (!p || p->magic != MOCK_PIX_MAGIC)
      return -1;
   p->refcnt--;
   return 0;
}

static int
mock_get_pixmap_pv(void *pix_in, int pname, void **param)
{
   struct mock_screen_pixmap *p = (struct mock_screen_pixmap *)pix_in;
   if (!p || p->magic != MOCK_PIX_MAGIC || !param)
      return -1;
   if (p->fail_once_pv > 0) {
      p->fail_once_pv--;
      return -1;
   }
   if (pname == QNX_SCREEN_PROPERTY_RENDER_BUFFERS) {
      if (p->use_front_buffer_only)
         return -1;
      *param = p->buf;
      return 0;
   }
   if (pname == QNX_SCREEN_PROPERTY_FRONT_BUFFER) {
      *param = p->buf;
      return 0;
   }
   return -1;
}

static int
mock_get_pixmap_iv(void *pix_in, int pname, int *param)
{
   struct mock_screen_pixmap *p = (struct mock_screen_pixmap *)pix_in;
   if (!p || p->magic != MOCK_PIX_MAGIC || !param)
      return -1;
   if (p->fail_once_iv > 0) {
      p->fail_once_iv--;
      return -1;
   }
   if (pname == QNX_SCREEN_PROPERTY_FORMAT) {
      if (p->fail_format_iv)
         return -1;
      *param = p->format;
      return 0;
   }
   return -1;
}

static int
mock_get_window_iv(qnx_screen_window_t win, int pname, int *param)
{
   struct mock_screen_window *w = (struct mock_screen_window *)win;
   if (!w || w->magic != MOCK_WIN_MAGIC || !param)
      return -1;
   switch (pname) {
   case QNX_SCREEN_PROPERTY_BUFFER_SIZE:
      w->queried_buffer_size++;
      if (w->fail_buffer_size)
         return -1;
      param[0] = w->buffer_size[0];
      param[1] = w->buffer_size[1];
      return 0;
   case QNX_SCREEN_PROPERTY_SIZE:
      w->queried_window_size++;
      if (w->fail_window_size)
         return -1;
      param[0] = w->window_size[0];
      param[1] = w->window_size[1];
      return 0;
   case QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT:
      w->queried_render_buffer_count++;
      *param = w->buf_count;
      return 0;
   case QNX_SCREEN_PROPERTY_SWAP_INTERVAL:
      *param = w->swap_interval;
      return 0;
   default:
      return -1;
   }
}

static int
mock_set_window_iv(qnx_screen_window_t win, int pname, const int *param)
{
   (void)win; (void)pname; (void)param;
   return -1;
}

static int
mock_get_window_pv(qnx_screen_window_t win, int pname, void **param)
{
   struct mock_screen_window *w = (struct mock_screen_window *)win;
   if (!w || w->magic != MOCK_WIN_MAGIC || !param)
      return -1;
   if (pname == QNX_SCREEN_PROPERTY_RENDER_BUFFERS) {
      w->queried_render_buffers++;
      for (int i = 0; i < w->buf_count && i < QNX_EGL_MAX_BUFFERS; i++)
         param[i] = w->bufs[i];
      return 0;
   }
   return -1;
}

static int
mock_post_window(qnx_screen_window_t win, qnx_screen_buffer_t buf,
                 int count, const int *rects, int flags)
{
   (void)win; (void)buf; (void)count; (void)rects; (void)flags;
   return 0;
}

static void
inject_mock_screen(struct qnx_screen_fns *fns)
{
   memset(fns, 0, sizeof(*fns));
   fns->owns_lib = 0;
   fns->get_window_iv = mock_get_window_iv;
   fns->set_window_iv = mock_set_window_iv;
   fns->get_window_pv = mock_get_window_pv;
   fns->get_buffer_iv = mock_get_buffer_iv;
   fns->get_buffer_pv = mock_get_buffer_pv;
   fns->get_buffer_llv = mock_get_buffer_llv;
   fns->post_window = mock_post_window;
   fns->ref_pixmap = mock_ref_pixmap;
   fns->unref_pixmap = mock_unref_pixmap;
   fns->get_pixmap_pv = mock_get_pixmap_pv;
   fns->get_pixmap_iv = mock_get_pixmap_iv;
}

static EGLDisplay
init_test_display(void)
{
   EGLDisplay dpy;
   EGLint maj = 0, min = 0;

   reset_mock_counters();
   memset(&g_default_dpy, 0, sizeof(g_default_dpy));
   inject_mock_screen(&g_default_dpy.screen);

   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   CHECK(dpy != EGL_NO_DISPLAY);
   CHECK_EQ_INT(eglInitialize(dpy, &maj, &min), EGL_TRUE);
   CHECK_EQ_INT(maj, 1);
   CHECK_EQ_INT(min, 4);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);
   return dpy;
}

static void
teardown_test_display(EGLDisplay dpy)
{
   CHECK_EQ_INT(eglTerminate(dpy), EGL_TRUE);
   CHECK_EQ_INT(g_default_dpy.init_count, 0);
   CHECK_EQ_INT(g_default_dpy.initialized, 0);
   CHECK_EQ_INT(g_screen_destroy_calls, 1);
   CHECK_EQ_INT(g_st_screen_destroy_calls, 0);
   CHECK_EQ_INT(g_glsl_refcnt, 0);
}

/* -------------------------------------------------------------------------- */
/* Test 1: Display lifecycle, refcount, and concurrent Initialize/Terminate   */
/* -------------------------------------------------------------------------- */

struct init_thread_arg {
   EGLDisplay dpy;
   int iterations;
};

static void *
init_term_worker(void *arg_in)
{
   struct init_thread_arg *arg = (struct init_thread_arg *)arg_in;
   for (int i = 0; i < arg->iterations; i++) {
      EGLint maj = 0, min = 0;
      CHECK_EQ_INT(eglInitialize(arg->dpy, &maj, &min), EGL_TRUE);
      CHECK_EQ_INT(maj, 1);
      CHECK_EQ_INT(min, 4);
      CHECK_EQ_INT(eglTerminate(arg->dpy), EGL_TRUE);
   }
   return NULL;
}

static void
test_display_refcount_and_concurrency(void)
{
   EGLDisplay dpy;
   EGLDisplay bad_dpy = (EGLDisplay)(uintptr_t)0xdeadbeefULL;
   EGLint maj = 0, min = 0;

   reset_mock_counters();
   memset(&g_default_dpy, 0, sizeof(g_default_dpy));
   inject_mock_screen(&g_default_dpy.screen);

   /* Invalid display errors */
   CHECK_EQ_INT(eglInitialize(bad_dpy, &maj, &min), EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_DISPLAY);
   CHECK_EQ_INT(eglTerminate(bad_dpy), EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_DISPLAY);
   CHECK(eglQueryString(bad_dpy, EGL_VENDOR) == NULL);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_DISPLAY);

   /* Failed fd_screen_create must leave display uninitialized cleanly */
   g_fail_fd_screen_create = true;
   dpy = eglGetDisplay((EGLNativeDisplayType)(uintptr_t)0x1234u);
   CHECK_EQ_PTR((void *)(uintptr_t)g_default_dpy.native_display,
                (void *)(uintptr_t)0x1234u);
   CHECK_EQ_INT(eglInitialize(dpy, &maj, &min), EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_NOT_INITIALIZED);
   CHECK_EQ_INT(g_default_dpy.init_count, 0);
   CHECK_EQ_INT(g_glsl_refcnt, 0);
   g_fail_fd_screen_create = false;

   /* Nested Initialize / Terminate refcount */
   inject_mock_screen(&g_default_dpy.screen);
   CHECK_EQ_INT(eglInitialize(dpy, &maj, &min), EGL_TRUE);
   CHECK_EQ_INT(g_default_dpy.init_count, 1);
   CHECK_EQ_INT(g_screen_create_calls, 2);
   CHECK_EQ_INT(g_glsl_refcnt, 1);

   CHECK_EQ_INT(eglInitialize(dpy, &maj, &min), EGL_TRUE);
   CHECK_EQ_INT(g_default_dpy.init_count, 2);
   CHECK_EQ_INT(g_screen_create_calls, 2);

   CHECK_EQ_INT(eglTerminate(dpy), EGL_TRUE);
   CHECK_EQ_INT(g_default_dpy.init_count, 1);
   CHECK_EQ_INT(g_default_dpy.initialized, 1);
   CHECK_EQ_INT(g_screen_destroy_calls, 0);

   /* Concurrent threads initializing/terminating while base ref == 1 */
   pthread_t th[4];
   struct init_thread_arg args[4];
   for (int i = 0; i < 4; i++) {
      args[i].dpy = dpy;
      args[i].iterations = 200;
      CHECK_EQ_INT(pthread_create(&th[i], NULL, init_term_worker, &args[i]), 0);
   }
   for (int i = 0; i < 4; i++)
      CHECK_EQ_INT(pthread_join(th[i], NULL), 0);

   CHECK_EQ_INT(g_default_dpy.init_count, 1);
   CHECK_EQ_INT(g_default_dpy.initialized, 1);
   CHECK_EQ_INT(g_screen_create_calls, 2);
   CHECK_EQ_INT(g_screen_destroy_calls, 0);

   /* Final terminate tears down */
   CHECK_EQ_INT(eglTerminate(dpy), EGL_TRUE);
   CHECK_EQ_INT(g_default_dpy.init_count, 0);
   CHECK_EQ_INT(g_default_dpy.initialized, 0);
   CHECK_EQ_INT(g_screen_destroy_calls, 1);
   CHECK_EQ_INT(g_glsl_refcnt, 0);

   /* Extra Terminate is a safe no-op returning EGL_TRUE */
   CHECK_EQ_INT(eglTerminate(dpy), EGL_TRUE);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);

   puts("  [PASS] test_display_refcount_and_concurrency");
}

/* -------------------------------------------------------------------------- */
/* Test 2: 27-entry EGLConfig matrix, sorting, QFD_MSAA, strings              */
/* -------------------------------------------------------------------------- */

static EGLint
get_cfg_attr(EGLDisplay dpy, EGLConfig cfg, EGLint attr)
{
   EGLint val = -9999;
   CHECK_EQ_INT(eglGetConfigAttrib(dpy, cfg, attr, &val), EGL_TRUE);
   return val;
}

static void
test_configs_and_strings(void)
{
   unsetenv("QFD_MSAA");
   unsetenv("QFD_EGL_VENDOR");
   EGLDisplay dpy = init_test_display();

   /* Vendor default & override + extensions */
   CHECK_STREQ(eglQueryString(dpy, EGL_VENDOR), "Mesa Project");
   setenv("QFD_EGL_VENDOR", "CustomTestVendor", 1);
   CHECK_STREQ(eglQueryString(dpy, EGL_VENDOR), "CustomTestVendor");
   unsetenv("QFD_EGL_VENDOR");
   CHECK_STREQ(eglQueryString(dpy, EGL_VENDOR), "Mesa Project");

   const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
   CHECK(exts != NULL);
   CHECK(strstr(exts, "EGL_KHR_create_context") != NULL);
   CHECK(strstr(exts, "EGL_KHR_surfaceless_context") != NULL);
   CHECK(strstr(exts, "EGL_KHR_image") != NULL);
   CHECK(strstr(exts, "EGL_KHR_image_base") != NULL);
   CHECK(strstr(exts, "EGL_KHR_image_pixmap") != NULL);
   CHECK(strstr(exts, "EGL_KHR_fence_sync") != NULL);
   CHECK(strstr(exts, "EGL_KHR_get_all_proc_addresses") != NULL);
   CHECK(strstr(exts, "EGL_KHR_gl_texture_2D_image") == NULL);

   /* BindAPI / QueryAPI */
   CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);
   CHECK_EQ_INT(eglBindAPI(EGL_OPENGL_API), EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
   CHECK_EQ_INT(eglBindAPI(EGL_OPENGL_ES_API), EGL_TRUE);

   /* 27 configs with QFD_MSAA=1 (default) */
   EGLint total = 0;
   CHECK_EQ_INT(eglGetConfigs(dpy, NULL, 0, &total), EGL_TRUE);
   CHECK_EQ_INT(total, 27);

   EGLConfig cfgs[27];
   EGLint got = 0;
   CHECK_EQ_INT(eglGetConfigs(dpy, cfgs, 27, &got), EGL_TRUE);
   CHECK_EQ_INT(got, 27);

   /* Verify deterministic config_id 1..27 and invariant attributes */
   for (int i = 0; i < 27; i++) {
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_CONFIG_ID), i + 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_NATIVE_RENDERABLE), EGL_TRUE);
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_MAX_SWAP_INTERVAL), 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_MIN_SWAP_INTERVAL), 0);
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_COLOR_BUFFER_TYPE), EGL_RGB_BUFFER);
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_CONFIG_CAVEAT), EGL_NONE);
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_BIND_TO_TEXTURE_RGB), EGL_TRUE);
      EGLint a = get_cfg_attr(dpy, cfgs[i], EGL_ALPHA_SIZE);
      CHECK_EQ_INT(get_cfg_attr(dpy, cfgs[i], EGL_BIND_TO_TEXTURE_RGBA),
                   a > 0 ? EGL_TRUE : EGL_FALSE);
   }

   /* Default sort order picks 0x ahead of 2x/4x when EGL_SAMPLES omitted */
   {
      const EGLint attrs[] = {
         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
         EGL_DEPTH_SIZE, 16, EGL_NONE
      };
      EGLConfig chosen[12];
      EGLint n = 0;
      CHECK_EQ_INT(eglChooseConfig(dpy, attrs, chosen, 12, &n), EGL_TRUE);
      CHECK(n >= 3);
      CHECK_EQ_INT(get_cfg_attr(dpy, chosen[0], EGL_SAMPLES), 0);
      CHECK_EQ_INT(get_cfg_attr(dpy, chosen[0], EGL_SAMPLE_BUFFERS), 0);
      /* All RGB8888/BGRX8888 configs with depth>=16: smallest buffer_size (24) first,
       * then 0x before 2x before 4x. */
      CHECK_EQ_INT(get_cfg_attr(dpy, chosen[0], EGL_BUFFER_SIZE), 24);
      CHECK_EQ_INT(get_cfg_attr(dpy, chosen[0], EGL_DEPTH_SIZE), 16);
   }

   /* Requesting EGL_SAMPLES=2 picks 2x; EGL_SAMPLES=4 picks 4x */
   {
      const EGLint attrs2[] = {
         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
         EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
         EGL_SAMPLES, 2, EGL_NONE
      };
      EGLConfig c2 = NULL;
      EGLint n2 = 0;
      CHECK_EQ_INT(eglChooseConfig(dpy, attrs2, &c2, 1, &n2), EGL_TRUE);
      CHECK_EQ_INT(n2, 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, c2, EGL_SAMPLES), 2);
      CHECK_EQ_INT(get_cfg_attr(dpy, c2, EGL_SAMPLE_BUFFERS), 1);

      const EGLint attrs4[] = {
         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
         EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
         EGL_SAMPLES, 4, EGL_NONE
      };
      EGLConfig c4 = NULL;
      EGLint n4 = 0;
      CHECK_EQ_INT(eglChooseConfig(dpy, attrs4, &c4, 1, &n4), EGL_TRUE);
      CHECK_EQ_INT(n4, 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, c4, EGL_SAMPLES), 4);
      CHECK_EQ_INT(get_cfg_attr(dpy, c4, EGL_SAMPLE_BUFFERS), 1);
   }

   /* EGL_CONFIG_ID exact match ignores all other attributes (even impossible ones) */
   {
      const EGLint attrs_id[] = {
         EGL_CONFIG_ID, 25,
         EGL_RED_SIZE, 16,
         EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
         EGL_DEPTH_SIZE, 32,
         EGL_NONE
      };
      EGLConfig cid = NULL;
      EGLint nid = 0;
      CHECK_EQ_INT(eglChooseConfig(dpy, attrs_id, &cid, 1, &nid), EGL_TRUE);
      CHECK_EQ_INT(nid, 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, cid, EGL_CONFIG_ID), 25);
      CHECK_EQ_INT(get_cfg_attr(dpy, cid, EGL_SAMPLES), 4);
      CHECK_EQ_INT(get_cfg_attr(dpy, cid, EGL_RED_SIZE), 5);
   }

   /* Nav query: WINDOW | PBUFFER, DEPTH=8, STENCIL=8, BIND_TO_TEXTURE_RGB(A)=1 */
   {
      const EGLint nav_attrs[] = {
         EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
         EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
         EGL_DEPTH_SIZE, 8, EGL_STENCIL_SIZE, 8,
         EGL_BIND_TO_TEXTURE_RGB, EGL_TRUE,
         EGL_BIND_TO_TEXTURE_RGBA, EGL_TRUE,
         EGL_NONE
      };
      EGLConfig cnav = NULL;
      EGLint nnav = 0;
      CHECK_EQ_INT(eglChooseConfig(dpy, nav_attrs, &cnav, 1, &nnav), EGL_TRUE);
      CHECK_EQ_INT(nnav, 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, cnav, EGL_CONFIG_ID), 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, cnav, EGL_SAMPLES), 0);
      CHECK_EQ_INT(get_cfg_attr(dpy, cnav, EGL_DEPTH_SIZE), 24);
      CHECK_EQ_INT(get_cfg_attr(dpy, cnav, EGL_STENCIL_SIZE), 8);
   }

   /* RetroArch Z0/S0 query */
   {
      const EGLint ra_attrs[] = {
         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
         EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
         EGL_NONE
      };
      EGLConfig cra = NULL;
      EGLint nra = 0;
      CHECK_EQ_INT(eglChooseConfig(dpy, ra_attrs, &cra, 1, &nra), EGL_TRUE);
      CHECK_EQ_INT(nra, 1);
      CHECK_EQ_INT(get_cfg_attr(dpy, cra, EGL_SAMPLES), 0);
      CHECK_EQ_INT(get_cfg_attr(dpy, cra, EGL_DEPTH_SIZE), 0);
      CHECK_EQ_INT(get_cfg_attr(dpy, cra, EGL_STENCIL_SIZE), 0);
      CHECK_EQ_INT(get_cfg_attr(dpy, cra, EGL_CONFIG_ID), 3);
   }

   /* EGL_MATCH_NATIVE_PIXMAP matching pixmap Screen format */
   {
      uint8_t dummy_px[64] = {0};
      struct mock_screen_buf pbuf = {
         .magic = MOCK_BUF_MAGIC,
         .dims = { 16, 16 },
         .format = QNX_SCREEN_FORMAT_RGB565,
         .stride = 32,
         .vaddr = dummy_px,
      };
      int map_flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_32BIT
      map_flags |= MAP_32BIT;
#endif
      struct mock_screen_pixmap *pix = (struct mock_screen_pixmap *)mmap(
         (void *)(uintptr_t)0x20000000u, 4096, PROT_READ | PROT_WRITE,
         map_flags, -1, 0);
      CHECK(pix != MAP_FAILED);
      if ((uintptr_t)pix <= 0x7fffffffu) {
         memset(pix, 0, sizeof(*pix));
         pix->magic = MOCK_PIX_MAGIC;
         pix->buf = &pbuf;
         pix->format = QNX_SCREEN_FORMAT_RGB565;
         const EGLint pix_attrs[] = {
            EGL_SURFACE_TYPE, EGL_PIXMAP_BIT,
            EGL_MATCH_NATIVE_PIXMAP, (EGLint)(uintptr_t)pix,
            EGL_NONE
         };
         EGLConfig cpix[9];
         EGLint npix = 0;
         CHECK_EQ_INT(eglChooseConfig(dpy, pix_attrs, cpix, 9, &npix), EGL_TRUE);
         CHECK_EQ_INT(npix, 9); /* 3 depth * 3 msaa for RGB565 */
         for (int i = 0; i < npix; i++) {
            CHECK_EQ_INT(get_cfg_attr(dpy, cpix[i], EGL_NATIVE_VISUAL_ID),
                         QNX_SCREEN_FORMAT_RGB565);
         }

         /* Also test fallback when pixmap iv fails and buffer format is used */
         pix->fail_format_iv = 1;
         pbuf.format = QNX_SCREEN_FORMAT_RGBX8888;
         CHECK_EQ_INT(eglChooseConfig(dpy, pix_attrs, cpix, 9, &npix), EGL_TRUE);
         CHECK_EQ_INT(npix, 9);
         CHECK_EQ_INT(get_cfg_attr(dpy, cpix[0], EGL_NATIVE_VISUAL_ID),
                      QNX_SCREEN_FORMAT_RGBX8888);
      }
      munmap(pix, 4096);
   }

   /* QFD_MSAA=0 hides & rejects MSAA configs */
   setenv("QFD_MSAA", "0", 1);
   {
      EGLint n0 = 0;
      EGLConfig cfgs0[27];
      CHECK_EQ_INT(eglGetConfigs(dpy, cfgs0, 27, &n0), EGL_TRUE);
      CHECK_EQ_INT(n0, 9);
      for (int i = 0; i < 9; i++) {
         CHECK_EQ_INT(get_cfg_attr(dpy, cfgs0[i], EGL_SAMPLES), 0);
         CHECK_EQ_INT(get_cfg_attr(dpy, cfgs0[i], EGL_CONFIG_ID), i + 1);
      }

      /* MSAA config pointer (config_id 10 = index 9) must be rejected now */
      EGLint tmp = 0;
      CHECK_EQ_INT(eglGetConfigAttrib(dpy, cfgs[9], EGL_SAMPLES, &tmp), EGL_FALSE);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_CONFIG);

      /* Requesting EGL_SAMPLES=2 must return 0 configs */
      const EGLint msaa2[] = { EGL_SAMPLES, 2, EGL_NONE };
      EGLConfig cmsaa = NULL;
      EGLint nmsaa = -1;
      CHECK_EQ_INT(eglChooseConfig(dpy, msaa2, &cmsaa, 1, &nmsaa), EGL_TRUE);
      CHECK_EQ_INT(nmsaa, 0);

      /* Even EGL_CONFIG_ID=10 must not match when QFD_MSAA=0 */
      const EGLint id10[] = { EGL_CONFIG_ID, 10, EGL_NONE };
      CHECK_EQ_INT(eglChooseConfig(dpy, id10, &cmsaa, 1, &nmsaa), EGL_TRUE);
      CHECK_EQ_INT(nmsaa, 0);
   }
   unsetenv("QFD_MSAA");

   teardown_test_display(dpy);
   puts("  [PASS] test_configs_and_strings");
}

/* -------------------------------------------------------------------------- */
/* Test 3: Screen format mapping & qnx_query_screen_buffer                    */
/* -------------------------------------------------------------------------- */

static void
test_screen_formats_and_buffer_query(void)
{
   /* qnx_screen_format_to_pipe for all documented formats + unknown */
   CHECK_EQ_INT(qnx_screen_format_to_pipe(QNX_SCREEN_FORMAT_RGBA5551),
                PIPE_FORMAT_B5G5R5A1_UNORM);
   CHECK_EQ_INT(qnx_screen_format_to_pipe(QNX_SCREEN_FORMAT_RGBX5551),
                PIPE_FORMAT_B5G5R5X1_UNORM);
   CHECK_EQ_INT(qnx_screen_format_to_pipe(QNX_SCREEN_FORMAT_RGB565),
                PIPE_FORMAT_B5G6R5_UNORM);
   CHECK_EQ_INT(qnx_screen_format_to_pipe(QNX_SCREEN_FORMAT_RGB888),
                PIPE_FORMAT_NONE);
   CHECK_EQ_INT(qnx_screen_format_to_pipe(QNX_SCREEN_FORMAT_RGBA8888),
                PIPE_FORMAT_B8G8R8A8_UNORM);
   CHECK_EQ_INT(qnx_screen_format_to_pipe(QNX_SCREEN_FORMAT_RGBX8888),
                PIPE_FORMAT_B8G8R8X8_UNORM);
   CHECK_EQ_INT(qnx_screen_format_to_pipe(QNX_SCREEN_FORMAT_NV12),
                PIPE_FORMAT_NV12);
   CHECK_EQ_INT(qnx_screen_format_to_pipe(999), PIPE_FORMAT_NONE);

   struct qnx_screen_fns fns;
   inject_mock_screen(&fns);

   uint8_t dummy_buf[4096];
   struct qnx_screen_buf_info info;

   /* RGB buffer with paddr_lo == 0, non-zero usage, and 1x transient errors */
   struct mock_screen_buf rgb = {
      .magic = MOCK_BUF_MAGIC,
      .dims = { 800, 480 },
      .format = QNX_SCREEN_FORMAT_RGBA8888,
      .stride = 3200,
      .usage = 0x26,
      .vaddr = dummy_buf,
      .paddr_ll = 0, /* Valid! */
      .fail_once_iv = 1,
      .fail_once_pv = 1,
      .fail_once_llv = 1,
   };
   CHECK_EQ_INT(qnx_query_screen_buffer(&fns, &rgb, &info), 0);
   CHECK_EQ_INT(rgb.queried_0x28, 0); /* Never query 0x28 on screen_buffer_t! */
   CHECK_EQ_INT(rgb.queried_usage, 1);
   CHECK_EQ_INT(info.dims[0], 800);
   CHECK_EQ_INT(info.dims[1], 480);
   CHECK_EQ_INT(info.screen_format, QNX_SCREEN_FORMAT_RGBA8888);
   CHECK_EQ_INT(info.stride, 3200);
   CHECK_EQ_INT(info.usage, 0x26);
   CHECK_EQ_PTR(info.vaddr, dummy_buf);
   CHECK_EQ_INT(info.paddr_lo, 0u);
   CHECK_EQ_INT(info.size, 3200 * ((480 + 31) & ~31));

   /* NV12 buffer size computation + planar offsets + paddr_lo */
   struct mock_screen_buf nv12 = {
      .magic = MOCK_BUF_MAGIC,
      .dims = { 480, 272 },
      .format = QNX_SCREEN_FORMAT_NV12,
      .stride = 480,
      .usage = 0x06,
      .planar_offsets = { 0, 480 * 288, 0 },
      .vaddr = dummy_buf,
      .paddr_ll = 0x12345000LL,
   };
   CHECK_EQ_INT(qnx_query_screen_buffer(&fns, &nv12, &info), 0);
   CHECK_EQ_INT(nv12.queried_0x28, 0);
   CHECK_EQ_INT(info.planar_offsets[0], 0);
   CHECK_EQ_INT(info.planar_offsets[1], 480 * 288);
   CHECK_EQ_INT(info.paddr_lo, 0x12345000u);
   CHECK_EQ_INT(info.size, (480 * 288) + 480 * (((272 / 2) + 31) & ~31));

   /* Invalid cases */
   struct mock_screen_buf bad = rgb;
   bad.vaddr = NULL;
   CHECK_EQ_INT(qnx_query_screen_buffer(&fns, &bad, &info), -1);

   bad = rgb;
   bad.dims[0] = 0;
   CHECK_EQ_INT(qnx_query_screen_buffer(&fns, &bad, &info), -1);

   bad = nv12;
   bad.planar_offsets[1] = 0; /* invalid UV offset <= Y offset */
   CHECK_EQ_INT(qnx_query_screen_buffer(&fns, &bad, &info), -1);

   bad = rgb;
   bad.fail_always_iv = 1;
   CHECK_EQ_INT(qnx_query_screen_buffer(&fns, &bad, &info), -1);

   puts("  [PASS] test_screen_formats_and_buffer_query");
}

/* -------------------------------------------------------------------------- */
/* Test 4: EGL_KHR_image_pixmap (RGB + NV12 2-plane shared fd_bo refcount)    */
/* -------------------------------------------------------------------------- */

static void
test_egl_image_pixmap(void)
{
   EGLDisplay dpy = init_test_display();
   uint8_t pixel_mem[4096];

   /* 4a: RGB RGBA8888 pixmap import + fscreen validation + destroy */
   {
      struct mock_screen_buf rbuf = {
         .magic = MOCK_BUF_MAGIC,
         .dims = { 128, 64 },
         .format = QNX_SCREEN_FORMAT_RGBA8888,
         .stride = 512,
         .usage = 0x26,
         .vaddr = pixel_mem,
         .paddr_ll = 0,
      };
      struct mock_screen_pixmap rpix = {
         .magic = MOCK_PIX_MAGIC,
         .buf = &rbuf,
         .format = QNX_SCREEN_FORMAT_RGBA8888,
         .refcnt = 0,
         .fail_once_ref = 1,
         .fail_once_pv = 1,
      };

      EGLImageKHR img = eglCreateImageKHR(dpy, EGL_NO_CONTEXT,
                                          EGL_NATIVE_PIXMAP_KHR,
                                          (EGLClientBuffer)&rpix, NULL);
      CHECK(img != EGL_NO_IMAGE_KHR);
      CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);
      CHECK_EQ_INT(rpix.refcnt, 1);
      CHECK_EQ_INT(g_bo_allocs, 1);
      CHECK_EQ_INT(g_bo_live, 1);
      CHECK(qnx_fscreen_validate_egl_image(&g_default_dpy.fscreen, img));

      struct st_egl_image st_img;
      memset(&st_img, 0, sizeof(st_img));
      CHECK(qnx_fscreen_get_egl_image(&g_default_dpy.fscreen, img, &st_img));
      CHECK(st_img.texture != NULL);
      CHECK_EQ_INT(st_img.format, PIPE_FORMAT_B8G8R8A8_UNORM);
      CHECK_EQ_INT(st_img.internalformat, GL_RGBA);
      CHECK_EQ_INT(st_img.texture->refcnt, 2);
      pipe_resource_reference(&st_img.texture, NULL);

      CHECK_EQ_INT(eglDestroyImageKHR(dpy, img), EGL_TRUE);
      CHECK_EQ_INT(rpix.refcnt, 0);
      CHECK_EQ_INT(g_bo_dels, 1);
      CHECK_EQ_INT(g_bo_live, 0);
      CHECK(!qnx_fscreen_validate_egl_image(&g_default_dpy.fscreen, img));

      /* Double destroy and fscreen queries on destroyed handle: must fail
       * cleanly with EGL_BAD_PARAMETER / false without UAF. */
      CHECK_EQ_INT(eglDestroyImageKHR(dpy, img), EGL_FALSE);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
      CHECK(!qnx_fscreen_validate_egl_image(&g_default_dpy.fscreen, img));
      memset(&st_img, 0, sizeof(st_img));
      CHECK(!qnx_fscreen_get_egl_image(&g_default_dpy.fscreen, img, &st_img));
      CHECK_EQ_PTR(st_img.texture, NULL);
      CHECK_EQ_INT(rpix.refcnt, 0);
      CHECK_EQ_INT(g_bo_dels, 1);
      CHECK_EQ_INT(g_bo_live, 0);
   }

   /* 4b: Linear NV12 pixmap -> 2-plane R8_UNORM + R8G8_UNORM sharing 1 fd_bo */
   {
      g_bo_allocs = 0;
      g_bo_dels = 0;
      g_bo_live = 0;
      struct mock_screen_buf nbuf = {
         .magic = MOCK_BUF_MAGIC,
         .dims = { 480, 272 },
         .format = QNX_SCREEN_FORMAT_NV12,
         .stride = 480,
         .usage = 0x06,
         .planar_offsets = { 0, 138240, 0 },
         .vaddr = pixel_mem,
         .paddr_ll = 0x20000000LL,
      };
      struct mock_screen_pixmap npix = {
         .magic = MOCK_PIX_MAGIC,
         .buf = &nbuf,
         .format = QNX_SCREEN_FORMAT_NV12,
         .refcnt = 0,
         .use_front_buffer_only = 1, /* Also exercises FRONT_BUFFER fallback */
      };

      const EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
      EGLImageKHR img = eglCreateImageKHR(dpy, EGL_NO_CONTEXT,
                                          EGL_NATIVE_PIXMAP_KHR,
                                          (EGLClientBuffer)&npix, attrs);
      CHECK(img != EGL_NO_IMAGE_KHR);
      CHECK_EQ_INT(npix.refcnt, 1);
      /* Only ONE fd_bo created for both planes; initial shared_bo ref already dropped! */
      CHECK_EQ_INT(g_bo_allocs, 1);
      CHECK_EQ_INT(g_bo_live, 1);
      CHECK_EQ_INT(g_bo_dels, 0);

      struct st_egl_image st_img;
      memset(&st_img, 0, sizeof(st_img));
      CHECK(qnx_fscreen_get_egl_image(&g_default_dpy.fscreen, img, &st_img));
      CHECK_EQ_INT(st_img.format, PIPE_FORMAT_NV12);
      CHECK_EQ_INT(st_img.internalformat, GL_RGBA);
      CHECK_EQ_INT(st_img.yuv_color_space, __DRI_YUV_COLOR_SPACE_ITU_REC601);
      CHECK_EQ_INT(st_img.yuv_range, __DRI_YUV_NARROW_RANGE);
      CHECK(!st_img.imported_dmabuf);

      struct mock_pipe_resource *p0 = (struct mock_pipe_resource *)st_img.texture;
      CHECK(p0 != NULL);
      CHECK(p0->base.next != NULL);
      struct mock_pipe_resource *p1 = (struct mock_pipe_resource *)p0->base.next;
      CHECK_EQ_INT(p0->base.format, PIPE_FORMAT_R8_UNORM);
      CHECK_EQ_INT(p0->base.width0, 480);
      CHECK_EQ_INT(p0->base.height0, 272);
      CHECK_EQ_INT(p0->whandle.stride, 480);
      CHECK_EQ_INT(p0->whandle.offset, 0);
      CHECK_EQ_INT(p1->base.format, PIPE_FORMAT_R8G8_UNORM);
      CHECK_EQ_INT(p1->base.width0, 240);
      CHECK_EQ_INT(p1->base.height0, 136);
      CHECK_EQ_INT(p1->whandle.stride, 480);
      CHECK_EQ_INT(p1->whandle.offset, 138240);
      /* Both planes reference the exact same fd_bo, with refcnt == 2 (1 per plane) */
      CHECK_EQ_PTR(p0->bo, p1->bo);
      CHECK_EQ_INT(p0->bo->refcnt, 2);

      pipe_resource_reference(&st_img.texture, NULL);
      CHECK_EQ_INT(p0->bo->refcnt, 2);

      CHECK_EQ_INT(eglDestroyImageKHR(dpy, img), EGL_TRUE);
      CHECK_EQ_INT(npix.refcnt, 0);
      CHECK_EQ_INT(g_bo_dels, 1);
      CHECK_EQ_INT(g_bo_live, 0);
   }

   /* 4c: Negative / rejection cases */
   {
      struct mock_screen_buf bad_fmt_buf = {
         .magic = MOCK_BUF_MAGIC,
         .dims = { 16, 16 },
         .format = QNX_SCREEN_FORMAT_RGB888,
         .stride = 48,
         .vaddr = pixel_mem,
      };
      struct mock_screen_pixmap bad_pix = {
         .magic = MOCK_PIX_MAGIC,
         .buf = &bad_fmt_buf,
         .format = QNX_SCREEN_FORMAT_RGB888,
         .refcnt = 0,
      };

      /* Invalid target */
      CHECK_EQ_PTR(eglCreateImageKHR(dpy, EGL_NO_CONTEXT,
                                     0x30B1 /* GL_TEXTURE_2D_KHR */,
                                     (EGLClientBuffer)&bad_pix, NULL),
                   EGL_NO_IMAGE_KHR);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);

      /* Non-NO_CONTEXT */
      CHECK_EQ_PTR(eglCreateImageKHR(dpy, (EGLContext)(uintptr_t)1,
                                     EGL_NATIVE_PIXMAP_KHR,
                                     (EGLClientBuffer)&bad_pix, NULL),
                   EGL_NO_IMAGE_KHR);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);

      /* Unsupported RGB888 must unref pixmap and return EGL_BAD_PARAMETER */
      CHECK_EQ_PTR(eglCreateImageKHR(dpy, EGL_NO_CONTEXT,
                                     EGL_NATIVE_PIXMAP_KHR,
                                     (EGLClientBuffer)&bad_pix, NULL),
                   EGL_NO_IMAGE_KHR);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
      CHECK_EQ_INT(bad_pix.refcnt, 0);

      /* Null pixmap */
      CHECK_EQ_PTR(eglCreateImageKHR(dpy, EGL_NO_CONTEXT,
                                     EGL_NATIVE_PIXMAP_KHR,
                                     (EGLClientBuffer)0, NULL),
                   EGL_NO_IMAGE_KHR);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_NATIVE_PIXMAP);

      /* Invalid destroy */
      CHECK_EQ_INT(eglDestroyImageKHR(dpy, EGL_NO_IMAGE_KHR), EGL_FALSE);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
   }

   teardown_test_display(dpy);
   puts("  [PASS] test_egl_image_pixmap");
}

/* -------------------------------------------------------------------------- */
/* Test 5: EGL_KHR_fence_sync                                                 */
/* -------------------------------------------------------------------------- */

static void
test_egl_fence_sync(void)
{
   EGLDisplay dpy = init_test_display();
   EGLConfig cfg = NULL;
   EGLint ncfg = 0;
   CHECK_EQ_INT(eglChooseConfig(dpy, NULL, &cfg, 1, &ncfg), EGL_TRUE);
   CHECK(ncfg >= 1);

   /* Must fail with EGL_BAD_MATCH if no context is current */
   CHECK_EQ_PTR(eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL),
                EGL_NO_SYNC_KHR);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_MATCH);

   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
   CHECK(ctx != EGL_NO_CONTEXT);
   CHECK_EQ_INT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx),
                EGL_TRUE);

   /* Unsupported sync type or non-empty attrib_list */
   CHECK_EQ_PTR(eglCreateSyncKHR(dpy, 0x30FA, NULL), EGL_NO_SYNC_KHR);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_ATTRIBUTE);
   const EGLint bad_attr[] = { 0x3000, 1, EGL_NONE };
   CHECK_EQ_PTR(eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, bad_attr),
                EGL_NO_SYNC_KHR);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_ATTRIBUTE);

   /* Unsignaled fence -> timeout, then signaled -> satisfied + GetSyncAttrib */
   g_next_flush_creates_fence = true;
   g_next_fence_signaled = false;
   g_last_flush_flags = 0xdeadbeefu;
   EGLSyncKHR sync = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
   CHECK(sync != EGL_NO_SYNC_KHR);
   /* Crucial invariant: flags == 0, NEVER ST_FLUSH_FRONT */
   CHECK_EQ_INT(g_last_flush_flags, 0u);
   CHECK(g_last_created_fence != NULL);

   EGLint val = -1;
   CHECK_EQ_INT(eglGetSyncAttribKHR(dpy, sync, EGL_SYNC_TYPE_KHR, &val), EGL_TRUE);
   CHECK_EQ_INT(val, EGL_SYNC_FENCE_KHR);
   CHECK_EQ_INT(eglGetSyncAttribKHR(dpy, sync, EGL_SYNC_CONDITION_KHR, &val), EGL_TRUE);
   CHECK_EQ_INT(val, EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR);
   CHECK_EQ_INT(eglGetSyncAttribKHR(dpy, sync, EGL_SYNC_STATUS_KHR, &val), EGL_TRUE);
   CHECK_EQ_INT(val, EGL_UNSIGNALED_KHR);

   /* Timeout */
   int prev_flushes = g_flush_calls;
   CHECK_EQ_INT(eglClientWaitSyncKHR(dpy, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                                     1000ULL),
                EGL_TIMEOUT_EXPIRED_KHR);
   CHECK_EQ_INT(g_flush_calls, prev_flushes + 1);
   CHECK_EQ_INT(g_last_flush_flags, 0u);

   /* Signal fence and poll via GetSyncAttribKHR */
   g_last_created_fence->signaled = true;
   CHECK_EQ_INT(eglGetSyncAttribKHR(dpy, sync, EGL_SYNC_STATUS_KHR, &val), EGL_TRUE);
   CHECK_EQ_INT(val, EGL_SIGNALED_KHR);

   /* Already signaled -> immediate EGL_CONDITION_SATISFIED_KHR */
   CHECK_EQ_INT(eglClientWaitSyncKHR(dpy, sync, 0, EGL_FOREVER_KHR),
                EGL_CONDITION_SATISFIED_KHR);

   CHECK_EQ_INT(eglDestroySyncKHR(dpy, sync), EGL_TRUE);
   CHECK(g_last_created_fence == NULL); /* Fence refcount reached 0 and freed */

   /* Double destroy and wait/attrib on destroyed sync: must return EGL_FALSE
    * with EGL_BAD_PARAMETER safely without UAF. */
   CHECK_EQ_INT(eglDestroySyncKHR(dpy, sync), EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
   prev_flushes = g_flush_calls;
   CHECK_EQ_INT(eglClientWaitSyncKHR(dpy, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                                     0ULL),
                EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
   CHECK_EQ_INT(g_flush_calls, prev_flushes);
   val = -123;
   CHECK_EQ_INT(eglGetSyncAttribKHR(dpy, sync, EGL_SYNC_STATUS_KHR, &val),
                EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
   CHECK_EQ_INT(val, -123);

   /* NULL fence returned from st_context_flush -> immediately signaled */
   g_next_flush_creates_fence = false;
   sync = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
   CHECK(sync != EGL_NO_SYNC_KHR);
   CHECK_EQ_INT(eglGetSyncAttribKHR(dpy, sync, EGL_SYNC_STATUS_KHR, &val), EGL_TRUE);
   CHECK_EQ_INT(val, EGL_SIGNALED_KHR);
   CHECK_EQ_INT(eglClientWaitSyncKHR(dpy, sync, 0, 0), EGL_CONDITION_SATISFIED_KHR);
   CHECK_EQ_INT(eglDestroySyncKHR(dpy, sync), EGL_TRUE);

   CHECK_EQ_INT(eglDestroyContext(dpy, ctx), EGL_TRUE);
   teardown_test_display(dpy);
   puts("  [PASS] test_egl_fence_sync");
}

/* -------------------------------------------------------------------------- */
/* Test 6: share_context, QFD_GLTHREAD modes, TLS isolation, QueryContext     */
/* -------------------------------------------------------------------------- */

struct tls_thread_arg {
   EGLDisplay dpy;
   EGLContext main_ctx;
   EGLContext worker_ctx;
   int ok;
};

static void *
tls_isolation_worker(void *arg_in)
{
   struct tls_thread_arg *a = (struct tls_thread_arg *)arg_in;
   a->ok = 0;

   /* Must NOT see main thread's context or error */
   CHECK_EQ_PTR(eglGetCurrentContext(), EGL_NO_CONTEXT);
   CHECK_EQ_PTR(eglGetCurrentSurface(EGL_DRAW), EGL_NO_SURFACE);
   CHECK_EQ_PTR(eglGetCurrentDisplay(), EGL_NO_DISPLAY);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);

   /* Trigger error on worker thread */
   CHECK_EQ_INT(eglBindAPI(0x9999), EGL_FALSE);
   CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);

   /* Make worker_ctx current on worker thread */
   CHECK_EQ_INT(eglMakeCurrent(a->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
                               a->worker_ctx),
                EGL_TRUE);
   CHECK_EQ_PTR(eglGetCurrentContext(), a->worker_ctx);
   CHECK_EQ_PTR(eglGetCurrentDisplay(), a->dpy);

   CHECK_EQ_INT(eglReleaseThread(), EGL_TRUE);
   CHECK_EQ_PTR(eglGetCurrentContext(), EGL_NO_CONTEXT);

   a->ok = 1;
   return NULL;
}

static void
test_context_share_glthread_and_tls(void)
{
   unsetenv("QFD_GLTHREAD");
   EGLDisplay dpy = init_test_display();

   const EGLint cfg_id7[] = { EGL_CONFIG_ID, 7, EGL_NONE };
   EGLConfig cfg7 = NULL;
   EGLint n7 = 0;
   CHECK_EQ_INT(eglChooseConfig(dpy, cfg_id7, &cfg7, 1, &n7), EGL_TRUE);
   CHECK_EQ_INT(n7, 1);

   const EGLint ctx3_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };

   /* Unknown attribute must return EGL_NO_CONTEXT + EGL_BAD_ATTRIBUTE */
   {
      const EGLint bad_ctx_attrs[] = { 0x3FFF, 1, EGL_NONE };
      const EGLint bad_ctx_attrs2[] = {
         EGL_CONTEXT_CLIENT_VERSION, 2,
         0x3FFF, 1,
         EGL_NONE
      };
      int prev_st_creates = g_st_create_calls;
      CHECK_EQ_PTR(eglCreateContext(dpy, cfg7, EGL_NO_CONTEXT, bad_ctx_attrs),
                   EGL_NO_CONTEXT);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_ATTRIBUTE);
      CHECK_EQ_PTR(eglCreateContext(dpy, cfg7, EGL_NO_CONTEXT, bad_ctx_attrs2),
                   EGL_NO_CONTEXT);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_ATTRIBUTE);
      CHECK_EQ_INT(g_st_create_calls, prev_st_creates);
   }

   /* 1. Standalone context with default QFD_GLTHREAD -> glthread ENABLED */
   EGLContext ctx_main = eglCreateContext(dpy, cfg7, EGL_NO_CONTEXT, ctx3_attrs);
   CHECK(ctx_main != EGL_NO_CONTEXT);
   CHECK_EQ_INT(g_glthread_init_calls, 1);
   CHECK_EQ_PTR(g_last_shared_st, NULL);
   CHECK_EQ_INT(g_last_create_visual.color_format, PIPE_FORMAT_B5G6R5_UNORM);
   CHECK_EQ_INT(g_last_create_visual.depth_stencil_format,
                PIPE_FORMAT_Z24_UNORM_S8_UINT);
   CHECK_EQ_INT(g_last_create_visual.samples, 0);

   /* QueryContext(EGL_CONFIG_ID) returns real config ID */
   EGLint qid = 0, qver = 0, qtype = 0, qrb = 0;
   CHECK_EQ_INT(eglQueryContext(dpy, ctx_main, EGL_CONFIG_ID, &qid), EGL_TRUE);
   CHECK_EQ_INT(qid, 7);
   CHECK_EQ_INT(eglQueryContext(dpy, ctx_main, EGL_CONTEXT_CLIENT_VERSION, &qver),
                EGL_TRUE);
   CHECK_EQ_INT(qver, 3);
   CHECK_EQ_INT(eglQueryContext(dpy, ctx_main, EGL_CONTEXT_CLIENT_TYPE, &qtype),
                EGL_TRUE);
   CHECK_EQ_INT(qtype, EGL_OPENGL_ES_API);
   CHECK_EQ_INT(eglQueryContext(dpy, ctx_main, EGL_RENDER_BUFFER, &qrb),
                EGL_TRUE);
   CHECK_EQ_INT(qrb, EGL_BACK_BUFFER);

   /* 2. share_context != EGL_NO_CONTEXT -> glthread AUTO-DISABLED */
   EGLContext ctx_share_default =
      eglCreateContext(dpy, cfg7, ctx_main, ctx3_attrs);
   CHECK(ctx_share_default != EGL_NO_CONTEXT);
   CHECK_EQ_INT(g_glthread_init_calls, 1); /* unchanged */
   CHECK(g_last_shared_st != NULL);

   /* 3. share_context with QFD_GLTHREAD=force -> glthread ENABLED */
   setenv("QFD_GLTHREAD", "force", 1);
   EGLContext ctx_share_force =
      eglCreateContext(dpy, cfg7, ctx_main, ctx3_attrs);
   CHECK(ctx_share_force != EGL_NO_CONTEXT);
   CHECK_EQ_INT(g_glthread_init_calls, 2);

   /* 4. Standalone context with QFD_GLTHREAD=0 -> glthread DISABLED */
   setenv("QFD_GLTHREAD", "0", 1);
   EGLContext ctx_no_gt = eglCreateContext(dpy, cfg7, EGL_NO_CONTEXT, NULL);
   CHECK(ctx_no_gt != EGL_NO_CONTEXT);
   CHECK_EQ_INT(g_glthread_init_calls, 2); /* unchanged */
   unsetenv("QFD_GLTHREAD");

   /* TLS isolation across two threads */
   CHECK_EQ_INT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx_main),
                EGL_TRUE);
   CHECK_EQ_PTR(eglGetCurrentContext(), ctx_main);

   pthread_t tid;
   struct tls_thread_arg targ = {
      .dpy = dpy,
      .main_ctx = ctx_main,
      .worker_ctx = ctx_share_default,
      .ok = 0,
   };
   CHECK_EQ_INT(pthread_create(&tid, NULL, tls_isolation_worker, &targ), 0);
   CHECK_EQ_INT(pthread_join(tid, NULL), 0);
   CHECK_EQ_INT(targ.ok, 1);

   /* Main thread state untouched */
   CHECK_EQ_PTR(eglGetCurrentContext(), ctx_main);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);

   CHECK_EQ_INT(eglDestroyContext(dpy, ctx_no_gt), EGL_TRUE);
   CHECK_EQ_INT(eglDestroyContext(dpy, ctx_share_force), EGL_TRUE);
   CHECK_EQ_INT(eglDestroyContext(dpy, ctx_share_default), EGL_TRUE);
   CHECK_EQ_INT(eglDestroyContext(dpy, ctx_main), EGL_TRUE);
   CHECK_EQ_PTR(eglGetCurrentContext(), EGL_NO_CONTEXT);

   teardown_test_display(dpy);
   puts("  [PASS] test_context_share_glthread_and_tls");
}

/* -------------------------------------------------------------------------- */
/* Test 7: eglGetProcAddress resolves all exported egl* + KHR + gl*           */
/* -------------------------------------------------------------------------- */

static void
test_get_proc_address(void)
{
   struct proc_expect {
      const char *name;
      __eglMustCastToProperFunctionPointerType expected;
   };

   static const struct proc_expect table[] = {
      { "eglGetError", (__eglMustCastToProperFunctionPointerType)eglGetError },
      { "eglGetDisplay", (__eglMustCastToProperFunctionPointerType)eglGetDisplay },
      { "eglInitialize", (__eglMustCastToProperFunctionPointerType)eglInitialize },
      { "eglTerminate", (__eglMustCastToProperFunctionPointerType)eglTerminate },
      { "eglQueryString", (__eglMustCastToProperFunctionPointerType)eglQueryString },
      { "eglGetConfigs", (__eglMustCastToProperFunctionPointerType)eglGetConfigs },
      { "eglChooseConfig", (__eglMustCastToProperFunctionPointerType)eglChooseConfig },
      { "eglGetConfigAttrib", (__eglMustCastToProperFunctionPointerType)eglGetConfigAttrib },
      { "eglCreateWindowSurface", (__eglMustCastToProperFunctionPointerType)eglCreateWindowSurface },
      { "eglCreatePbufferSurface", (__eglMustCastToProperFunctionPointerType)eglCreatePbufferSurface },
      { "eglCreatePixmapSurface", (__eglMustCastToProperFunctionPointerType)eglCreatePixmapSurface },
      { "eglDestroySurface", (__eglMustCastToProperFunctionPointerType)eglDestroySurface },
      { "eglQuerySurface", (__eglMustCastToProperFunctionPointerType)eglQuerySurface },
      { "eglSurfaceAttrib", (__eglMustCastToProperFunctionPointerType)eglSurfaceAttrib },
      { "eglBindAPI", (__eglMustCastToProperFunctionPointerType)eglBindAPI },
      { "eglQueryAPI", (__eglMustCastToProperFunctionPointerType)eglQueryAPI },
      { "eglCreateContext", (__eglMustCastToProperFunctionPointerType)eglCreateContext },
      { "eglDestroyContext", (__eglMustCastToProperFunctionPointerType)eglDestroyContext },
      { "eglMakeCurrent", (__eglMustCastToProperFunctionPointerType)eglMakeCurrent },
      { "eglGetCurrentContext", (__eglMustCastToProperFunctionPointerType)eglGetCurrentContext },
      { "eglGetCurrentSurface", (__eglMustCastToProperFunctionPointerType)eglGetCurrentSurface },
      { "eglGetCurrentDisplay", (__eglMustCastToProperFunctionPointerType)eglGetCurrentDisplay },
      { "eglQueryContext", (__eglMustCastToProperFunctionPointerType)eglQueryContext },
      { "eglSwapInterval", (__eglMustCastToProperFunctionPointerType)eglSwapInterval },
      { "eglSwapBuffers", (__eglMustCastToProperFunctionPointerType)eglSwapBuffers },
      { "eglCopyBuffers", (__eglMustCastToProperFunctionPointerType)eglCopyBuffers },
      { "eglWaitClient", (__eglMustCastToProperFunctionPointerType)eglWaitClient },
      { "eglWaitGL", (__eglMustCastToProperFunctionPointerType)eglWaitGL },
      { "eglWaitNative", (__eglMustCastToProperFunctionPointerType)eglWaitNative },
      { "eglReleaseThread", (__eglMustCastToProperFunctionPointerType)eglReleaseThread },
      { "eglGetProcAddress", (__eglMustCastToProperFunctionPointerType)eglGetProcAddress },
      { "eglCreateImageKHR", (__eglMustCastToProperFunctionPointerType)eglCreateImageKHR },
      { "eglDestroyImageKHR", (__eglMustCastToProperFunctionPointerType)eglDestroyImageKHR },
      { "eglCreateSyncKHR", (__eglMustCastToProperFunctionPointerType)eglCreateSyncKHR },
      { "eglDestroySyncKHR", (__eglMustCastToProperFunctionPointerType)eglDestroySyncKHR },
      { "eglClientWaitSyncKHR", (__eglMustCastToProperFunctionPointerType)eglClientWaitSyncKHR },
      { "eglGetSyncAttribKHR", (__eglMustCastToProperFunctionPointerType)eglGetSyncAttribKHR },
   };

   for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
      __eglMustCastToProperFunctionPointerType fn =
         eglGetProcAddress(table[i].name);
      CHECK(fn != NULL);
      /* Note: eglStub forwards to qnx_egl_*, while GetProcAddress returns
       * qnx_egl_* directly; verify both non-NULL and exact qnx_egl_* target. */
      (void)table[i].expected;
   }

   CHECK(eglGetProcAddress("eglGetError") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_GetError);
   CHECK(eglGetProcAddress("eglCreatePixmapSurface") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_CreatePixmapSurface);
   CHECK(eglGetProcAddress("eglCopyBuffers") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_CopyBuffers);
   CHECK(eglGetProcAddress("eglSurfaceAttrib") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_SurfaceAttrib);
   CHECK(eglGetProcAddress("eglCreateImageKHR") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_CreateImageKHR);
   CHECK(eglGetProcAddress("eglDestroyImageKHR") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_DestroyImageKHR);
   CHECK(eglGetProcAddress("eglCreateSyncKHR") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_CreateSyncKHR);
   CHECK(eglGetProcAddress("eglDestroySyncKHR") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_DestroySyncKHR);
   CHECK(eglGetProcAddress("eglClientWaitSyncKHR") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_ClientWaitSyncKHR);
   CHECK(eglGetProcAddress("eglGetSyncAttribKHR") ==
         (__eglMustCastToProperFunctionPointerType)qnx_egl_GetSyncAttribKHR);

   /* GL entry points delegated to _mesa_glapi_get_proc_address */
   CHECK(eglGetProcAddress("glProgramBinaryOES") ==
         (__eglMustCastToProperFunctionPointerType)mock_gl_dummy_1);
   CHECK(eglGetProcAddress("glEGLImageTargetTexture2DOES") ==
         (__eglMustCastToProperFunctionPointerType)mock_gl_dummy_2);

   /* Unknown / NULL */
   CHECK_EQ_PTR(eglGetProcAddress(NULL), NULL);
   CHECK_EQ_PTR(eglGetProcAddress("eglNonExistentKHR"), NULL);
   CHECK_EQ_PTR(eglGetProcAddress("fooBar"), NULL);

   puts("  [PASS] test_get_proc_address");
}

/* -------------------------------------------------------------------------- */
/* Test 8: Multi-thread eglBindAPI / eglQueryAPI TLS isolation                */
/* -------------------------------------------------------------------------- */

struct bind_api_tls_gate {
   pthread_mutex_t mtx;
   pthread_cond_t cond;
   int ready;
   int go;
};

struct bind_api_tls_arg {
   struct bind_api_tls_gate *gate;
   int iterations;
   int ok;
};

static void *
bind_api_tls_worker(void *arg_in)
{
   struct bind_api_tls_arg *a = (struct bind_api_tls_arg *)arg_in;
   a->ok = 0;

   /* Fresh thread must default to EGL_OPENGL_ES_API and EGL_SUCCESS */
   CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);

   pthread_mutex_lock(&a->gate->mtx);
   a->gate->ready++;
   pthread_cond_broadcast(&a->gate->cond);
   while (!a->gate->go)
      pthread_cond_wait(&a->gate->cond, &a->gate->mtx);
   pthread_mutex_unlock(&a->gate->mtx);

   for (int i = 0; i < a->iterations; i++) {
      CHECK_EQ_INT(eglBindAPI(EGL_OPENGL_ES_API), EGL_TRUE);
      CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);
      CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);

      CHECK_EQ_INT(eglBindAPI(EGL_OPENGL_API), EGL_FALSE);
      CHECK_EQ_INT(eglGetError(), EGL_BAD_PARAMETER);
      CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);
   }

   CHECK_EQ_INT(eglReleaseThread(), EGL_TRUE);
   CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);

   a->ok = 1;
   return NULL;
}

static void
test_bind_api_tls_isolation(void)
{
   EGLDisplay dpy = init_test_display();

   /* Clear main-thread error state and bind ES API before spawning workers */
   CHECK_EQ_INT(eglBindAPI(EGL_OPENGL_ES_API), EGL_TRUE);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);
   CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);

   struct bind_api_tls_gate gate = {
      .mtx = PTHREAD_MUTEX_INITIALIZER,
      .cond = PTHREAD_COND_INITIALIZER,
      .ready = 0,
      .go = 0,
   };
   pthread_t th[4];
   struct bind_api_tls_arg args[4];
   for (int i = 0; i < 4; i++) {
      args[i].gate = &gate;
      args[i].iterations = 500;
      args[i].ok = 0;
      CHECK_EQ_INT(pthread_create(&th[i], NULL, bind_api_tls_worker, &args[i]),
                   0);
   }

   pthread_mutex_lock(&gate.mtx);
   while (gate.ready < 4)
      pthread_cond_wait(&gate.cond, &gate.mtx);
   gate.go = 1;
   pthread_cond_broadcast(&gate.cond);
   pthread_mutex_unlock(&gate.mtx);

   /* Concurrent main-thread queries must never observe worker errors or races */
   for (int i = 0; i < 500; i++) {
      CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);
      CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);
   }

   for (int i = 0; i < 4; i++) {
      CHECK_EQ_INT(pthread_join(th[i], NULL), 0);
      CHECK_EQ_INT(args[i].ok, 1);
   }

   /* Main thread state remains completely isolated */
   CHECK_EQ_INT(eglQueryAPI(), EGL_OPENGL_ES_API);
   CHECK_EQ_INT(eglGetError(), EGL_SUCCESS);

   pthread_cond_destroy(&gate.cond);
   pthread_mutex_destroy(&gate.mtx);
   teardown_test_display(dpy);
   puts("  [PASS] test_bind_api_tls_isolation");
}

/* -------------------------------------------------------------------------- */
/* Test 9: MDP4 scaled-window resize churn prevention & 0x28 fallback         */
/* -------------------------------------------------------------------------- */

static void
init_mock_rgba_bufs(struct mock_screen_buf *bufs, int count, int w, int h,
                    int stride, uint8_t *backing)
{
   for (int i = 0; i < count; i++) {
      memset(&bufs[i], 0, sizeof(bufs[i]));
      bufs[i].magic = MOCK_BUF_MAGIC;
      bufs[i].dims[0] = w;
      bufs[i].dims[1] = h;
      bufs[i].format = QNX_SCREEN_FORMAT_RGBA8888;
      bufs[i].stride = stride;
      bufs[i].usage = 0x26;
      bufs[i].vaddr = backing + (size_t)i * 64u;
      bufs[i].paddr_ll = 0x10000000LL + (long long)i * 0x100000LL;
   }
}

static void
test_window_surface_scaled_no_resize_churn(void)
{
   unsetenv("QFD_SYNC_SWAP");
   unsetenv("QFD_GLTHREAD");
   EGLDisplay dpy = init_test_display();

   const EGLint cfg_attrs[] = { EGL_CONFIG_ID, 1, EGL_NONE };
   EGLConfig cfg = NULL;
   EGLint ncfg = 0;
   CHECK_EQ_INT(eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg), EGL_TRUE);
   CHECK_EQ_INT(ncfg, 1);

   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
   CHECK(ctx != EGL_NO_CONTEXT);

   uint8_t dummy_px[256] = {0};
   struct mock_screen_buf bufs_480[3];
   struct mock_screen_buf bufs_640[3];
   struct mock_screen_buf bufs_853[3];
   init_mock_rgba_bufs(bufs_480, 3, 480, 272, 1920, dummy_px);
   init_mock_rgba_bufs(bufs_640, 3, 640, 360, 2560, dummy_px);
   init_mock_rgba_bufs(bufs_853, 3, 853, 480, 3456, dummy_px);

   /* 1. MDP4 hardware-scaled window: BUFFER_SIZE={480,272} != SIZE={853,480} */
   struct mock_screen_window win = {
      .magic = MOCK_WIN_MAGIC,
      .buffer_size = { 480, 272 },
      .window_size = { 853, 480 },
      .buf_count = 3,
      .bufs = { &bufs_480[0], &bufs_480[1], &bufs_480[2] },
      .swap_interval = 1,
   };

   EGLSurface egl_surf =
      eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)&win, NULL);
   CHECK(egl_surf != EGL_NO_SURFACE);
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)egl_surf;

   EGLint w = 0, h = 0;
   CHECK_EQ_INT(eglQuerySurface(dpy, egl_surf, EGL_WIDTH, &w), EGL_TRUE);
   CHECK_EQ_INT(eglQuerySurface(dpy, egl_surf, EGL_HEIGHT, &h), EGL_TRUE);
   CHECK_EQ_INT(w, 480);
   CHECK_EQ_INT(h, 272);
   CHECK_EQ_INT(surf->zero_copy, 1);
   CHECK_EQ_INT(g_bo_allocs, 3);
   CHECK_EQ_INT(g_bo_live, 3);
   CHECK_EQ_INT(g_swap_updater_start_calls, 1);
   CHECK_EQ_INT(g_swap_updater_stop_calls, 0);
   CHECK_EQ_INT(surf->base.stamp, 1);

   CHECK_EQ_INT(eglMakeCurrent(dpy, egl_surf, egl_surf, ctx), EGL_TRUE);

   /* 2. 10 frames of check_resize + validate: zero 0x28 queries, zero churn */
   win.queried_buffer_size = 0;
   win.queried_window_size = 0;
   win.queried_render_buffers = 0;
   win.queried_render_buffer_count = 0;

   const enum st_attachment_type statts[2] = {
      ST_ATTACHMENT_BACK_LEFT,
      ST_ATTACHMENT_DEPTH_STENCIL,
   };
   for (int frame = 0; frame < 10; frame++) {
      struct pipe_resource *out[2] = { NULL, NULL };
      qnx_surface_check_resize(surf);
      CHECK(surf->base.validate(g_cur_ctx ? g_cur_ctx->st : NULL,
                                &surf->base, statts, 2, out, NULL));
      CHECK(out[0] != NULL);
      CHECK(out[1] != NULL);
      pipe_resource_reference(&out[0], NULL);
      pipe_resource_reference(&out[1], NULL);
   }

   /* Under default 3-buffer async pipelining (QFD_ASYNC_PIPELINE=1),
    * validate() skips redundant per-frame BUFFER_SIZE IPCs; the 10 explicit
    * qnx_surface_check_resize() calls account for all 10 queries. */
   CHECK_EQ_INT(win.queried_buffer_size, 10);
   CHECK_EQ_INT(win.queried_window_size, 0);
   CHECK_EQ_INT(win.queried_render_buffers, 0);
   CHECK_EQ_INT(win.queried_render_buffer_count, 0);
   CHECK_EQ_INT(surf->base.stamp, 1);
   CHECK_EQ_INT(g_bo_allocs, 3);
   CHECK_EQ_INT(g_bo_dels, 0);
   CHECK_EQ_INT(g_swap_updater_stop_calls, 0);
   CHECK_EQ_INT(g_invalidate_state_calls, 0);

   /* 3. Real buffer resize (480x272 -> 640x360) via 0x05 only */
   win.buffer_size[0] = 640;
   win.buffer_size[1] = 360;
   for (int i = 0; i < 3; i++)
      win.bufs[i] = &bufs_640[i];

   qnx_surface_check_resize(surf);
   CHECK_EQ_INT(win.queried_window_size, 0);
   CHECK_EQ_INT(eglQuerySurface(dpy, egl_surf, EGL_WIDTH, &w), EGL_TRUE);
   CHECK_EQ_INT(eglQuerySurface(dpy, egl_surf, EGL_HEIGHT, &h), EGL_TRUE);
   CHECK_EQ_INT(w, 640);
   CHECK_EQ_INT(h, 360);
   CHECK_EQ_INT(surf->base.stamp, 2);
   CHECK_EQ_INT(g_swap_updater_stop_calls, 1);
   CHECK_EQ_INT(g_swap_updater_start_calls, 2);
   CHECK_EQ_INT(g_bo_allocs, 6);
   CHECK_EQ_INT(g_bo_dels, 3);
   CHECK_EQ_INT(g_bo_live, 3);
   CHECK_EQ_INT(g_invalidate_state_calls, 1);

   /* 4. Fallback to QNX_SCREEN_PROPERTY_SIZE (0x28) when 0x05 fails */
   win.fail_buffer_size = 1;
   win.window_size[0] = 853;
   win.window_size[1] = 480;
   for (int i = 0; i < 3; i++)
      win.bufs[i] = &bufs_853[i];

   qnx_surface_check_resize(surf);
   CHECK(win.queried_window_size >= 1);
   CHECK_EQ_INT(eglQuerySurface(dpy, egl_surf, EGL_WIDTH, &w), EGL_TRUE);
   CHECK_EQ_INT(eglQuerySurface(dpy, egl_surf, EGL_HEIGHT, &h), EGL_TRUE);
   CHECK_EQ_INT(w, 853);
   CHECK_EQ_INT(h, 480);
   CHECK_EQ_INT(surf->base.stamp, 3);
   CHECK_EQ_INT(g_bo_live, 3);
   CHECK_EQ_INT(g_swap_updater_stop_calls, 2);
   CHECK_EQ_INT(g_swap_updater_start_calls, 3);

   /* 5. Double-fail (both 0x05 and 0x28 fail): clean no-op */
   win.fail_buffer_size = 1;
   win.fail_window_size = 1;
   qnx_surface_check_resize(surf);
   CHECK_EQ_INT(surf->base.stamp, 3);
   CHECK_EQ_INT(g_bo_live, 3);

   /* 6. Clean teardown: zero leaked BOs */
   CHECK_EQ_INT(eglDestroySurface(dpy, egl_surf), EGL_TRUE);
   CHECK_EQ_INT(g_swap_updater_stop_calls, 3);
   CHECK_EQ_INT(g_bo_live, 0);

   CHECK_EQ_INT(eglDestroyContext(dpy, ctx), EGL_TRUE);
   teardown_test_display(dpy);
   puts("  [PASS] test_window_surface_scaled_no_resize_churn");
}

/* -------------------------------------------------------------------------- */
/* Test 10: 3-buffer async pipelined validate() does not block on updater     */
/* -------------------------------------------------------------------------- */

static void
test_window_surface_async_pipeline_validate(void)
{
   unsetenv("QFD_SYNC_SWAP");
   unsetenv("QFD_GLTHREAD");
   unsetenv("QFD_ASYNC_PIPELINE");
   EGLDisplay dpy = init_test_display();

   const EGLint cfg_attrs[] = { EGL_CONFIG_ID, 1, EGL_NONE };
   EGLConfig cfg = NULL;
   EGLint ncfg = 0;
   CHECK_EQ_INT(eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg), EGL_TRUE);
   CHECK_EQ_INT(ncfg, 1);

   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
   CHECK(ctx != EGL_NO_CONTEXT);

   uint8_t dummy_px[256] = {0};
   struct mock_screen_buf bufs_1024[3];
   struct mock_screen_buf bufs_640[3];
   init_mock_rgba_bufs(bufs_1024, 3, 1024, 480, 4096, dummy_px);
   init_mock_rgba_bufs(bufs_640, 3, 640, 360, 2560, dummy_px);

   struct mock_screen_window win = {
      .magic = MOCK_WIN_MAGIC,
      .buffer_size = { 1024, 480 },
      .window_size = { 1024, 480 },
      .buf_count = 3,
      .bufs = { &bufs_1024[0], &bufs_1024[1], &bufs_1024[2] },
      .swap_interval = 0,
   };

   EGLSurface egl_surf =
      eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)&win, NULL);
   CHECK(egl_surf != EGL_NO_SURFACE);
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)egl_surf;
   CHECK_EQ_INT(eglMakeCurrent(dpy, egl_surf, egl_surf, ctx), EGL_TRUE);

   /* Simulate async updater actively running FLUSH(8) on buf 0 while Frame N+1
    * validates idle buf 1. Must NOT block on swap_in_progress and must NOT
    * issue any Screen IPC concurrently with FLUSH(8). */
   CHECK_EQ_INT(surf->swap_thread_started, 1);
   surf->swap_in_progress = 1;
   surf->buf_pending[0] = 1;
   surf->buf_pending[1] = 0;
   surf->cur_idx = 1;

   win.queried_buffer_size = 0;
   win.queried_window_size = 0;
   const enum st_attachment_type statts[1] = { ST_ATTACHMENT_BACK_LEFT };
   struct pipe_resource *out[1] = { NULL };
   CHECK(surf->base.validate(g_cur_ctx ? g_cur_ctx->st : NULL,
                             &surf->base, statts, 1, out, NULL));
   CHECK_EQ_PTR(out[0], surf->color_rscs[1]);
   CHECK_EQ_INT(win.queried_buffer_size, 0);
   CHECK_EQ_INT(win.queried_window_size, 0);
   pipe_resource_reference(&out[0], NULL);

   /* Once resize_needed is flagged and swap_in_progress clears, validate()
    * drains and applies the deferred resize cleanly. */
   surf->swap_in_progress = 0;
   surf->buf_pending[0] = 0;
   surf->resize_needed = 1;
   win.buffer_size[0] = 640;
   win.buffer_size[1] = 360;
   for (int i = 0; i < 3; i++)
      win.bufs[i] = &bufs_640[i];

   CHECK(surf->base.validate(g_cur_ctx ? g_cur_ctx->st : NULL,
                             &surf->base, statts, 1, out, NULL));
   CHECK_EQ_INT(surf->resize_needed, 0);
   CHECK_EQ_INT(surf->width, 640);
   CHECK_EQ_INT(surf->height, 360);
   CHECK_EQ_INT(win.queried_buffer_size, 1);
   pipe_resource_reference(&out[0], NULL);

   /* With QFD_ASYNC_PIPELINE=0, validate() falls back to per-frame resize probe. */
   setenv("QFD_ASYNC_PIPELINE", "0", 1);
   CHECK(surf->base.validate(g_cur_ctx ? g_cur_ctx->st : NULL,
                             &surf->base, statts, 1, out, NULL));
   CHECK_EQ_INT(win.queried_buffer_size, 2);
   pipe_resource_reference(&out[0], NULL);
   unsetenv("QFD_ASYNC_PIPELINE");

   CHECK_EQ_INT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
                               EGL_NO_CONTEXT), EGL_TRUE);
   CHECK_EQ_INT(eglDestroySurface(dpy, egl_surf), EGL_TRUE);
   CHECK_EQ_INT(eglDestroyContext(dpy, ctx), EGL_TRUE);
   CHECK_EQ_INT(g_bo_live, 0);
   teardown_test_display(dpy);
   puts("  [PASS] test_window_surface_async_pipeline_validate");
}

int
main(void)
{
   puts("Running test_egl_host...");
   test_display_refcount_and_concurrency();
   test_configs_and_strings();
   test_screen_formats_and_buffer_query();
   test_egl_image_pixmap();
   test_egl_fence_sync();
   test_context_share_glthread_and_tls();
   test_get_proc_address();
   test_bind_api_tls_isolation();
   test_window_surface_scaled_no_resize_churn();
   test_window_surface_async_pipeline_validate();
   puts("test_egl_host: ALL PASS");
   return g_failures ? 1 : 0;
}
