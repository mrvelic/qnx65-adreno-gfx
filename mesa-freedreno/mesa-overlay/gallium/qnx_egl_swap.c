/* Async swap machinery for the QNX EGL shim: back-buffer picking, the
 * fence-then-post updater thread (mirrors eglsub-screen.so) and the
 * eglSwapBuffers / eglSwapInterval entry points. */
#include "qnx_egl_internal.h"

static unsigned
qnx_pick_next_buf(struct qnx_egl_surface *surf, unsigned cur_idx)
{
   struct qnx_egl_display *dpy = surf->dpy;
   qnx_screen_buffer_t renders[QNX_EGL_SCRATCH_BUFFERS] = {0};
   qnx_screen_buffer_t front_buf = NULL;
   int have_renders = 0;

   /* Fast 0-IPC steady-state pick for 3-buffer async pipelined surfaces:
    * called only when swap_in_progress == 0, so last_posted_idx is the exact
    * active scanout buffer and cur_idx is about to be DEFER(4)-posted. The
    * third buffer is uniquely idle and avoids 2 synchronous Screen IPCs/frame. */
   if (qnx_async_pipeline_enabled() && surf->swap_thread_started &&
       surf->buf_count == 3 && surf->last_posted_idx >= 0 &&
       (unsigned)surf->last_posted_idx < 3u &&
       (unsigned)surf->last_posted_idx != cur_idx) {
      unsigned third = 3u - cur_idx - (unsigned)surf->last_posted_idx;
      if (third < 3u && !surf->buf_pending[third])
         return third;
   }

   if (dpy->screen.get_window_pv && surf->native_win) {
      (void)dpy->screen.get_window_pv(surf->native_win,
                                      QNX_SCREEN_PROPERTY_FRONT_BUFFER,
                                      (void **)&front_buf);
      if (dpy->screen.get_window_pv(surf->native_win,
                                    QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                    (void **)renders) == 0 &&
          renders[0]) {
         have_renders = 1;
      }
   }

   /* First pass: prefer Screen's RENDER_BUFFERS order, avoiding cur_idx,
    * FRONT_BUFFER (0x0f), and any buffer still queued for post. */
   if (have_renders) {
      for (unsigned r = 0; r < QNX_EGL_SCRATCH_BUFFERS && renders[r]; r++) {
         if (renders[r] == surf->screen_bufs[cur_idx] || renders[r] == front_buf)
            continue;
         for (unsigned i = 0; i < surf->buf_count; i++) {
            if (surf->screen_bufs[i] == renders[r] && !surf->buf_pending[i])
               return i;
         }
      }
   }

   /* Second pass: scan our cached screen_bufs[] avoiding cur_idx, front_buf,
    * and pending buffers (mirrors eglsub-screen.so screenGetBuffer). */
   for (unsigned step = 1; step < surf->buf_count; step++) {
      unsigned i = (cur_idx + step) % surf->buf_count;
      if (surf->screen_bufs[i] != front_buf && !surf->buf_pending[i])
         return i;
   }

   return (cur_idx + 1u) % surf->buf_count;
}

QNX_EGL_HIDDEN void *
qnx_swap_updater_main(void *arg)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)arg;
   struct qnx_egl_display *dpy = surf->dpy;
   struct pipe_screen *pscreen = dpy->fscreen.screen;
   const char *env_pf = getenv("QFD_POST_FLAGS");
   int flush_flags = env_pf ? (int)strtol(env_pf, NULL, 0) : QNX_SCREEN_POST_FLUSH;
   const char *env_dr = getenv("QFD_POST_DIRTY_RECT");
   int use_dirty_rect = (env_dr && strcmp(env_dr, "1") == 0);
   const int rect[4] = {0, 0, (int)surf->width, (int)surf->height};
   const int post_count = use_dirty_rect ? 1 : 0;
   const int *post_rects = use_dirty_rect ? rect : NULL;
   int logged_post = 0;

