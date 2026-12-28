/* Gallium-side screen glue for the QNX EGL shim: libscreen dlopen/loading,
 * 1x retry IPC helpers, generalized Screen buffer introspection and import
 * (RGB + 2-plane NV12), pipe_frontend_screen callbacks, and visual setup. */
#include "qnx_egl_internal.h"

static int
retry_get_buf_iv(const struct qnx_screen_fns *fns, qnx_screen_buffer_t buf,
                 int pname, int *param)
{
   if (!fns || !fns->get_buffer_iv)
      return -1;
   int rc = fns->get_buffer_iv(buf, pname, param);
   if (rc != 0) {
      usleep(1000);
      rc = fns->get_buffer_iv(buf, pname, param);
   }
   return rc;
}

static int
retry_get_buf_pv(const struct qnx_screen_fns *fns, qnx_screen_buffer_t buf,
                 int pname, void **param)
{
   if (!fns || !fns->get_buffer_pv)
      return -1;
   int rc = fns->get_buffer_pv(buf, pname, param);
   if (rc != 0) {
      usleep(1000);
      rc = fns->get_buffer_pv(buf, pname, param);
   }
   return rc;
}

static int
retry_get_buf_llv(const struct qnx_screen_fns *fns, qnx_screen_buffer_t buf,
                  int pname, long long *param)
{
   if (!fns || !fns->get_buffer_llv)
      return -1;
   int rc = fns->get_buffer_llv(buf, pname, param);
   if (rc != 0) {
      usleep(1000);
      rc = fns->get_buffer_llv(buf, pname, param);
   }
   return rc;
}

QNX_EGL_HIDDEN int
qnx_screen_retry_get_window_iv(const struct qnx_screen_fns *fns,
                               qnx_screen_window_t win, int pname, int *param)
{
   if (!fns || !fns->get_window_iv)
      return -1;
   int rc = fns->get_window_iv(win, pname, param);
   if (rc != 0) {
      usleep(1000);
      rc = fns->get_window_iv(win, pname, param);
   }
   return rc;
}

QNX_EGL_HIDDEN int
qnx_screen_retry_get_window_pv(const struct qnx_screen_fns *fns,
                               qnx_screen_window_t win, int pname,
                               void **param)
{
   if (!fns || !fns->get_window_pv)
      return -1;
   int rc = fns->get_window_pv(win, pname, param);
   if (rc != 0) {
      usleep(1000);
      rc = fns->get_window_pv(win, pname, param);
   }
   return rc;
}

QNX_EGL_HIDDEN int
qnx_screen_retry_get_pixmap_pv(const struct qnx_screen_fns *fns, void *pix,
                               int pname, void **param)
{
   if (!fns || !fns->get_pixmap_pv)
      return -1;
   int rc = fns->get_pixmap_pv(pix, pname, param);
   if (rc != 0) {
      usleep(1000);
      rc = fns->get_pixmap_pv(pix, pname, param);
   }
   return rc;
}

QNX_EGL_HIDDEN int
qnx_screen_retry_get_pixmap_iv(const struct qnx_screen_fns *fns, void *pix,
                               int pname, int *param)
{
   if (!fns || !fns->get_pixmap_iv)
      return -1;
   int rc = fns->get_pixmap_iv(pix, pname, param);
   if (rc != 0) {
      usleep(1000);
      rc = fns->get_pixmap_iv(pix, pname, param);
   }
   return rc;
}

QNX_EGL_HIDDEN int
qnx_screen_retry_ref_pixmap(const struct qnx_screen_fns *fns, void *pix)
{
   if (!fns || !fns->ref_pixmap)
      return 0;
   int rc = fns->ref_pixmap(pix);
   if (rc != 0) {
      usleep(1000);
      rc = fns->ref_pixmap(pix);
   }
   return rc;
}

