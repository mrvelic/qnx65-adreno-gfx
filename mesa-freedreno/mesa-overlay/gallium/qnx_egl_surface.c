/* Surface lifecycle for the QNX EGL shim: window/pbuffer creation over QNX
 * Screen buffers, zero-copy import into Gallium, destroy/query, and the
 * st_frontend_drawable callbacks. */
#include "qnx_egl_internal.h"

static bool
qnx_surface_flush_front(struct st_context *st,
                        struct pipe_frontend_drawable *drawable,
                        enum st_attachment_type statt)
{
   (void)st;
   (void)drawable;
   (void)statt;
   return true;
}

static struct pipe_resource *
qnx_import_screen_buf(struct pipe_screen *pscreen, unsigned width,
                      unsigned height, enum pipe_format fmt,
                      void *vaddr, uint32_t paddr_lo, uint32_t size,
                      uint32_t stride)
{
   struct fd_screen *fscreen = fd_screen(pscreen);
   struct fd_bo *bo;
   struct pipe_resource templ = {0};
   struct winsys_handle whandle = {0};
   struct pipe_resource *rsc;

   bo = qnx_bo_from_external(fscreen->dev, vaddr, paddr_lo, size,
                             QNX_GSL_SMMU_FLAGS_SCREEN);
   if (!bo)
      return NULL;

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

   whandle.type = WINSYS_HANDLE_TYPE_KMS;
   whandle.handle = fd_bo_handle(bo);
   whandle.stride = stride;
   whandle.offset = 0;
   whandle.format = fmt;
   whandle.modifier = DRM_FORMAT_MOD_LINEAR;

   rsc = pscreen->resource_from_handle(pscreen, &templ, &whandle,
                                       PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
   /* resource_from_handle took its own ref on bo; drop our temporary ref. */
   fd_bo_del(bo);
   return rsc;
}

static bool
qnx_surface_validate(struct st_context *st,
                     struct pipe_frontend_drawable *fdrawable,
                     const enum st_attachment_type *statts,
                     unsigned count,
                     struct pipe_resource **out,
                     struct pipe_resource **resolve)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)fdrawable;
   struct pipe_screen *pscreen = fdrawable->fscreen->screen;

   (void)st;
   if (resolve)
      *resolve = NULL;

   for (unsigned i = 0; i < count; i++) {
      struct pipe_resource *rsc = NULL;

      switch (statts[i]) {
      case ST_ATTACHMENT_FRONT_LEFT:
      case ST_ATTACHMENT_BACK_LEFT: {
         unsigned idx = surf->cur_idx;
         if (idx >= surf->buf_count)
            idx = 0;
         if (!surf->color_rscs[idx]) {
            surf->color_rscs[idx] =
               qnx_create_linear_color(pscreen, surf->width, surf->height,
                                       surf->visual.color_format);
            if (!surf->color_rscs[idx])
               return false;
         }
         rsc = surf->color_rscs[idx];
         break;
      }
      case ST_ATTACHMENT_DEPTH_STENCIL:
         if (!surf->depth_rsc) {
            struct pipe_resource templ = {0};
            templ.target = PIPE_TEXTURE_2D;
            templ.format = surf->visual.depth_stencil_format;
            templ.width0 = surf->width;
            templ.height0 = surf->height;
            templ.depth0 = 1;
            templ.array_size = 1;
            templ.nr_samples = 1;
            templ.nr_storage_samples = 1;
            templ.usage = PIPE_USAGE_DEFAULT;
            templ.bind = PIPE_BIND_DEPTH_STENCIL;
            surf->depth_rsc = pscreen->resource_create(pscreen, &templ);
            if (!surf->depth_rsc)
               return false;
         }
         rsc = surf->depth_rsc;
         break;
      default:
         out[i] = NULL;
         continue;
      }

      out[i] = NULL;
      pipe_resource_reference(&out[i], rsc);
   }
   return true;
}

/* --- Exported QNX Mesa EGL 1.4 entry points (qnx_egl_*) --- */