#ifdef __QNXNTO__
   /* Match stock eglsub-screen.so "GLscrn updater" (SCHED_FIFO prio 25) so
    * fence retirement and FLUSH(8) post wake up immediately without waiting
    * behind CPU-heavy emulator/GL threads. */
   {
      struct sched_param sp;
      memset(&sp, 0, sizeof(sp));
      sp.sched_priority = 25;
      (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
   }
   {
      int cpu = qnx_parse_cpu_env("QFD_SWAP_CPU", -1);
      if (cpu >= 0) {
         int rc = ThreadCtl(_NTO_TCTL_RUNMASK,
                            (void *)(uintptr_t)(1u << (unsigned)cpu));
         fprintf(stderr, "qnx_egl: swap updater pinned to cpu %d (rc=%d)\n",
                 cpu, rc);
      }
   }
   (void)pthread_setname_np(pthread_self(), "GLscrn updater");
#endif
   const char *ndcvs = getenv("QFD_NO_DCVS_MSG");
   int no_dcvs_msg = (ndcvs && strcmp(ndcvs, "1") == 0);

   for (;;) {
      struct qnx_swap_item item;
      int cur_interval;

      pthread_mutex_lock(&surf->swap_mtx);
      while (surf->swap_q_head == surf->swap_q_tail && !surf->swap_shutdown) {
         surf->updater_sleeping++;
         pthread_cond_wait(&surf->swap_cond, &surf->swap_mtx);
         surf->updater_sleeping--;
      }
      if (surf->swap_q_head == surf->swap_q_tail && surf->swap_shutdown) {
         pthread_mutex_unlock(&surf->swap_mtx);
         break;
      }
      item = surf->swap_q[surf->swap_q_head % QNX_SWAP_Q_SIZE];
      cur_interval = __atomic_load_n(&surf->swap_interval, __ATOMIC_ACQUIRE);
      surf->swap_q_head++;
      pthread_mutex_unlock(&surf->swap_mtx);

      if (!no_dcvs_msg) {
         (void)qnx_device_send_swap_buffer_msg(fd_screen(pscreen)->dev,
                                               cur_interval);
      }

      if (item.fence) {
         pscreen->fence_finish(pscreen, NULL, item.fence, 5000000000ULL);
         pscreen->fence_reference(pscreen, &item.fence, NULL);
      }

      if (dpy->screen.post_window && surf->native_win &&
          surf->screen_bufs[item.idx]) {
         /* Default count=0, rects=NULL (full-window post): avoids allocating
          * per-post dirty_rects inside /proc/boot/screen, which works around
          * a TOCTOU NULL-deref crash in stock screen-debug.so+0x62b0 when
          * /dev/screen/<pid>/win-* is polled concurrently (e.g. flo_dsi_mirror
          * or screenshot). Set QFD_POST_DIRTY_RECT=1 to restore 1-rect posts. */
         int pret = dpy->screen.post_window(surf->native_win,
                                            surf->screen_bufs[item.idx],
                                            post_count, post_rects, flush_flags);
         if (pret != 0 && flush_flags == QNX_SCREEN_POST_FLUSH) {
            pret = dpy->screen.post_window(surf->native_win,
                                           surf->screen_bufs[item.idx],
                                           post_count, post_rects, flush_flags);
            if (pret != 0) {
               pret = dpy->screen.post_window(surf->native_win,
                                              surf->screen_bufs[item.idx],
                                              post_count, post_rects,
                                              QNX_SCREEN_POST_DIRECT);
            }
         }
         if (!logged_post) {
            fprintf(stderr,
                    "qnx_egl: async updater post_window flags=0x%x rects=%d ret=%d errno=%d\n",
                    flush_flags, post_count, pret, pret != 0 ? errno : 0);
            logged_post = 1;
         }
      }

      pthread_mutex_lock(&surf->swap_mtx);
      surf->buf_pending[item.idx] = 0;
      surf->last_posted_idx = (int)item.idx;
      surf->swap_in_progress = 0;
      if (surf->main_sleeping > 0)
         pthread_cond_broadcast(&surf->swap_cond);
      pthread_mutex_unlock(&surf->swap_mtx);
   }
   return NULL;
}

QNX_EGL_HIDDEN void
qnx_swap_updater_stop(struct qnx_egl_surface *surf)
{
   if (!surf->swap_thread_started)
      return;
   pthread_mutex_lock(&surf->swap_mtx);
   surf->swap_shutdown = 1;
   pthread_cond_broadcast(&surf->swap_cond);
   pthread_mutex_unlock(&surf->swap_mtx);
   pthread_join(surf->swap_thread, NULL);
   pthread_cond_destroy(&surf->swap_cond);
   pthread_mutex_destroy(&surf->swap_mtx);
   surf->swap_thread_started = 0;
}

/* Start the async fence-then-post updater when the surface is double
 * buffered, zero-copy and QFD_SYNC_SWAP is not forcing synchronous swaps. */
