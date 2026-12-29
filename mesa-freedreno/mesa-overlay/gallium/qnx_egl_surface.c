/* Surface lifecycle for the QNX EGL shim: window/pbuffer/pixmap creation over
 * QNX Screen buffers, zero-copy import into Gallium, dynamic resize,
 * destroy/query/attrib, eglCopyBuffers, and pipe_frontend_drawable callbacks. */
#include "qnx_egl_internal.h"

static struct pipe_resource *
qnx_alloc_depth_rsc(struct pipe_screen *pscreen, enum pipe_format fmt,
                    unsigned width, unsigned height, unsigned samples)
{
   struct pipe_resource templ = {0};
   unsigned nr = samples > 1 ? samples : 1u;

   templ.target = PIPE_TEXTURE_2D;
   templ.format = fmt;
   templ.width0 = width;
   templ.height0 = height;
   templ.depth0 = 1;
   templ.array_size = 1;
   templ.nr_samples = nr;
   templ.nr_storage_samples = nr;
   templ.usage = PIPE_USAGE_DEFAULT;
   templ.bind = PIPE_BIND_DEPTH_STENCIL;
   return pscreen->resource_create(pscreen, &templ);
}

static struct pipe_resource *
qnx_alloc_msaa_color_rsc(struct pipe_screen *pscreen, enum pipe_format fmt,
                         unsigned width, unsigned height, unsigned samples)
{
   struct pipe_resource templ = {0};
   unsigned nr = samples > 1 ? samples : 1u;

   templ.target = PIPE_TEXTURE_2D;
   templ.format = fmt;
   templ.width0 = width;
   templ.height0 = height;
   templ.depth0 = 1;
   templ.array_size = 1;
   templ.nr_samples = nr;
   templ.nr_storage_samples = nr;
   templ.usage = PIPE_USAGE_DEFAULT;
   templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
   return pscreen->resource_create(pscreen, &templ);
}

static void
qnx_copy_rsc_to_vaddr(struct pipe_context *pipe, struct pipe_resource *rsc,
                      unsigned width, unsigned height, void *dst_vaddr,
                      int dst_stride, uint32_t dst_size)
{
   struct pipe_transfer *xfer = NULL;
   uint8_t *src;
   unsigned bpp;
   unsigned row_bytes;

   if (!pipe || !rsc || !dst_vaddr || dst_stride <= 0)
      return;

   bpp = util_format_get_blocksize(rsc->format);
   if (bpp == 0)
      bpp = 4u;
   row_bytes = width * bpp;
   if (row_bytes > (unsigned)dst_stride)
      row_bytes = (unsigned)dst_stride;

   src = pipe_texture_map(pipe, rsc, 0, 0, PIPE_MAP_READ, 0, 0, width, height,
                          &xfer);
   if (src) {
      uint8_t *dst = (uint8_t *)dst_vaddr;
      for (unsigned y = 0; y < height; y++) {
         memcpy(dst + (size_t)y * (size_t)dst_stride,
                src + (size_t)y * xfer->stride, row_bytes);
      }
      pipe_texture_unmap(pipe, xfer);
#ifdef __QNXNTO__
      if (dst_size > 0) {
         munlock(dst_vaddr, dst_size);
         msync(dst_vaddr, dst_size, 0x02000002);
      }
#else
      (void)dst_size;
#endif
   }
}