QNX_EGL_HIDDEN int
qnx_screen_init(struct qnx_screen_fns *fns)
{
   static const char *const paths[] = {
      "/proc/boot/libscreen.so.1",
      "libscreen.so.1",
      "libscreen.so"
   };

   if (!fns)
      return -1;

   if (fns->lib)
      return 0;

#ifdef QFD_HOST_TEST
   if (fns->get_buffer_iv != NULL) {
      fns->lib = (void *)(uintptr_t)1;
      fns->owns_lib = 0;
      return 0;
   }
#endif

   for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
      fns->lib = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
      if (fns->lib)
         break;
   }
   if (!fns->lib)
      return -1;

   fns->owns_lib = 1;
   fns->get_window_iv =
      (qnx_screen_get_window_iv_fn)dlsym(fns->lib,
                                         "screen_get_window_property_iv");
   fns->set_window_iv =
      (qnx_screen_set_window_iv_fn)dlsym(fns->lib,
                                         "screen_set_window_property_iv");
   fns->get_window_pv =
      (qnx_screen_get_window_pv_fn)dlsym(fns->lib,
                                         "screen_get_window_property_pv");
   fns->get_buffer_iv =
      (qnx_screen_get_buffer_iv_fn)dlsym(fns->lib,
                                         "screen_get_buffer_property_iv");
   fns->get_buffer_pv =
      (qnx_screen_get_buffer_pv_fn)dlsym(fns->lib,
                                         "screen_get_buffer_property_pv");
   fns->get_buffer_llv =
      (qnx_screen_get_buffer_llv_fn)dlsym(fns->lib,
                                          "screen_get_buffer_property_llv");
   fns->post_window =
      (qnx_screen_post_window_fn)dlsym(fns->lib, "screen_post_window");

   if (!fns->get_window_iv || !fns->get_window_pv ||
       !fns->get_buffer_iv || !fns->get_buffer_pv ||
       !fns->get_buffer_llv || !fns->post_window) {
      dlclose(fns->lib);
      memset(fns, 0, sizeof(*fns));
      return -1;
   }

   /* Pixmap entry points are optional during initialization so minimal
    * window-only environments continue to initialize cleanly. */
   fns->ref_pixmap =
      (int (*)(void *))dlsym(fns->lib, "screen_ref_pixmap");
   fns->unref_pixmap =
      (int (*)(void *))dlsym(fns->lib, "screen_unref_pixmap");
   fns->get_pixmap_pv =
      (int (*)(void *, int, void **))dlsym(fns->lib,
                                           "screen_get_pixmap_property_pv");
   fns->get_pixmap_iv =
      (int (*)(void *, int, int *))dlsym(fns->lib,
                                         "screen_get_pixmap_property_iv");
   return 0;
}

QNX_EGL_HIDDEN int
qnx_load_screen_fns(struct qnx_screen_fns *fns)
{
   return qnx_screen_init(fns);
}

QNX_EGL_HIDDEN enum pipe_format
qnx_screen_format_to_pipe(int screen_fmt)
{
   switch (screen_fmt) {
   case QNX_SCREEN_FORMAT_RGBA8888:
      return PIPE_FORMAT_B8G8R8A8_UNORM;
   case QNX_SCREEN_FORMAT_RGBX8888:
      return PIPE_FORMAT_B8G8R8X8_UNORM;
   case QNX_SCREEN_FORMAT_RGB565:
      return PIPE_FORMAT_B5G6R5_UNORM;
   case QNX_SCREEN_FORMAT_RGBA5551:
      return PIPE_FORMAT_B5G5R5A1_UNORM;
   case QNX_SCREEN_FORMAT_RGBX5551:
      return PIPE_FORMAT_B5G5R5X1_UNORM;
   case QNX_SCREEN_FORMAT_NV12:
      return PIPE_FORMAT_NV12;
   case QNX_SCREEN_FORMAT_RGB888:
   default:
      return PIPE_FORMAT_NONE;
   }
}

QNX_EGL_HIDDEN int
qnx_query_screen_buffer(const struct qnx_screen_fns *fns, void *screen_buf,
                        struct qnx_screen_buf_info *out)
{
   long long paddr = 0;

   if (!fns || !screen_buf || !out)
      return -1;

   memset(out, 0, sizeof(*out));