QNX_EGL_EXPORT EGLSurface
qnx_egl_CreateWindowSurface(EGLDisplay dpy_in, EGLConfig config,
                            EGLNativeWindowType win,
                            const EGLint *attrib_list)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_surface *surf;
   int actual_buffers = 0;
   qnx_screen_buffer_t raw_bufs[QNX_EGL_SCRATCH_BUFFERS] = {0};

   (void)attrib_list;
   if (dpy != &g_default_dpy || !dpy->initialized) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_SURFACE;
   }
   if (!qnx_is_valid_config(config) || !win) {
      set_error(EGL_BAD_NATIVE_WINDOW);
      return EGL_NO_SURFACE;
   }
   if (qnx_load_screen_fns(&dpy->screen) != 0) {
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_SURFACE;
   }

   if (dpy->screen.get_window_iv((qnx_screen_window_t)win,
                                 QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT,
                                 &actual_buffers) != 0 ||
       actual_buffers <= 0 || actual_buffers > QNX_EGL_SCRATCH_BUFFERS) {
      set_error(EGL_BAD_NATIVE_WINDOW);
      return EGL_NO_SURFACE;
   }
   if (actual_buffers > QNX_EGL_MAX_BUFFERS)
      actual_buffers = QNX_EGL_MAX_BUFFERS;

   if (dpy->screen.get_window_pv((qnx_screen_window_t)win,
                                 QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                 (void **)raw_bufs) != 0 ||
       !raw_bufs[0]) {
      set_error(EGL_BAD_NATIVE_WINDOW);
      return EGL_NO_SURFACE;
   }

   surf = (struct qnx_egl_surface *)calloc(1, sizeof(*surf));
   if (!surf) {
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_SURFACE;
   }

   surf->dpy = dpy;
   surf->native_win = (qnx_screen_window_t)win;
   surf->buf_count = (unsigned)actual_buffers;
   surf->cur_idx = 0;
   surf->swap_interval = 1;
   if (dpy->screen.get_window_iv) {
      int iv = 1;
      if (dpy->screen.get_window_iv((qnx_screen_window_t)win,
                                    QNX_SCREEN_PROPERTY_SWAP_INTERVAL,
                                    &iv) == 0 && iv >= 0) {
         surf->swap_interval = iv;
      }
   }
   surf->zero_copy = 1;
   qnx_init_visual_for_config(&surf->visual, qnx_config_has_ds(config));

   for (unsigned i = 0; i < surf->buf_count; i++) {
      int bsize[2] = {0, 0};
      int stride = 0;
      void *vaddr = NULL;
      long long paddr = 0;
      uint32_t aligned_h, total_size;

      surf->screen_bufs[i] = raw_bufs[i];
      if (dpy->screen.get_buffer_iv(raw_bufs[i], QNX_SCREEN_PROPERTY_BUFFER_SIZE,
                                    bsize) != 0 ||
          dpy->screen.get_buffer_iv(raw_bufs[i], QNX_SCREEN_PROPERTY_STRIDE,
                                    &stride) != 0 ||
          dpy->screen.get_buffer_pv(raw_bufs[i], QNX_SCREEN_PROPERTY_POINTER,
                                    &vaddr) != 0 ||
          !vaddr || bsize[0] <= 0 || bsize[1] <= 0 || stride <= 0) {
         goto fail;
      }
      (void)dpy->screen.get_buffer_llv(raw_bufs[i],
                                       QNX_SCREEN_PROPERTY_PHYSICAL_ADDRESS,
                                       &paddr);

      if (i == 0) {
         surf->width = (unsigned)bsize[0];
         surf->height = (unsigned)bsize[1];
      }
      aligned_h = ((unsigned)bsize[1] + 31u) & ~31u;
      total_size = (uint32_t)stride * aligned_h;
      surf->screen_vaddrs[i] = vaddr;
      surf->screen_strides[i] = stride;
      surf->screen_sizes[i] = total_size;

      surf->color_rscs[i] =
         qnx_import_screen_buf(dpy->fscreen.screen, surf->width, surf->height,
                               surf->visual.color_format, vaddr,
                               (uint32_t)paddr, total_size, (uint32_t)stride);
      if (!surf->color_rscs[i]) {
         /* Fallback to normal Gallium render target + CPU blit on swap */
         surf->zero_copy = 0;
         surf->color_rscs[i] =
            qnx_create_linear_color(dpy->fscreen.screen, surf->width,
                                    surf->height, surf->visual.color_format);
         if (!surf->color_rscs[i])
            goto fail;
      }
   }

   surf->base.stamp = 1;
   surf->base.ID = dpy->next_drawable_id++;
   surf->base.fscreen = &dpy->fscreen;
   surf->base.visual = &surf->visual;
   surf->base.flush_front = qnx_surface_flush_front;
   surf->base.validate = qnx_surface_validate;

   surf->last_posted_idx = -1;
   qnx_swap_updater_start(surf);

   fprintf(stderr, "qnx_egl: window surface %ux%u bufs=%u zero_copy=%d stride=%d async_updater=%d\n",
           surf->width, surf->height, surf->buf_count, surf->zero_copy,
           surf->screen_strides[0], surf->swap_thread_started);

   set_error(EGL_SUCCESS);
   return (EGLSurface)surf;