QNX_EGL_HIDDEN bool
qnx_surface_flush_front(struct st_context *st,
                        struct pipe_frontend_drawable *drawable,
                        enum st_attachment_type statt)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)drawable;
   struct st_context *use_st = st ? st : ((g_cur_ctx && g_cur_ctx->st) ? g_cur_ctx->st : NULL);
   struct pipe_context *pipe;
   struct pipe_screen *pscreen;
   struct pipe_fence_handle *fence = NULL;

   (void)statt;
   if (!surf || !surf->is_pixmap)
      return true;
   if (!use_st || !use_st->pipe)
      return true;

   pipe = use_st->pipe;
   pscreen = (surf->dpy && surf->dpy->fscreen.screen)
                ? surf->dpy->fscreen.screen
                : use_st->screen;

   if (surf->samples > 1 && surf->msaa_color_rsc && surf->color_rscs[0] &&
       pipe->blit) {
      struct pipe_blit_info blit = {0};
      st_context_flush(use_st, 0, NULL, NULL, NULL);
      blit.dst.resource = surf->color_rscs[0];
      blit.dst.format = surf->color_rscs[0]->format;
      blit.dst.box.width = (int)surf->width;
      blit.dst.box.height = (int)surf->height;
      blit.dst.box.depth = 1;
      blit.src.resource = surf->msaa_color_rsc;
      blit.src.format = surf->msaa_color_rsc->format;
      blit.src.box.width = (int)surf->width;
      blit.src.box.height = (int)surf->height;
      blit.src.box.depth = 1;
      blit.mask = PIPE_MASK_RGBA;
      blit.filter = PIPE_TEX_FILTER_NEAREST;
      pipe->blit(pipe, &blit);
   }

   st_context_flush(use_st, ST_FLUSH_WAIT, &fence, NULL, NULL);
   if (surf->color_rscs[0] && pipe->flush_resource)
      pipe->flush_resource(pipe, surf->color_rscs[0]);
   if (fence && pscreen && pscreen->fence_finish) {
      pscreen->fence_finish(pscreen, pipe, fence, OS_TIMEOUT_INFINITE);
      pscreen->fence_reference(pscreen, &fence, NULL);
   }

   if (!surf->zero_copy && surf->color_rscs[0] && surf->screen_vaddrs[0]) {
      qnx_copy_rsc_to_vaddr(pipe, surf->color_rscs[0], surf->width,
                            surf->height, surf->screen_vaddrs[0],
                            surf->screen_strides[0], surf->screen_sizes[0]);
   }

   return true;
}