   /* Do NOT query QNX_SCREEN_PROPERTY_SIZE (0x28) on screen_buffer_t;
    * 0x28 is a window/pixmap property. Buffer dimensions live at 0x05. */
   if (retry_get_buf_iv(fns, screen_buf, QNX_SCREEN_PROPERTY_FORMAT,
                        &out->screen_format) != 0 ||
       retry_get_buf_iv(fns, screen_buf, QNX_SCREEN_PROPERTY_STRIDE,
                        &out->stride) != 0 ||
       retry_get_buf_iv(fns, screen_buf, QNX_SCREEN_PROPERTY_BUFFER_SIZE,
                        out->dims) != 0 ||
       retry_get_buf_pv(fns, screen_buf, QNX_SCREEN_PROPERTY_POINTER,
                        &out->vaddr) != 0) {
      return -1;
   }

   /* USAGE and PHYSICAL_ADDRESS are best-effort; paddr_lo == 0 is valid
    * because qnx_bo_from_external maps by virtual address when paddr == 0. */
   if (retry_get_buf_iv(fns, screen_buf, QNX_SCREEN_PROPERTY_USAGE,
                        &out->usage) != 0) {
      out->usage = 0;
   }
   if (fns->get_buffer_llv &&
       retry_get_buf_llv(fns, screen_buf, QNX_SCREEN_PROPERTY_PHYSICAL_ADDRESS,
                         &paddr) == 0) {
      out->paddr_lo = (uint32_t)(uint64_t)paddr;
   }

   if (out->dims[0] <= 0 || out->dims[1] <= 0 || out->stride <= 0 ||
       !out->vaddr) {
      return -1;
   }

   if (out->screen_format == QNX_SCREEN_FORMAT_NV12) {
      if (out->dims[1] < 2)
         return -1;
      if (retry_get_buf_iv(fns, screen_buf, QNX_SCREEN_PROPERTY_PLANAR_OFFSETS,
                           out->planar_offsets) != 0) {
         return -1;
      }
      if (out->planar_offsets[0] < 0 ||
          out->planar_offsets[1] <= out->planar_offsets[0]) {
         return -1;
      }
      if ((out->usage & ~0x00000fff) != 0) {
         static int warned_nv12_usage = 0;
         if (__atomic_exchange_n(&warned_nv12_usage, 1, __ATOMIC_RELAXED) == 0) {
            fprintf(stderr,
                    "qnx_egl: warning: NV12 buffer usage=0x%x has non-standard/tiling bits\n",
                    (unsigned)out->usage);
         }
      }
      uint64_t uv_aligned_h = ((uint64_t)(unsigned)(out->dims[1] / 2) + 31u) & ~31u;
      uint64_t total = (uint64_t)(unsigned)out->planar_offsets[1] +
                       (uint64_t)(unsigned)out->stride * uv_aligned_h;
      if (total == 0 || total > (uint64_t)INT32_MAX)
         return -1;
      out->size = (int)total;
   } else {
      uint64_t aligned_h = ((uint64_t)(unsigned)out->dims[1] + 31u) & ~31u;
      uint64_t total = (uint64_t)(unsigned)out->stride * aligned_h;
      if (total == 0 || total > (uint64_t)INT32_MAX)
         return -1;
      out->size = (int)total;
   }

   return 0;
}