QNX_EGL_HIDDEN void
qnx_swap_updater_start(struct qnx_egl_surface *surf)
{
   struct qnx_egl_display *dpy = surf->dpy;
   const char *ss = getenv("QFD_SYNC_SWAP");
   int sync_only = (ss && strcmp(ss, "1") == 0);

   if (!sync_only && surf->zero_copy && surf->buf_count >= 2 &&
       dpy->screen.post_window && surf->native_win) {
      if (pthread_mutex_init(&surf->swap_mtx, NULL) == 0) {
         if (pthread_cond_init(&surf->swap_cond, NULL) == 0) {
            sigset_t all_sigs, old_sigs;
            sigfillset(&all_sigs);
            sigdelset(&all_sigs, SIGSEGV);
            sigdelset(&all_sigs, SIGBUS);
            sigdelset(&all_sigs, SIGFPE);
            sigdelset(&all_sigs, SIGILL);
            sigdelset(&all_sigs, SIGTRAP);
            pthread_sigmask(SIG_SETMASK, &all_sigs, &old_sigs);
            int rc = pthread_create(&surf->swap_thread, NULL,
                                    qnx_swap_updater_main, surf);
            pthread_sigmask(SIG_SETMASK, &old_sigs, NULL);
            if (rc == 0) {
               surf->swap_thread_started = 1;
            } else {
               pthread_cond_destroy(&surf->swap_cond);
               pthread_mutex_destroy(&surf->swap_mtx);
            }
         } else {
            pthread_mutex_destroy(&surf->swap_mtx);
         }
      }
   }
}

/* --- Exported QNX Mesa EGL 1.4 entry points (qnx_egl_*) --- */