QNX_EGL_HIDDEN void
qnx_surface_check_resize(struct qnx_egl_surface *surf)
{
   struct qnx_egl_display *dpy;
   int wsize[2] = {0, 0};
   int actual_buffers = 0;
   qnx_screen_buffer_t raw_bufs[QNX_EGL_SCRATCH_BUFFERS] = {0};
   int was_started;

   if (!surf || surf->is_pbuffer || surf->is_pixmap || !surf->native_win ||
       !surf->dpy || !surf->dpy->screen.get_window_iv ||
       !surf->dpy->screen.get_window_pv) {
      return;
   }

   dpy = surf->dpy;
   if (qnx_screen_retry_get_window_iv(&dpy->screen, surf->native_win,
                                      QNX_SCREEN_PROPERTY_BUFFER_SIZE,
                                      wsize) != 0 &&
       qnx_screen_retry_get_window_iv(&dpy->screen, surf->native_win,
                                      QNX_SCREEN_PROPERTY_SIZE,
                                      wsize) != 0) {
      return;
   }
   if (wsize[0] <= 0 || wsize[1] <= 0)
      return;
   if ((unsigned)wsize[0] == surf->width && (unsigned)wsize[1] == surf->height)
      return;

   if (qnx_screen_retry_get_window_iv(&dpy->screen, surf->native_win,
                                      QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT,
                                      &actual_buffers) != 0 ||
       actual_buffers <= 0 || actual_buffers > QNX_EGL_SCRATCH_BUFFERS) {
      return;
   }
   if (actual_buffers > QNX_EGL_MAX_BUFFERS)
      actual_buffers = QNX_EGL_MAX_BUFFERS;

   if (qnx_screen_retry_get_window_pv(&dpy->screen, surf->native_win,
                                      QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                      (void **)raw_bufs) != 0 ||
       !raw_bufs[0]) {
      return;
   }

   was_started = surf->swap_thread_started;
   if (was_started)
      qnx_swap_updater_stop(surf);

   for (unsigned i = 0; i < QNX_EGL_MAX_BUFFERS; i++) {
      if (surf->buf_fences[i] && dpy->fscreen.screen) {
         dpy->fscreen.screen->fence_reference(dpy->fscreen.screen,
                                              &surf->buf_fences[i], NULL);
      }
      pipe_resource_reference(&surf->color_rscs[i], NULL);
      surf->screen_bufs[i] = NULL;
      surf->screen_vaddrs[i] = NULL;
      surf->screen_strides[i] = 0;
      surf->screen_sizes[i] = 0;
      surf->buf_pending[i] = 0;
   }
   pipe_resource_reference(&surf->depth_rsc, NULL);
   pipe_resource_reference(&surf->msaa_color_rsc, NULL);

   surf->width = (unsigned)wsize[0];
   surf->height = (unsigned)wsize[1];
   surf->buf_count = (unsigned)actual_buffers;
   surf->cur_idx = 0;
   surf->last_posted_idx = -1;
   surf->swap_shutdown = 0;
   surf->swap_in_progress = 0;
   surf->swap_q_head = 0;
   surf->swap_q_tail = 0;
   surf->zero_copy = 1;

   for (unsigned i = 0; i < surf->buf_count; i++) {
      struct qnx_screen_buf_info binfo;
      enum pipe_format pipe_fmt;

      surf->screen_bufs[i] = raw_bufs[i];
      if (qnx_query_screen_buffer(&dpy->screen, raw_bufs[i], &binfo) != 0) {
         surf->zero_copy = 0;
         surf->color_rscs[i] =
            qnx_create_linear_color(dpy->fscreen.screen, surf->width,
                                    surf->height, surf->visual.color_format);
         continue;
      }

      pipe_fmt = qnx_screen_format_to_pipe(binfo.screen_format);
      if (i == 0 && pipe_fmt != PIPE_FORMAT_NONE &&
          pipe_fmt != PIPE_FORMAT_NV12) {
         surf->visual.color_format = pipe_fmt;
      }
      surf->width = (unsigned)binfo.dims[0];
      surf->height = (unsigned)binfo.dims[1];
      surf->screen_vaddrs[i] = binfo.vaddr;
      surf->screen_strides[i] = binfo.stride;
      surf->screen_sizes[i] = (uint32_t)binfo.size;

      surf->color_rscs[i] =
         qnx_import_screen_buf(dpy->fscreen.screen, &binfo,
                               surf->visual.color_format,
                               PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                               PIPE_BIND_LINEAR,
                               QNX_GSL_SMMU_FLAGS_SCREEN);
      if (!surf->color_rscs[i]) {
         surf->zero_copy = 0;
         surf->color_rscs[i] =
            qnx_create_linear_color(dpy->fscreen.screen, surf->width,
                                    surf->height, surf->visual.color_format);
      }
   }

   if (was_started)
      qnx_swap_updater_start(surf);

   p_atomic_inc(&surf->base.stamp);
   if (g_cur_ctx && g_cur_ctx->st)
      st_context_invalidate_state(g_cur_ctx->st, ST_INVALIDATE_FB_STATE);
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
      pipe_resource_reference(resolve, NULL);

   if (!surf->is_pbuffer && !surf->is_pixmap && surf->native_win) {
      if (surf->swap_thread_started) {
         if (qnx_async_pipeline_enabled() && surf->buf_count >= 3 &&
             !surf->resize_needed) {
            /* True 1-frame-in-flight CPU/GPU pipelining for 3-buffer windows:
             * qnx_egl_SwapBuffers() already selected cur_idx as a free,
             * non-front, non-pending buffer while GLscrn updater finishes
             * Frame N-1's fence + FLUSH(8). Only wait if cur_idx itself is
             * still pending, and never issue libscreen IPCs concurrently with
             * FLUSH(8); resize checks run safely inside qnx_egl_SwapBuffers()
             * while swap_in_progress == 0. */
            unsigned idx = surf->cur_idx < surf->buf_count ? surf->cur_idx : 0;
            pthread_mutex_lock(&surf->swap_mtx);
            while (surf->buf_pending[idx]) {
               surf->main_sleeping++;
               pthread_cond_wait(&surf->swap_cond, &surf->swap_mtx);
               surf->main_sleeping--;
            }
            pthread_mutex_unlock(&surf->swap_mtx);
         } else {
            pthread_mutex_lock(&surf->swap_mtx);
            while (surf->swap_in_progress) {
               surf->main_sleeping++;
               pthread_cond_wait(&surf->swap_cond, &surf->swap_mtx);
               surf->main_sleeping--;
            }
            pthread_mutex_unlock(&surf->swap_mtx);
            surf->resize_needed = 0;
            qnx_surface_check_resize(surf);
         }
      } else {
         qnx_surface_check_resize(surf);
      }
   }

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
         if (surf->samples > 1 && qnx_msaa_enabled()) {
            if (!surf->msaa_color_rsc) {
               surf->msaa_color_rsc =
                  qnx_alloc_msaa_color_rsc(pscreen, surf->visual.color_format,
                                           surf->width, surf->height,
                                           surf->samples);
               if (!surf->msaa_color_rsc)
                  return false;
            }
            rsc = surf->msaa_color_rsc;
            if (resolve)
               pipe_resource_reference(resolve, surf->color_rscs[idx]);
         } else {
            rsc = surf->color_rscs[idx];
         }
         break;
      }
      case ST_ATTACHMENT_DEPTH_STENCIL:
         if (!surf->depth_rsc &&
             surf->visual.depth_stencil_format != PIPE_FORMAT_NONE) {
            unsigned dsamples =
               (surf->samples > 1 && qnx_msaa_enabled()) ? surf->samples : 1u;
            surf->depth_rsc =
               qnx_alloc_depth_rsc(pscreen, surf->visual.depth_stencil_format,
                                   surf->width, surf->height, dsamples);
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
   const struct qnx_egl_config *cfg;
   struct qnx_egl_surface *surf;
   int actual_buffers = 0;
   qnx_screen_buffer_t raw_bufs[QNX_EGL_SCRATCH_BUFFERS] = {0};

   (void)attrib_list;
   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_NO_SURFACE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_SURFACE;
   }
   cfg = qnx_lookup_config(config);
   if (!cfg) {
      set_error(EGL_BAD_CONFIG);
      return EGL_NO_SURFACE;
   }
   if (!win) {
      set_error(EGL_BAD_NATIVE_WINDOW);
      return EGL_NO_SURFACE;
   }
   if (qnx_load_screen_fns(&dpy->screen) != 0) {
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_SURFACE;
   }

   if (qnx_screen_retry_get_window_iv(&dpy->screen,
                                      (qnx_screen_window_t)(uintptr_t)win,
                                      QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT,
                                      &actual_buffers) != 0 ||
       actual_buffers <= 0 || actual_buffers > QNX_EGL_SCRATCH_BUFFERS) {
      set_error(EGL_BAD_NATIVE_WINDOW);
      return EGL_NO_SURFACE;
   }
   if (actual_buffers > QNX_EGL_MAX_BUFFERS)
      actual_buffers = QNX_EGL_MAX_BUFFERS;

   if (qnx_screen_retry_get_window_pv(&dpy->screen,
                                      (qnx_screen_window_t)(uintptr_t)win,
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
   surf->native_win = (qnx_screen_window_t)(uintptr_t)win;
   surf->config_id = cfg->config_id;
   surf->swap_behavior = EGL_BUFFER_DESTROYED;
   surf->samples = (unsigned)cfg->samples;
   surf->buf_count = (unsigned)actual_buffers;
   surf->cur_idx = 0;
   surf->swap_interval = 1;
   if (dpy->screen.get_window_iv) {
      int iv = 1;
      if (qnx_screen_retry_get_window_iv(&dpy->screen, surf->native_win,
                                         QNX_SCREEN_PROPERTY_SWAP_INTERVAL,
                                         &iv) == 0 && iv >= 0) {
         surf->swap_interval = iv;
      }
   }
   surf->zero_copy = 1;
   qnx_init_visual_for_config(&surf->visual, cfg);

   for (unsigned i = 0; i < surf->buf_count; i++) {
      struct qnx_screen_buf_info binfo;
      enum pipe_format pipe_fmt;

      surf->screen_bufs[i] = raw_bufs[i];
      if (qnx_query_screen_buffer(&dpy->screen, raw_bufs[i], &binfo) != 0)
         goto fail;

      pipe_fmt = qnx_screen_format_to_pipe(binfo.screen_format);
      if (i == 0) {
         if (pipe_fmt == PIPE_FORMAT_NV12)
            goto fail;
         if (pipe_fmt != PIPE_FORMAT_NONE)
            surf->visual.color_format = pipe_fmt;
         surf->width = (unsigned)binfo.dims[0];
         surf->height = (unsigned)binfo.dims[1];
      }
      surf->screen_vaddrs[i] = binfo.vaddr;
      surf->screen_strides[i] = binfo.stride;
      surf->screen_sizes[i] = (uint32_t)binfo.size;

      surf->color_rscs[i] =
         qnx_import_screen_buf(dpy->fscreen.screen, &binfo,
                               surf->visual.color_format,
                               PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                               PIPE_BIND_LINEAR,
                               QNX_GSL_SMMU_FLAGS_SCREEN);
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
   const struct qnx_egl_config *cfg;
   struct qnx_egl_surface *surf;
   unsigned w = 16, h = 16;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_NO_SURFACE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_SURFACE;
   }
   cfg = qnx_lookup_config(config);
   if (!cfg) {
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
   surf->config_id = cfg->config_id;
   surf->swap_behavior = EGL_BUFFER_DESTROYED;
   surf->samples = (unsigned)cfg->samples;
   surf->width = w;
   surf->height = h;
   surf->buf_count = 1;
   qnx_init_visual_for_config(&surf->visual, cfg);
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

QNX_EGL_EXPORT EGLSurface
qnx_egl_CreatePixmapSurface(EGLDisplay dpy_in, EGLConfig config,
                            EGLNativePixmapType pixmap,
                            const EGLint *attrib_list)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   const struct qnx_egl_config *cfg;
   struct qnx_egl_surface *surf;
   void *pix = (void *)(uintptr_t)pixmap;
   void *buf = NULL;
   struct qnx_screen_buf_info binfo;
   enum pipe_format pipe_fmt;
   int reffed = 0;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_NO_SURFACE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_SURFACE;
   }
   cfg = qnx_lookup_config(config);
   if (!cfg) {
      set_error(EGL_BAD_CONFIG);
      return EGL_NO_SURFACE;
   }
   if (attrib_list) {
      for (const EGLint *p = attrib_list; *p != EGL_NONE; p += 2) {
         if (p[0] != EGL_VG_COLORSPACE && p[0] != EGL_VG_ALPHA_FORMAT) {
            set_error(EGL_BAD_ATTRIBUTE);
            return EGL_NO_SURFACE;
         }
      }
   }
   if (!pix || qnx_load_screen_fns(&dpy->screen) != 0 ||
       !dpy->screen.get_pixmap_pv) {
      set_error(EGL_BAD_NATIVE_PIXMAP);
      return EGL_NO_SURFACE;
   }

   if (dpy->screen.ref_pixmap) {
      if (qnx_screen_retry_ref_pixmap(&dpy->screen, pix) != 0) {
         set_error(EGL_BAD_NATIVE_PIXMAP);
         return EGL_NO_SURFACE;
      }
      reffed = 1;
   }

   if (qnx_screen_retry_get_pixmap_pv(&dpy->screen, pix,
                                      QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                      &buf) != 0 || !buf) {
      if (qnx_screen_retry_get_pixmap_pv(&dpy->screen, pix,
                                         QNX_SCREEN_PROPERTY_FRONT_BUFFER,
                                         &buf) != 0 || !buf) {
         if (reffed && dpy->screen.unref_pixmap)
            dpy->screen.unref_pixmap(pix);
         set_error(EGL_BAD_NATIVE_PIXMAP);
         return EGL_NO_SURFACE;
      }
   }

   if (qnx_query_screen_buffer(&dpy->screen, buf, &binfo) != 0) {
      if (reffed && dpy->screen.unref_pixmap)
         dpy->screen.unref_pixmap(pix);
      set_error(EGL_BAD_NATIVE_PIXMAP);
      return EGL_NO_SURFACE;
   }

   pipe_fmt = qnx_screen_format_to_pipe(binfo.screen_format);
   if (pipe_fmt == PIPE_FORMAT_NONE || pipe_fmt == PIPE_FORMAT_NV12) {
      if (reffed && dpy->screen.unref_pixmap)
         dpy->screen.unref_pixmap(pix);
      set_error(EGL_BAD_MATCH);
      return EGL_NO_SURFACE;
   }

   surf = (struct qnx_egl_surface *)calloc(1, sizeof(*surf));
   if (!surf) {
      if (reffed && dpy->screen.unref_pixmap)
         dpy->screen.unref_pixmap(pix);
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_SURFACE;
   }

   surf->dpy = dpy;
   surf->is_pixmap = true;
   surf->native_pixmap = reffed ? pix : NULL;
   surf->config_id = cfg->config_id;
   surf->swap_behavior = EGL_BUFFER_DESTROYED;
   surf->samples = (unsigned)cfg->samples;
   surf->zero_copy = 1;
   surf->width = (unsigned)binfo.dims[0];
   surf->height = (unsigned)binfo.dims[1];
   surf->buf_count = 1;
   surf->cur_idx = 0;
   surf->screen_bufs[0] = buf;
   surf->screen_vaddrs[0] = binfo.vaddr;
   surf->screen_strides[0] = binfo.stride;
   surf->screen_sizes[0] = (uint32_t)binfo.size;

   qnx_init_visual_for_config(&surf->visual, cfg);
   surf->visual.color_format = pipe_fmt;

   surf->color_rscs[0] =
      qnx_import_screen_buf(dpy->fscreen.screen, &binfo, pipe_fmt,
                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                            PIPE_BIND_LINEAR,
                            QNX_GSL_SMMU_FLAGS_SCREEN);
   if (!surf->color_rscs[0]) {
      surf->zero_copy = 0;
      surf->color_rscs[0] =
         qnx_create_linear_color(dpy->fscreen.screen, surf->width,
                                 surf->height, pipe_fmt);
      if (!surf->color_rscs[0]) {
         if (surf->native_pixmap && dpy->screen.unref_pixmap)
            dpy->screen.unref_pixmap(surf->native_pixmap);
         free(surf);
         set_error(EGL_BAD_ALLOC);
         return EGL_NO_SURFACE;
      }
   }

   if (surf->samples > 1 && qnx_msaa_enabled()) {
      surf->msaa_color_rsc = qnx_alloc_msaa_color_rsc(dpy->fscreen.screen,
                                                      pipe_fmt, surf->width,
                                                      surf->height,
                                                      surf->samples);
      if (!surf->msaa_color_rsc) {
         pipe_resource_reference(&surf->color_rscs[0], NULL);
         if (surf->native_pixmap && dpy->screen.unref_pixmap)
            dpy->screen.unref_pixmap(surf->native_pixmap);
         free(surf);
         set_error(EGL_BAD_ALLOC);
         return EGL_NO_SURFACE;
      }
   }

   if (cfg->depth_format != PIPE_FORMAT_NONE) {
      unsigned dsamples =
         (surf->samples > 1 && qnx_msaa_enabled()) ? surf->samples : 1u;
      surf->depth_rsc = qnx_alloc_depth_rsc(dpy->fscreen.screen,
                                            cfg->depth_format,
                                            surf->width, surf->height,
                                            dsamples);
      if (!surf->depth_rsc) {
         pipe_resource_reference(&surf->msaa_color_rsc, NULL);
         pipe_resource_reference(&surf->color_rscs[0], NULL);
         if (surf->native_pixmap && dpy->screen.unref_pixmap)
            dpy->screen.unref_pixmap(surf->native_pixmap);
         free(surf);
         set_error(EGL_BAD_ALLOC);
         return EGL_NO_SURFACE;
      }
   }

   surf->base.stamp = 1;
   surf->base.ID = dpy->next_drawable_id++;
   surf->base.fscreen = &dpy->fscreen;
   surf->base.visual = &surf->visual;
   surf->base.flush_front = qnx_surface_flush_front;
   surf->base.validate = qnx_surface_validate;
   surf->last_posted_idx = -1;

   set_error(EGL_SUCCESS);
   return (EGLSurface)surf;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_DestroySurface(EGLDisplay dpy_in, EGLSurface surface)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)surface;

   if (dpy_in != (EGLDisplay)&g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!surf) {
      set_error(EGL_BAD_SURFACE);
      return EGL_FALSE;
   }
   if (g_cur_draw == surf || g_cur_read == surf) {
      if (g_cur_ctx && g_cur_ctx->st) {
         qnx_finish_cur_glthread();
         if (surf->is_pixmap && g_cur_draw == surf) {
            qnx_surface_flush_front(g_cur_ctx->st, &surf->base,
                                    ST_ATTACHMENT_BACK_LEFT);
         } else {
            st_context_flush(g_cur_ctx->st, ST_FLUSH_END_OF_FRAME,
                             NULL, NULL, NULL);
         }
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
   pipe_resource_reference(&surf->msaa_color_rsc, NULL);
   if (surf->is_pixmap && surf->native_pixmap && surf->dpy &&
       surf->dpy->screen.unref_pixmap) {
      surf->dpy->screen.unref_pixmap(surf->native_pixmap);
   }
   free(surf);
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_QuerySurface(EGLDisplay dpy_in, EGLSurface surface,
                     EGLint attribute, EGLint *value)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)surface;

   if (dpy_in != (EGLDisplay)&g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!surf) {
      set_error(EGL_BAD_SURFACE);
      return EGL_FALSE;
   }
   if (!value) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }
   set_error(EGL_SUCCESS);
   switch (attribute) {
   case EGL_WIDTH:               *value = (EGLint)surf->width; break;
   case EGL_HEIGHT:              *value = (EGLint)surf->height; break;
   case EGL_CONFIG_ID:           *value = surf->config_id ? surf->config_id : 1; break;
   case EGL_RENDER_BUFFER:       *value = EGL_BACK_BUFFER; break;
   case EGL_SWAP_BEHAVIOR:       *value = surf->swap_behavior ? surf->swap_behavior : EGL_BUFFER_DESTROYED; break;
   case EGL_MULTISAMPLE_RESOLVE: *value = EGL_MULTISAMPLE_RESOLVE_DEFAULT; break;
   case EGL_MIPMAP_LEVEL:        *value = 0; break;
   case EGL_LARGEST_PBUFFER:     *value = EGL_FALSE; break;
   case EGL_TEXTURE_FORMAT:      *value = EGL_NO_TEXTURE; break;
   case EGL_TEXTURE_TARGET:      *value = EGL_NO_TEXTURE; break;
   default:
      set_error(EGL_BAD_ATTRIBUTE);
      return EGL_FALSE;
   }
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_SurfaceAttrib(EGLDisplay dpy_in, EGLSurface surface,
                      EGLint attribute, EGLint value)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)surface;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!surf) {
      set_error(EGL_BAD_SURFACE);
      return EGL_FALSE;
   }

   switch (attribute) {
   case EGL_SWAP_BEHAVIOR:
      if (value != EGL_BUFFER_DESTROYED && value != EGL_BUFFER_PRESERVED) {
         set_error(EGL_BAD_PARAMETER);
         return EGL_FALSE;
      }
      surf->swap_behavior = value;
      break;
   case EGL_MIPMAP_LEVEL:
      break;
   case EGL_MULTISAMPLE_RESOLVE:
      if (value != EGL_MULTISAMPLE_RESOLVE_DEFAULT) {
         set_error(EGL_BAD_MATCH);
         return EGL_FALSE;
      }
      break;
   case EGL_RENDER_BUFFER:
      if (value != EGL_BACK_BUFFER && value != EGL_SINGLE_BUFFER) {
         set_error(EGL_BAD_MATCH);
         return EGL_FALSE;
      }
      break;
   default:
      set_error(EGL_BAD_ATTRIBUTE);
      return EGL_FALSE;
   }

   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_CopyBuffers(EGLDisplay dpy_in, EGLSurface surface,
                    EGLNativePixmapType target)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)surface;
   void *pix = (void *)(uintptr_t)target;
   void *tbuf = NULL;
   struct qnx_screen_buf_info tbinfo;
   enum pipe_format tfmt;
   struct pipe_screen *pscreen;
   struct pipe_context *pipe;
   struct pipe_resource *src_rsc;
   unsigned copy_w, copy_h;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!surf) {
      set_error(EGL_BAD_SURFACE);
      return EGL_FALSE;
   }
   if (!pix || qnx_load_screen_fns(&dpy->screen) != 0 ||
       !dpy->screen.get_pixmap_pv) {
      set_error(EGL_BAD_NATIVE_PIXMAP);
      return EGL_FALSE;
   }

   if (qnx_screen_retry_get_pixmap_pv(&dpy->screen, pix,
                                      QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                      &tbuf) != 0 || !tbuf) {
      if (qnx_screen_retry_get_pixmap_pv(&dpy->screen, pix,
                                         QNX_SCREEN_PROPERTY_FRONT_BUFFER,
                                         &tbuf) != 0 || !tbuf) {
         set_error(EGL_BAD_NATIVE_PIXMAP);
         return EGL_FALSE;
      }
   }

   if (qnx_query_screen_buffer(&dpy->screen, tbuf, &tbinfo) != 0) {
      set_error(EGL_BAD_NATIVE_PIXMAP);
      return EGL_FALSE;
   }

   tfmt = qnx_screen_format_to_pipe(tbinfo.screen_format);
   if (tfmt == PIPE_FORMAT_NONE || tfmt == PIPE_FORMAT_NV12) {
      set_error(EGL_BAD_MATCH);
      return EGL_FALSE;
   }

   qnx_finish_cur_glthread();

   pscreen = dpy->fscreen.screen;
   pipe = (g_cur_ctx && g_cur_ctx->st) ? g_cur_ctx->st->pipe : NULL;
   src_rsc = surf->color_rscs[surf->cur_idx < surf->buf_count ? surf->cur_idx : 0];

   if (g_cur_ctx && g_cur_ctx->st) {
      struct pipe_fence_handle *fence = NULL;

      if (surf->samples > 1 && surf->msaa_color_rsc && src_rsc &&
          pipe && pipe->blit) {
         struct pipe_blit_info blit = {0};
         st_context_flush(g_cur_ctx->st, 0, NULL, NULL, NULL);
         blit.dst.resource = src_rsc;
         blit.dst.format = src_rsc->format;
         blit.dst.box.width = (int)surf->width;
         blit.dst.box.height = (int)surf->height;
         blit.dst.box.depth = 1;
         blit.src.resource = surf->msaa_color_rsc;
         blit.src.format = surf->msaa_color_rsc->format;
         blit.src.box.width = (int)surf->width;
         blit.src.box.height = (int)surf->height;
         blit.src.box.depth = 1;
         blit.mask = PIPE_MASK_RGBA;
         blit.filter = PIPE_TEX_FILTER_NEAREST;
         pipe->blit(pipe, &blit);
      }

      st_context_flush(g_cur_ctx->st, ST_FLUSH_WAIT, &fence, NULL, NULL);
      if (fence && pscreen && pscreen->fence_finish) {
         pscreen->fence_finish(pscreen, pipe, fence, OS_TIMEOUT_INFINITE);
         pscreen->fence_reference(pscreen, &fence, NULL);
      }
   }

   copy_w = surf->width < (unsigned)tbinfo.dims[0]
               ? surf->width
               : (unsigned)tbinfo.dims[0];
   copy_h = surf->height < (unsigned)tbinfo.dims[1]
               ? surf->height
               : (unsigned)tbinfo.dims[1];

   if (src_rsc && pipe) {
      struct pipe_resource *dst_rsc = NULL;

      if (pipe->blit && tfmt == src_rsc->format) {
         dst_rsc = qnx_import_screen_buf(pscreen, &tbinfo, tfmt,
                                         PIPE_BIND_RENDER_TARGET |
                                         PIPE_BIND_SAMPLER_VIEW |
                                         PIPE_BIND_LINEAR,
                                         QNX_GSL_SMMU_FLAGS_SCREEN);
      }
      if (dst_rsc) {
         struct pipe_blit_info blit = {0};
         struct pipe_fence_handle *bfence = NULL;

         blit.dst.resource = dst_rsc;
         blit.dst.format = dst_rsc->format;
         blit.dst.box.width = (int)copy_w;
         blit.dst.box.height = (int)copy_h;
         blit.dst.box.depth = 1;
         blit.src.resource = src_rsc;
         blit.src.format = src_rsc->format;
         blit.src.box.width = (int)copy_w;
         blit.src.box.height = (int)copy_h;
         blit.src.box.depth = 1;
         blit.mask = PIPE_MASK_RGBA;
         blit.filter = PIPE_TEX_FILTER_NEAREST;
         pipe->blit(pipe, &blit);
         st_context_flush(g_cur_ctx->st, ST_FLUSH_WAIT, &bfence, NULL, NULL);
         if (pipe->flush_resource)
            pipe->flush_resource(pipe, dst_rsc);
         if (bfence && pscreen && pscreen->fence_finish) {
            pscreen->fence_finish(pscreen, pipe, bfence, OS_TIMEOUT_INFINITE);
            pscreen->fence_reference(pscreen, &bfence, NULL);
         }
         pipe_resource_reference(&dst_rsc, NULL);
      } else if (tfmt == src_rsc->format) {
         qnx_copy_rsc_to_vaddr(pipe, src_rsc, copy_w, copy_h, tbinfo.vaddr,
                               tbinfo.stride, (uint32_t)tbinfo.size);
      } else {
         struct pipe_transfer *xfer = NULL;
         uint8_t *src = pipe_texture_map(pipe, src_rsc, 0, 0, PIPE_MAP_READ,
                                         0, 0, copy_w, copy_h, &xfer);
         if (src) {
            util_format_translate(tfmt, tbinfo.vaddr, (unsigned)tbinfo.stride,
                                  0, 0, src_rsc->format, src, xfer->stride,
                                  0, 0, copy_w, copy_h);
            pipe_texture_unmap(pipe, xfer);
#ifdef __QNXNTO__
            munlock(tbinfo.vaddr, (size_t)tbinfo.size);
            msync(tbinfo.vaddr, (size_t)tbinfo.size, 0x02000002);
#endif
         }
      }
   } else {
      unsigned sidx = surf->cur_idx < surf->buf_count ? surf->cur_idx : 0;
      if (surf->screen_vaddrs[sidx] && surf->screen_strides[sidx] > 0) {
         unsigned bpp = util_format_get_blocksize(surf->visual.color_format);
         unsigned row_bytes = copy_w * (bpp ? bpp : 4u);
         if (row_bytes > (unsigned)surf->screen_strides[sidx])
            row_bytes = (unsigned)surf->screen_strides[sidx];
         if (row_bytes > (unsigned)tbinfo.stride)
            row_bytes = (unsigned)tbinfo.stride;
         for (unsigned y = 0; y < copy_h; y++) {
            memcpy((uint8_t *)tbinfo.vaddr + (size_t)y * (size_t)tbinfo.stride,
                   (const uint8_t *)surf->screen_vaddrs[sidx] +
                   (size_t)y * (size_t)surf->screen_strides[sidx],
                   row_bytes);
         }
      }
   }

   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}