QNX_EGL_HIDDEN struct pipe_resource *
qnx_import_screen_buf_plane(struct pipe_screen *pscreen,
                            struct fd_bo **shared_bo,
                            const struct qnx_screen_buf_info *info,
                            enum pipe_format fmt,
                            unsigned width, unsigned height,
                            unsigned stride, unsigned offset,
                            unsigned bind, uint32_t smmu_flags)
{
   struct fd_screen *fscreen;
   struct pipe_resource templ;
   struct winsys_handle whandle;
   struct pipe_resource *rsc;
   bool created_bo = false;

   if (!pscreen || !pscreen->resource_from_handle || !shared_bo || !info ||
       fmt == PIPE_FORMAT_NONE || width == 0 || height == 0 || stride == 0 ||
       info->size <= 0 || !info->vaddr) {
      return NULL;
   }

   fscreen = fd_screen(pscreen);
   if (!*shared_bo) {
      *shared_bo = qnx_bo_from_external(fscreen->dev, info->vaddr,
                                        info->paddr_lo, (uint32_t)info->size,
                                        smmu_flags);
      if (!*shared_bo)
         return NULL;
      created_bo = true;
   }

   memset(&templ, 0, sizeof(templ));
   templ.target = PIPE_TEXTURE_2D;
   templ.format = fmt;
   templ.width0 = width;
   templ.height0 = height;
   templ.depth0 = 1;
   templ.array_size = 1;
   templ.nr_samples = 1;
   templ.nr_storage_samples = 1;
   templ.usage = PIPE_USAGE_DEFAULT;
   templ.bind = bind;

   memset(&whandle, 0, sizeof(whandle));
   whandle.type = WINSYS_HANDLE_TYPE_KMS;
   whandle.handle = fd_bo_handle(*shared_bo);
   whandle.stride = stride;
   whandle.offset = offset;
   whandle.format = fmt;
   whandle.modifier = DRM_FORMAT_MOD_LINEAR;

   /* resource_from_handle() takes its own reference on the underlying fd_bo via
    * fd_screen_bo_from_handle(), so we must NOT take an extra fd_bo_ref()
    * here; caller drops the initial *shared_bo reference once all planes are
    * imported. */
   rsc = pscreen->resource_from_handle(pscreen, &templ, &whandle,
                                       PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
   if (!rsc && created_bo) {
      fd_bo_del(*shared_bo);
      *shared_bo = NULL;
   }
   return rsc;
}

QNX_EGL_HIDDEN struct pipe_resource *
qnx_import_screen_buf(struct pipe_screen *pscreen,
                      const struct qnx_screen_buf_info *info,
                      enum pipe_format fmt, unsigned bind, uint32_t smmu_flags)
{
   struct fd_bo *bo = NULL;
   struct pipe_resource *rsc;

   if (!info)
      return NULL;

   rsc = qnx_import_screen_buf_plane(pscreen, &bo, info, fmt,
                                     (unsigned)info->dims[0],
                                     (unsigned)info->dims[1],
                                     (unsigned)info->stride,
                                     0u, bind, smmu_flags);
   if (bo)
      fd_bo_del(bo);
   return rsc;
}

QNX_EGL_HIDDEN int
qnx_fscreen_get_param(struct pipe_frontend_screen *fscreen,
                      enum st_manager_param param)
{
   (void)fscreen;
   (void)param;
   return 0;
}

QNX_EGL_HIDDEN void
qnx_fscreen_set_background_context(struct st_context *st,
                                   struct util_queue_monitoring *queue_info)
{
   (void)st;
   (void)queue_info;
}

QNX_EGL_HIDDEN struct pipe_resource *
qnx_create_linear_color(struct pipe_screen *pscreen, unsigned width,
                        unsigned height, enum pipe_format fmt)
{
   struct pipe_resource templ = {0};

   templ.target = PIPE_TEXTURE_2D;
   templ.format = fmt;
   templ.width0 = width;
   templ.height0 = height;
   templ.depth0 = 1;
   templ.array_size = 1;
   templ.nr_samples = 1;
   templ.nr_storage_samples = 1;
   templ.usage = PIPE_USAGE_DEFAULT;
   templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                PIPE_BIND_LINEAR;
   return pscreen->resource_create(pscreen, &templ);
}

QNX_EGL_HIDDEN void
qnx_init_visual_for_config(struct st_visual *v, const struct qnx_egl_config *cfg)
{
   memset(v, 0, sizeof(*v));
   v->buffer_mask = ST_ATTACHMENT_BACK_LEFT_MASK;
   v->color_format = cfg ? cfg->color_format : PIPE_FORMAT_B8G8R8A8_UNORM;
   if (cfg && cfg->depth_format != PIPE_FORMAT_NONE) {
      v->buffer_mask |= ST_ATTACHMENT_DEPTH_STENCIL_MASK;
      v->depth_stencil_format = cfg->depth_format;
   } else if (!cfg) {
      v->buffer_mask |= ST_ATTACHMENT_DEPTH_STENCIL_MASK;
      v->depth_stencil_format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
   } else {
      v->depth_stencil_format = PIPE_FORMAT_NONE;
   }
   v->samples = cfg ? (unsigned)cfg->samples : 0u;
}

QNX_EGL_HIDDEN void
qnx_init_default_visual(struct st_visual *v)
{
   qnx_init_visual_for_config(v, NULL);
}