QNX_EGL_EXPORT EGLBoolean
qnx_egl_SwapInterval(EGLDisplay dpy_in, EGLint interval)
{
   if (dpy_in != (EGLDisplay)&g_default_dpy ||
       !__atomic_load_n(&g_default_dpy.initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (g_cur_draw) {
      __atomic_store_n(&g_cur_draw->swap_interval, interval, __ATOMIC_RELEASE);
      if (g_cur_draw->native_win && g_cur_draw->dpy &&
          g_cur_draw->dpy->screen.set_window_iv) {
         int iv = interval < 0 ? 0 : interval;
         if (g_cur_draw->swap_thread_started) {
            pthread_mutex_lock(&g_cur_draw->swap_mtx);
            while (g_cur_draw->swap_in_progress) {
               g_cur_draw->main_sleeping++;
               pthread_cond_wait(&g_cur_draw->swap_cond, &g_cur_draw->swap_mtx);
               g_cur_draw->main_sleeping--;
            }
            (void)g_cur_draw->dpy->screen.set_window_iv(
               g_cur_draw->native_win, QNX_SCREEN_PROPERTY_SWAP_INTERVAL, &iv);
            pthread_mutex_unlock(&g_cur_draw->swap_mtx);
         } else {
            (void)g_cur_draw->dpy->screen.set_window_iv(
               g_cur_draw->native_win, QNX_SCREEN_PROPERTY_SWAP_INTERVAL, &iv);
         }
      }
   }
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

static void
qnx_swap_before_flush_cb(void *arg)
{
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)arg;
   struct pipe_context *pipe = (g_cur_ctx && g_cur_ctx->st) ? g_cur_ctx->st->pipe : NULL;
   static int inv_swap_depth = -1;

   if (!pipe || !surf)
      return;

   if (inv_swap_depth < 0) {
      const char *env = getenv("QFD_INVALIDATE_SWAP_DEPTH");
      inv_swap_depth = (!env || strcmp(env, "0") != 0) ? 1 : 0;
   }

   /* 1. Invalidate depth/stencil BEFORE pipe->blit() so the impending
    * fd_set_framebuffer_state() flushes the 3D render batch without resolving
    * MSAA/1x depth/stencil back to DRAM (EGL_BUFFER_DESTROYED). */
   if (inv_swap_depth && surf->depth_rsc &&
       surf->swap_behavior != EGL_BUFFER_PRESERVED &&
       pipe->invalidate_resource) {
      pipe->invalidate_resource(pipe, surf->depth_rsc);
   }

   /* 2. Resolve MSAA color attachment into the Screen scanout buffer. */
   if (surf->samples > 1 && surf->msaa_color_rsc && pipe->blit) {
      unsigned idx = surf->cur_idx < surf->buf_count ? surf->cur_idx : 0;
      if (surf->color_rscs[idx]) {
         struct pipe_blit_info blit = {0};
         blit.dst.resource = surf->color_rscs[idx];
         blit.dst.format = surf->color_rscs[idx]->format;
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
      /* 3. Invalidate MSAA color attachment AFTER resolve unless preserved. */
      if (surf->swap_behavior != EGL_BUFFER_PRESERVED &&
          pipe->invalidate_resource) {
         pipe->invalidate_resource(pipe, surf->msaa_color_rsc);
      }
   }
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_SwapBuffers(EGLDisplay dpy_in, EGLSurface surface)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_surface *surf = (struct qnx_egl_surface *)surface;
   struct pipe_screen *pscreen;
   struct pipe_fence_handle *fence = NULL;
   unsigned idx;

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
   if (surf->is_pixmap) {
      if (qnx_egl_trace_enabled()) {
         fprintf(stderr,
                 "qnx_egl_trace: SwapBuffers(pixmap) surf=%p ctx=%p\n",
                 (void *)surf, (void *)g_cur_ctx);
      }
      if (g_cur_ctx && g_cur_ctx->st) {
         qnx_finish_cur_glthread();
         qnx_surface_flush_front(g_cur_ctx->st, &surf->base,
                                 ST_ATTACHMENT_BACK_LEFT);
      }
      set_error(EGL_SUCCESS);
      return EGL_TRUE;
   }
   if (surf->is_pbuffer) {
      if (qnx_egl_trace_enabled()) {
         fprintf(stderr,
                 "qnx_egl_trace: SwapBuffers(pbuffer-noop) surf=%p ctx=%p\n",
                 (void *)surf, (void *)g_cur_ctx);
      }
      set_error(EGL_SUCCESS);
      return EGL_TRUE;
   }

   pscreen = dpy->fscreen.screen;
   idx = surf->cur_idx;

   if (qnx_egl_trace_enabled()) {
      static unsigned swap_seq = 0;
      unsigned n = __atomic_add_fetch(&swap_seq, 1, __ATOMIC_RELAXED);
      if (n <= 8 || (n % 120u) == 0u) {
         fprintf(stderr,
                 "qnx_egl_trace: SwapBuffers #%u surf=%p ctx=%p cur_draw=%p idx=%u async=%d\n",
                 n, (void *)surf, (void *)g_cur_ctx, (void *)g_cur_draw, idx,
                 surf->swap_thread_started);
      }
   }

   /* Per EGL 1.4, eglSwapBuffers implicitly flushes the calling thread's
    * current context if one is bound, and still posts a window surface even
    * when no context is currently bound (e.g. client unbound before swap). */
   if (g_cur_ctx && g_cur_ctx->st) {
      if (g_cur_ctx->st->ctx && g_cur_ctx->st->ctx->GLThread.enabled)
         _mesa_glthread_finish(g_cur_ctx->st->ctx);

      /* Flush the active context FIRST so st_context_flush() returns the real
       * GPU fence for the batch that rendered color_rscs[idx]. Calling
       * pipe->flush_resource() first cleared ctx->batch without updating
       * ctx->last_fence, causing st_context_flush() to return the previous
       * frame's already-retired fence and post before the GPU finished! */
      st_context_flush(g_cur_ctx->st, ST_FLUSH_FRONT | ST_FLUSH_END_OF_FRAME,
                       &fence,
                       (g_cur_draw == surf) ? qnx_swap_before_flush_cb : NULL,
                       surf);
      if (surf->color_rscs[idx] && g_cur_ctx->st->pipe->flush_resource)
         g_cur_ctx->st->pipe->flush_resource(g_cur_ctx->st->pipe,
                                             surf->color_rscs[idx]);
   }

   if (surf->swap_thread_started) {
      static int logged_defer = 0;
      static int cached_dr = -1;
      if (cached_dr < 0) {
         const char *env_dr = getenv("QFD_POST_DIRTY_RECT");
         cached_dr = (env_dr && strcmp(env_dr, "1") == 0) ? 1 : 0;
      }
      const int rect[4] = {0, 0, (int)surf->width, (int)surf->height};
      const int post_count = cached_dr ? 1 : 0;
      const int *post_rects = cached_dr ? rect : NULL;
      unsigned next_idx;

      /* D3: hard one-frame gate matching eglsub-screen.so (updater+0xb4):
       * wait until the previous frame's FLUSH-DEFERRED post has completed
       * before querying Screen properties or staging the next DEFER post. */
      pthread_mutex_lock(&surf->swap_mtx);
      while (surf->swap_in_progress) {
         surf->main_sleeping++;
         pthread_cond_wait(&surf->swap_cond, &surf->swap_mtx);
         surf->main_sleeping--;
      }
      pthread_mutex_unlock(&surf->swap_mtx);

      /* D2: pick next back buffer BEFORE DEFER(4) and BEFORE waking the
       * prio-25 updater thread. At this point swap_in_progress == 0, so
       * GLscrn updater is guaranteed asleep and libscreen's defer stash is
       * empty: screen_get_window_property_pv() never races with FLUSH(8) on
       * libscreen's unlocked cur_slot/ring_mutex, FRONT_BUFFER still reflects
       * the actual scanout buffer (DEFER overwrites win[0xf] with idx), and
       * swap_mtx is not held across Screen IPCs. */
      next_idx = qnx_pick_next_buf(surf, idx);

      /* In 3-buffer async pipelined mode, probe BUFFER_SIZE periodically while
       * swap_in_progress == 0 (safe against FLUSH(8)) so genuine resizes are
       * detected without adding a synchronous Screen IPC to every frame. */
      surf->swap_count++;
      if (qnx_async_pipeline_enabled() && surf->buf_count >= 3 &&
          (surf->swap_count & 31u) == 0u && dpy->screen.get_window_iv &&
          surf->native_win) {
         int bsize[2] = {0, 0};
         if (dpy->screen.get_window_iv(surf->native_win,
                                       QNX_SCREEN_PROPERTY_BUFFER_SIZE,
                                       bsize) == 0 &&
             bsize[0] > 0 && bsize[1] > 0 &&
             ((unsigned)bsize[0] != surf->width ||
              (unsigned)bsize[1] != surf->height)) {
            surf->resize_needed = 1;
         }
      }

      /* D1: stage DEFER (flag 4) on the GL thread; libscreen returns 309
       * (0x135) on deferred success without sending the IPC yet. */
      if (dpy->screen.post_window && surf->native_win && surf->screen_bufs[idx]) {
         int dret = dpy->screen.post_window(surf->native_win,
                                            surf->screen_bufs[idx],
                                            post_count, post_rects,
                                            QNX_SCREEN_POST_DEFER);
         if (!logged_defer) {
            fprintf(stderr, "qnx_egl: defer post_window flags=0x%x rects=%d ret=%d\n",
                    QNX_SCREEN_POST_DEFER, post_count, dret);
            logged_defer = 1;
         }
      }

      pthread_mutex_lock(&surf->swap_mtx);
      while ((surf->swap_q_tail - surf->swap_q_head) >= QNX_SWAP_Q_SIZE) {
         surf->main_sleeping++;
         pthread_cond_wait(&surf->swap_cond, &surf->swap_mtx);
         surf->main_sleeping--;
      }
      surf->buf_pending[idx] = 1;
      surf->swap_in_progress = 1;
      surf->swap_q[surf->swap_q_tail % QNX_SWAP_Q_SIZE].idx = idx;
      surf->swap_q[surf->swap_q_tail % QNX_SWAP_Q_SIZE].fence = fence;
      fence = NULL;
      surf->swap_q_tail++;
      if (surf->updater_sleeping > 0)
         pthread_cond_broadcast(&surf->swap_cond);
      pthread_mutex_unlock(&surf->swap_mtx);

      surf->cur_idx = next_idx;
      p_atomic_inc(&surf->base.stamp);
      if (g_cur_ctx && g_cur_ctx->st)
         st_context_invalidate_state(g_cur_ctx->st, ST_INVALIDATE_FB_STATE);

      set_error(EGL_SUCCESS);
      return EGL_TRUE;
   }

   (void)qnx_device_send_swap_buffer_msg(fd_screen(pscreen)->dev,
                                         surf->swap_interval);

   int async_swap = 0;
   {
      static int cached_async = -1;
      if (cached_async < 0) {
         const char *as = getenv("QFD_ASYNC_SWAP");
         cached_async = (as && strcmp(as, "1") == 0) ? 1 : 0;
      }
      async_swap = cached_async && surf->zero_copy && surf->buf_count >= 2;
   }

   if (fence) {
      if (async_swap) {
         pscreen->fence_reference(pscreen, &surf->buf_fences[idx], fence);
         pscreen->fence_reference(pscreen, &fence, NULL);
      } else {
         struct pipe_context *pipe =
            (g_cur_ctx && g_cur_ctx->st) ? g_cur_ctx->st->pipe : NULL;
         pscreen->fence_finish(pscreen, pipe, fence, 5000000000ULL);
         pscreen->fence_reference(pscreen, &fence, NULL);
      }
   }

   if (!surf->zero_copy && g_cur_ctx && g_cur_ctx->st &&
       surf->color_rscs[idx] && surf->screen_vaddrs[idx]) {
      struct pipe_transfer *xfer = NULL;
      uint8_t *src = pipe_texture_map(g_cur_ctx->st->pipe,
                                      surf->color_rscs[idx], 0, 0,
                                      PIPE_MAP_READ, 0, 0,
                                      surf->width, surf->height, &xfer);
      if (src) {
         uint8_t *dst = (uint8_t *)surf->screen_vaddrs[idx];
         unsigned bpp = util_format_get_blocksize(surf->color_rscs[idx]->format);
         unsigned row_bytes = surf->width * (bpp ? bpp : 4u);
         for (unsigned y = 0; y < surf->height; y++) {
            memcpy(dst + (size_t)y * (size_t)surf->screen_strides[idx],
                   src + (size_t)y * xfer->stride, row_bytes);
         }
         pipe_texture_unmap(g_cur_ctx->st->pipe, xfer);
#ifdef __QNXNTO__
         munlock(surf->screen_vaddrs[idx], surf->screen_sizes[idx]);
         msync(surf->screen_vaddrs[idx], surf->screen_sizes[idx], 0x02000002);
#endif
      }
   }

   if (dpy->screen.post_window && surf->native_win && surf->screen_bufs[idx]) {
      static int logged_post = 0;
      const char *env_pf = getenv("QFD_POST_FLAGS");
      const char *env_dr = getenv("QFD_POST_DIRTY_RECT");
      int post_flags = env_pf ? (int)strtol(env_pf, NULL, 0) : 0;
      int use_dirty_rect = (env_dr && strcmp(env_dr, "1") == 0);
      const int rect[4] = {0, 0, (int)surf->width, (int)surf->height};
      int pret = dpy->screen.post_window(surf->native_win, surf->screen_bufs[idx],
                                         use_dirty_rect ? 1 : 0,
                                         use_dirty_rect ? rect : NULL,
                                         post_flags);
      if (!logged_post) {
         fprintf(stderr, "qnx_egl: post_window flags=0x%x rects=%d ret=%d errno=%d\n",
                 post_flags, use_dirty_rect ? 1 : 0, pret, pret != 0 ? errno : 0);
         logged_post = 1;
      }
   }

   if (surf->buf_count > 1) {
      unsigned next_idx = (idx + 1u) % surf->buf_count;
      qnx_screen_buffer_t next_bufs[QNX_EGL_SCRATCH_BUFFERS] = {0};

      if (dpy->screen.get_window_pv &&
          dpy->screen.get_window_pv(surf->native_win,
                                    QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                    (void **)next_bufs) == 0 &&
          next_bufs[0]) {
         for (unsigned i = 0; i < surf->buf_count; i++) {
            if (surf->screen_bufs[i] == next_bufs[0]) {
               next_idx = i;
               break;
            }
         }
      }
      surf->cur_idx = next_idx;
      if (async_swap && surf->buf_fences[next_idx]) {
         struct pipe_context *pipe =
            (g_cur_ctx && g_cur_ctx->st) ? g_cur_ctx->st->pipe : NULL;
         pscreen->fence_finish(pscreen, pipe,
                               surf->buf_fences[next_idx], 5000000000ULL);
         pscreen->fence_reference(pscreen, &surf->buf_fences[next_idx], NULL);
      }
      p_atomic_inc(&surf->base.stamp);
      /* Force st_framebuffer_validate() on the next draw so Mesa renders into
       * the new back buffer even if no glBindFramebuffer(0) happens
       * (dri_drawable.c does the same). Without this, PPSSPP kept drawing into
       * the old buffer while a stale Screen buffer got posted. */
      if (g_cur_ctx && g_cur_ctx->st)
         st_context_invalidate_state(g_cur_ctx->st, ST_INVALIDATE_FB_STATE);
   }

   qnx_surface_check_resize(surf);

   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}