fail:
   for (unsigned i = 0; i < QNX_EGL_MAX_BUFFERS; i++)
      pipe_resource_reference(&surf->color_rscs[i], NULL);
   free(surf);
   set_error(EGL_BAD_ALLOC);
   return EGL_NO_SURFACE;
}

QNX_EGL_EXPORT EGLSurface
qnx_egl_CreatePbufferSurface(EGLDisplay dpy_in, EGLConfig config,
                             const EGLint *attrib_list)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_surface *surf;
   unsigned w = 16, h = 16;

   if (dpy != &g_default_dpy || !dpy->initialized) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_SURFACE;
   }
   if (!qnx_is_valid_config(config)) {
      set_error(EGL_BAD_CONFIG);
      return EGL_NO_SURFACE;
   }
   if (attrib_list) {
      for (const EGLint *p = attrib_list; *p != EGL_NONE; p += 2) {
         if (p[0] == EGL_WIDTH && p[1] > 0)
            w = (unsigned)p[1];
         else if (p[0] == EGL_HEIGHT && p[1] > 0)
            h = (unsigned)p[1];
      }
   }

   surf = (struct qnx_egl_surface *)calloc(1, sizeof(*surf));
   if (!surf) {
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_SURFACE;
   }
   surf->dpy = dpy;
   surf->is_pbuffer = 1;
   surf->width = w;
   surf->height = h;
   surf->buf_count = 1;
   qnx_init_visual_for_config(&surf->visual, qnx_config_has_ds(config));
   surf->base.stamp = 1;
   surf->base.ID = dpy->next_drawable_id++;
   surf->base.fscreen = &dpy->fscreen;
   surf->base.visual = &surf->visual;
   surf->base.flush_front = qnx_surface_flush_front;
   surf->base.validate = qnx_surface_validate;

   surf->last_posted_idx = -1;
   qnx_swap_updater_start(surf);

   fprintf(stderr, "qnx_egl: pbuffer surface %ux%u bufs=%u zero_copy=%d stride=%d async_updater=%d\n",
           surf->width, surf->height, surf->buf_count, surf->zero_copy,
           surf->screen_strides[0], surf->swap_thread_started);

   set_error(EGL_SUCCESS);
   return (EGLSurface)surf;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_DestroySurface(EGLDisplay dpy_in, EGLSurface surface)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)surface;

   if (dpy_in != (EGLDisplay)&g_default_dpy || !surf) {
      set_error(EGL_BAD_SURFACE);
      return EGL_FALSE;
   }
   if (g_cur_draw == surf || g_cur_read == surf) {
      if (g_cur_ctx && g_cur_ctx->st) {
         if (g_cur_ctx->st->ctx && g_cur_ctx->st->ctx->GLThread.enabled)
            _mesa_glthread_finish(g_cur_ctx->st->ctx);
         st_context_flush(g_cur_ctx->st, ST_FLUSH_END_OF_FRAME, NULL, NULL, NULL);
      }
      st_api_make_current(NULL, NULL, NULL);
      g_cur_ctx = NULL;
      g_cur_draw = NULL;
      g_cur_read = NULL;
   }

   qnx_swap_updater_stop(surf);
   st_api_destroy_drawable(&surf->base);
   for (unsigned i = 0; i < QNX_EGL_MAX_BUFFERS; i++) {
      if (surf->buf_fences[i] && surf->dpy && surf->dpy->fscreen.screen)
         surf->dpy->fscreen.screen->fence_reference(surf->dpy->fscreen.screen,
                                                    &surf->buf_fences[i], NULL);
      pipe_resource_reference(&surf->color_rscs[i], NULL);
   }
   pipe_resource_reference(&surf->depth_rsc, NULL);
   free(surf);
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_QuerySurface(EGLDisplay dpy_in, EGLSurface surface,
                     EGLint attribute, EGLint *value)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)surface;

   if (dpy_in != (EGLDisplay)&g_default_dpy || !surf || !value) {
      set_error(EGL_BAD_SURFACE);
      return EGL_FALSE;
   }
   set_error(EGL_SUCCESS);
   switch (attribute) {
   case EGL_WIDTH:          *value = (EGLint)surf->width; break;
   case EGL_HEIGHT:         *value = (EGLint)surf->height; break;
   case EGL_CONFIG_ID:      *value = (surf->visual.depth_stencil_format != PIPE_FORMAT_NONE) ? 1 : 2; break;
   case EGL_RENDER_BUFFER:  *value = EGL_BACK_BUFFER; break;
   case EGL_SWAP_BEHAVIOR:  *value = EGL_BUFFER_DESTROYED; break;
   default:                 *value = 0; break;
   }
   return EGL_TRUE;
}
