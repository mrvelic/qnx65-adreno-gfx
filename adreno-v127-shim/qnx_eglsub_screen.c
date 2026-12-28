#include "qnx_eglsub_screen.h"
#include "gsl_shim.h"
#include "../gsl-abi/qnx_gsl_abi.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#endif

#define QNX_SUB_MAX_BUFS     3
#define QNX_SUB_SCRATCH_BUFS 8
#define QNX_SUB_SWAP_Q_SIZE  4

enum {
   QNX_SCREEN_PROP_BUFFER_SIZE         = 0x05,
   QNX_SCREEN_PROP_FRONT_BUFFER        = 0x0f,
   QNX_SCREEN_PROP_POINTER             = 0x22,
   QNX_SCREEN_PROP_RENDER_BUFFERS      = 0x25,
   QNX_SCREEN_PROP_STRIDE              = 0x2c,
   QNX_SCREEN_PROP_SWAP_INTERVAL       = 0x2d,
   QNX_SCREEN_PROP_RENDER_BUFFER_COUNT = 0x35,
   QNX_SCREEN_POST_DIRECT              = 0,
   QNX_SCREEN_POST_DEFER               = 4,
   QNX_SCREEN_POST_FLUSH               = 8,
};

typedef void *qnx_screen_win_t;
typedef void *qnx_screen_buf_t;

typedef int (*pfn_screen_get_window_iv)(qnx_screen_win_t, int, int *);
typedef int (*pfn_screen_set_window_iv)(qnx_screen_win_t, int, const int *);
typedef int (*pfn_screen_get_window_pv)(qnx_screen_win_t, int, void **);
typedef int (*pfn_screen_get_buffer_iv)(qnx_screen_buf_t, int, int *);
typedef int (*pfn_screen_get_buffer_pv)(qnx_screen_buf_t, int, void **);
typedef int (*pfn_screen_post_window)(qnx_screen_win_t, qnx_screen_buf_t, int, const int *, int);

typedef uint32_t (*egl_ts_wait_fn)(void *arg1, void *arg2);

typedef struct {
   void *lib;
   pfn_screen_get_window_iv get_window_iv;
   pfn_screen_set_window_iv set_window_iv;
   pfn_screen_get_window_pv get_window_pv;
   pfn_screen_get_buffer_iv get_buffer_iv;
   pfn_screen_get_buffer_pv get_buffer_pv;
   pfn_screen_post_window   post_window;
} qnx_screen_api_t;

static qnx_screen_api_t g_scr = {0};

static int load_screen_api(void)
{
   if (g_scr.post_window)
      return 0;
   g_scr.lib = dlopen("libscreen.so.1", RTLD_LAZY | RTLD_GLOBAL);
   if (!g_scr.lib)
      g_scr.lib = dlopen("/usr/lib/libscreen.so.1", RTLD_LAZY | RTLD_GLOBAL);
   if (!g_scr.lib) {
      fprintf(stderr, "qnx_eglsub: dlopen(libscreen.so.1) failed: %s\n", dlerror());
      return -1;
   }
   g_scr.get_window_iv = dlsym(g_scr.lib, "screen_get_window_property_iv");
   g_scr.set_window_iv = dlsym(g_scr.lib, "screen_set_window_property_iv");
   g_scr.get_window_pv = dlsym(g_scr.lib, "screen_get_window_property_pv");
   g_scr.get_buffer_iv = dlsym(g_scr.lib, "screen_get_buffer_property_iv");
   g_scr.get_buffer_pv = dlsym(g_scr.lib, "screen_get_buffer_property_pv");
   g_scr.post_window   = dlsym(g_scr.lib, "screen_post_window");
   if (!g_scr.get_window_iv || !g_scr.get_window_pv ||
       !g_scr.get_buffer_iv || !g_scr.get_buffer_pv || !g_scr.post_window) {
      fprintf(stderr, "qnx_eglsub: missing libscreen symbols\n");
      return -1;
   }
   return 0;
}

typedef struct {
   int buf_idx;
   egl_ts_wait_fn wait_fn;
   void *wait_arg1;
   void *wait_arg2;
} qnx_sub_swap_item_t;

typedef struct {
   qnx_screen_win_t win;
   int width;
   int height;
   int stride;
   int buf_count;
   int swap_interval;
   qnx_screen_buf_t bufs[QNX_SUB_MAX_BUFS];
   qnx_screen_buf_t front_buf;
   void    *hostptrs[QNX_SUB_MAX_BUFS];
   uint32_t gpuaddrs[QNX_SUB_MAX_BUFS];
   uint32_t sizes[QNX_SUB_MAX_BUFS];

   /* Async fence-then-post updater thread (DEFER(4) + FLUSH(8)) */
   int async_enabled;
   pthread_t updater_thread;
   pthread_mutex_t mtx;
   pthread_cond_t cond;
   int shutdown;
   int swap_in_progress;
   int updater_sleeping;
   int main_sleeping;
   int swap_stats;
   int buf_pending[QNX_SUB_MAX_BUFS];
   qnx_sub_swap_item_t q[QNX_SUB_SWAP_Q_SIZE];
   unsigned q_head;
   unsigned q_tail;
   int logged_defer;
   int logged_flush;
   int dumped_bmp;
   uint32_t swap_count;
   uint64_t swap_t0_us;
} qnx_subsurf_t;

static void sub_dump_bgra_bmp(const char *path, const uint8_t *bgra, int w, int h, int stride)
{
   FILE *f = fopen(path, "wb");
   if (!f) return;
   uint32_t row_bytes = (uint32_t)w * 4u;
   uint32_t img_bytes = row_bytes * (uint32_t)h;
   uint32_t file_bytes = 54u + img_bytes;
   uint8_t hdr[54];
   memset(hdr, 0, sizeof(hdr));
   hdr[0] = 'B'; hdr[1] = 'M';
   memcpy(hdr + 2, &file_bytes, 4);
   uint32_t off = 54u; memcpy(hdr + 10, &off, 4);
   uint32_t dib = 40u; memcpy(hdr + 14, &dib, 4);
   int32_t bw = w, bh = -h; /* top-down BMP */
   memcpy(hdr + 18, &bw, 4);
   memcpy(hdr + 22, &bh, 4);
   uint16_t planes = 1, bpp = 32;
   memcpy(hdr + 26, &planes, 2);
   memcpy(hdr + 28, &bpp, 2);
   memcpy(hdr + 34, &img_bytes, 4);
   fwrite(hdr, 1, 54, f);
   for (int y = 0; y < h; y++)
      fwrite(bgra + (size_t)y * (size_t)stride, 1, row_bytes, f);
   fclose(f);
   fprintf(stderr, "qnx_eglsub: dumped %dx%d BGRA screenshot -> %s\n", w, h, path);
}

static uint64_t sub_now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void *subsurf_updater_main(void *arg)
{
   qnx_subsurf_t *s = (qnx_subsurf_t *)arg;
   const char *env_dr = getenv("QFD_POST_DIRTY_RECT");
   const int use_dirty_rect = (env_dr && strcmp(env_dr, "1") == 0);
   const int rect[4] = { 0, 0, s->width, s->height };
   const int post_count = use_dirty_rect ? 1 : 0;
   const int *post_rects = use_dirty_rect ? rect : NULL;

#ifdef __QNXNTO__
   {
      struct sched_param sp;
      memset(&sp, 0, sizeof(sp));
      sp.sched_priority = 25;
      (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
      (void)pthread_setname_np(pthread_self(), "GLscrn updater");
      const char *ce = getenv("QFD_SWAP_CPU");
      int cpu = (ce && *ce) ? atoi(ce) : -1;
      if (cpu >= 0 && cpu < 4)
         (void)ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << (unsigned)cpu));
   }
#endif

   for (;;) {
      qnx_sub_swap_item_t item;
      pthread_mutex_lock(&s->mtx);
      while (s->q_head == s->q_tail && !s->shutdown) {
         s->updater_sleeping++;
         pthread_cond_wait(&s->cond, &s->mtx);
         s->updater_sleeping--;
      }
      if (s->q_head == s->q_tail && s->shutdown) {
         pthread_mutex_unlock(&s->mtx);
         break;
      }
      item = s->q[s->q_head % QNX_SUB_SWAP_Q_SIZE];
      s->q_head++;
      int swap_iv = s->swap_interval;
      pthread_mutex_unlock(&s->mtx);

      /* Feed GSLKernel-A320.so DCVS clock/BW governor (opcode 0x976) from the
       * updater thread so Thread 1 avoids an extra MsgSend + lazy VFP trap. */
      (void)gsl_shim_send_swap_buffer_msg(swap_iv);

      if (item.wait_fn && item.wait_arg2) {
         uint32_t wret = item.wait_fn(item.wait_arg1, item.wait_arg2);
         if (!s->logged_flush)
            fprintf(stderr, "qnx_eglsub: updater wait_fn ret=%u buf=%d\n", wret, item.buf_idx);
      }

      if (!s->dumped_bmp && s->swap_count >= 240) {
         const char *bp = getenv("QFD_DUMP_BMP");
         if (bp && *bp && item.buf_idx >= 0 && item.buf_idx < s->buf_count && s->hostptrs[item.buf_idx]) {
            s->dumped_bmp = 1;
            sub_dump_bgra_bmp(bp, (const uint8_t *)s->hostptrs[item.buf_idx],
                              s->width, s->height, s->stride);
         }
      }

      if (item.buf_idx >= 0 && item.buf_idx < s->buf_count && s->bufs[item.buf_idx]) {
         /* Default count=0, rects=NULL (full-window post): avoids allocating
          * per-post dirty_rects inside /proc/boot/screen, which works around
          * a TOCTOU NULL-deref crash in stock screen-debug.so+0x62b0 when
          * /dev/screen/<pid>/win-* is polled concurrently (e.g. flo_dsi_mirror
          * or screenshot). Set QFD_POST_DIRTY_RECT=1 to restore 1-rect posts. */
         int pret = g_scr.post_window(s->win, s->bufs[item.buf_idx], post_count, post_rects,
                                      QNX_SCREEN_POST_FLUSH);
         if (pret != 0) {
            pret = g_scr.post_window(s->win, s->bufs[item.buf_idx], post_count, post_rects,
                                     QNX_SCREEN_POST_FLUSH);
            if (pret != 0) {
               pret = g_scr.post_window(s->win, s->bufs[item.buf_idx], post_count, post_rects,
                                        QNX_SCREEN_POST_DIRECT);
            }
         }
         if (!s->logged_flush) {
            fprintf(stderr, "qnx_eglsub: async updater FLUSH(8) rects=%d ret=%d errno=%d\n",
                    post_count, pret, pret != 0 ? errno : 0);
            s->logged_flush = 1;
         }
      }

      pthread_mutex_lock(&s->mtx);
      if (item.buf_idx >= 0 && item.buf_idx < QNX_SUB_MAX_BUFS)
         s->buf_pending[item.buf_idx] = 0;
      s->swap_in_progress = 0;
      if (s->main_sleeping > 0)
         pthread_cond_broadcast(&s->cond);
      pthread_mutex_unlock(&s->mtx);
   }
   return NULL;
}

/* =========================================================================
 * eglSubDriverMain callbacks (verified via REA on libEGL_adreno.so)
 * ========================================================================= */

/* drv[5] (+0x14): InitializeDisplay */
static int sub_init_display(uint32_t *subdrv, void *native_dpy, int a, int b)
{
   (void)native_dpy; (void)a; (void)b;
   subdrv[3] = 0x3000u; /* EGL_SUCCESS */
   return (load_screen_api() == 0) ? 1 : 0;
}

/* drv[6] (+0x18): FixupConfig — enable EGL_WINDOW_BIT on 8-8-8-8 configs,
 * while keeping all other configs (RGB565/RGB888/MSAA) valid for Pbuffers (dEQP). */
static int sub_fixup_config(uint32_t *subdrv, int config_id, int *cfg)
{
   (void)config_id;
   subdrv[3] = 0x3000u;
   if (!cfg)
      return 0;
   /* cfg[4]=R, cfg[3]=G, cfg[2]=B, cfg[1]=A */
   if (cfg[4] == 8 && cfg[3] == 8 && cfg[2] == 8 && cfg[1] == 8) {
      cfg[0x0f] |= 0x0004; /* EGL_WINDOW_BIT */
      cfg[0x0b]  = 8;      /* EGL_NATIVE_VISUAL_ID = SCREEN_FORMAT_RGBA8888 */
      cfg[0x1f]  = 0;      /* EGL_MIN_SWAP_INTERVAL = 0 */
      cfg[0x20]  = 1;      /* EGL_MAX_SWAP_INTERVAL = 1 */
   }
   return 1;
}

/* drv[17] (+0x44): ValidNativeWindow */
static int sub_valid_native_window(uint32_t *subdrv, void *native_win)
{
   subdrv[3] = 0x3000u;
   return native_win != NULL ? 1 : 0;
}

/* drv[48] (+0xc0): ConfigWindowMatch */
static int sub_config_window_match(uint32_t *subdrv, const void *cfg, void *native_win)
{
   (void)cfg;
   subdrv[3] = 0x3000u;
   return native_win != NULL ? 1 : 0;
}

/* drv[7] (+0x1c): CreateWindowSurface */
static int sub_create_window_surface(uint32_t *subdrv, const void *cfg,
                                     void *native_win, const int *attribs,
                                     void **out_subsurf)
{
   (void)cfg; (void)attribs;
   subdrv[3] = 0x3000u;
   if (!native_win || !out_subsurf || load_screen_api() != 0) {
      subdrv[3] = 0x300bu; /* EGL_BAD_NATIVE_WINDOW */
      return 0;
   }

   int raw_count = 0;
   qnx_screen_buf_t raw_bufs[QNX_SUB_SCRATCH_BUFS];
   memset(raw_bufs, 0, sizeof(raw_bufs));

   if (g_scr.get_window_iv((qnx_screen_win_t)native_win,
                           QNX_SCREEN_PROP_RENDER_BUFFER_COUNT, &raw_count) != 0 ||
       raw_count <= 0) {
      fprintf(stderr, "qnx_eglsub: RENDER_BUFFER_COUNT failed (count=%d)\n", raw_count);
      subdrv[3] = 0x300bu;
      return 0;
   }
   if (raw_count > QNX_SUB_SCRATCH_BUFS)
      raw_count = QNX_SUB_SCRATCH_BUFS;

   if (g_scr.get_window_pv((qnx_screen_win_t)native_win,
                           QNX_SCREEN_PROP_RENDER_BUFFERS, (void **)raw_bufs) != 0 ||
       !raw_bufs[0]) {
      fprintf(stderr, "qnx_eglsub: RENDER_BUFFERS query failed\n");
      subdrv[3] = 0x300bu;
      return 0;
   }

   int count = raw_count > QNX_SUB_MAX_BUFS ? QNX_SUB_MAX_BUFS : raw_count;
   qnx_subsurf_t *s = (qnx_subsurf_t *)calloc(1, sizeof(*s));
   if (!s) {
      subdrv[3] = 0x3003u; /* EGL_BAD_ALLOC */
      return 0;
   }
   s->win = (qnx_screen_win_t)native_win;
   s->buf_count = count;
   s->swap_interval = 1;
   {
      int iv = 1;
      if (g_scr.get_window_iv(s->win, QNX_SCREEN_PROP_SWAP_INTERVAL, &iv) == 0 && iv >= 0)
         s->swap_interval = iv;
   }
   s->swap_stats = (getenv("QFD_SWAP_STATS") != NULL);

   for (int i = 0; i < count; i++) {
      int bsize[2] = { 0, 0 };
      int stride = 0;
      void *vaddr = NULL;

      s->bufs[i] = raw_bufs[i];
      if (g_scr.get_buffer_iv(raw_bufs[i], QNX_SCREEN_PROP_BUFFER_SIZE, bsize) != 0 ||
          g_scr.get_buffer_iv(raw_bufs[i], QNX_SCREEN_PROP_STRIDE, &stride) != 0 ||
          g_scr.get_buffer_pv(raw_bufs[i], QNX_SCREEN_PROP_POINTER, &vaddr) != 0 ||
          !vaddr || bsize[0] <= 0 || bsize[1] <= 0 || stride <= 0) {
         fprintf(stderr, "qnx_eglsub: buffer %d property query failed\n", i);
         goto fail;
      }

      if (i == 0) {
         s->width = bsize[0];
         s->height = bsize[1];
         s->stride = stride;
      }
      uint32_t aligned_h = ((uint32_t)bsize[1] + 31u) & ~31u;
      uint32_t total_sz = (uint32_t)stride * aligned_h;
      uint32_t gpuaddr = 0;

      if (gsl_shim_smmu_map(vaddr, total_sz, &gpuaddr,
                            QNX_GSL_SMMU_FLAGS_EGLSUB_SCREEN) != 0 || gpuaddr == 0) {
         fprintf(stderr, "qnx_eglsub: gsl_smmu_map buf[%d] vaddr=%p sz=%u failed\n",
                 i, vaddr, total_sz);
         goto fail;
      }
      s->hostptrs[i] = vaddr;
      s->gpuaddrs[i] = gpuaddr;
      s->sizes[i]    = total_sz;
   }

   const char *sync_env = getenv("QFD_SYNC_SWAP");
   int sync_only = (sync_env && strcmp(sync_env, "1") == 0);
   if (!sync_only && s->buf_count >= 2) {
      if (pthread_mutex_init(&s->mtx, NULL) == 0) {
         if (pthread_cond_init(&s->cond, NULL) == 0) {
            sigset_t all_sigs, old_sigs;
            sigfillset(&all_sigs);
            /* Keep synchronous fault signals unmasked on worker thread. */
            sigdelset(&all_sigs, SIGSEGV);
            sigdelset(&all_sigs, SIGBUS);
            sigdelset(&all_sigs, SIGFPE);
            sigdelset(&all_sigs, SIGILL);
            sigdelset(&all_sigs, SIGTRAP);
            pthread_sigmask(SIG_SETMASK, &all_sigs, &old_sigs);
            int rc = pthread_create(&s->updater_thread, NULL, subsurf_updater_main, s);
            pthread_sigmask(SIG_SETMASK, &old_sigs, NULL);
            if (rc == 0) {
               s->async_enabled = 1;
            } else {
               pthread_cond_destroy(&s->cond);
               pthread_mutex_destroy(&s->mtx);
            }
         } else {
            pthread_mutex_destroy(&s->mtx);
         }
      }
   }

   fprintf(stderr,
           "qnx_eglsub: window surface %dx%d stride=%d bufs=%d zero_copy=1 async=%d gpu0=0x%x\n",
           s->width, s->height, s->stride, s->buf_count, s->async_enabled, s->gpuaddrs[0]);

   *out_subsurf = s;
   return 1;

fail:
   for (int i = 0; i < count; i++) {
      if (s->gpuaddrs[i])
         gsl_shim_smmu_unmap(s->gpuaddrs[i], s->sizes[i], QNX_GSL_SMMU_FLAGS_EGLSUB_SCREEN);
   }
   free(s);
   subdrv[3] = 0x3003u;
   return 0;
}

/* drv[9] (+0x24): DestroySurface */
static int sub_destroy_surface(uint32_t *subdrv, void *subsurf)
{
   subdrv[3] = 0x3000u;
   qnx_subsurf_t *s = (qnx_subsurf_t *)subsurf;
   if (!s)
      return 1;

   if (s->async_enabled) {
      pthread_mutex_lock(&s->mtx);
      s->shutdown = 1;
      pthread_cond_broadcast(&s->cond);
      pthread_mutex_unlock(&s->mtx);
      pthread_join(s->updater_thread, NULL);
      pthread_cond_destroy(&s->cond);
      pthread_mutex_destroy(&s->mtx);
      s->async_enabled = 0;
   }
   for (int i = 0; i < s->buf_count; i++) {
      if (s->gpuaddrs[i])
         gsl_shim_smmu_unmap(s->gpuaddrs[i], s->sizes[i], QNX_GSL_SMMU_FLAGS_EGLSUB_SCREEN);
   }
   free(s);
   return 1;
}

/* drv[16] (+0x40): ValidSurface */
static int sub_valid_surface(uint32_t *subdrv, void *subsurf)
{
   subdrv[3] = 0x3000u;
   return subsurf != NULL ? 1 : 0;
}

/* drv[21] (+0x54): GetSurfaceAttributes (24 bytes: w, h, bpp, stride, flags, misc) */
static int sub_get_surface_attributes(uint32_t *subdrv, void *subsurf, uint32_t *out24)
{
   subdrv[3] = 0x3000u;
   qnx_subsurf_t *s = (qnx_subsurf_t *)subsurf;
   if (!s || !out24)
      return 0;
   out24[0] = (uint32_t)s->width;
   out24[1] = (uint32_t)s->height;
   out24[2] = 32u;              /* 32 bpp (verified via eglsubAndroid.so 0x4174) */
   out24[3] = (uint32_t)s->stride;
   out24[4] = 0u;               /* linear */
   out24[5] = 0u;
   return 1;
}

/* drv[43] (+0xac): GetNumBuffers (max 3) */
static int sub_get_num_buffers(uint32_t *subdrv, void *subsurf)
{
   subdrv[3] = 0x3000u;
   qnx_subsurf_t *s = (qnx_subsurf_t *)subsurf;
   return s ? s->buf_count : 0;
}

/* drv[24] (+0x60): Lock/DequeueBuffers */
static int sub_acquire_buffers(uint32_t *subdrv, void *subsurf)
{
   subdrv[3] = 0x3000u;
   qnx_subsurf_t *s = (qnx_subsurf_t *)subsurf;
   if (!s)
      return 0;

   qnx_screen_buf_t front = NULL;
   if (s->async_enabled) {
      pthread_mutex_lock(&s->mtx);
      while (s->swap_in_progress) {
         s->main_sleeping++;
         pthread_cond_wait(&s->cond, &s->mtx);
         s->main_sleeping--;
      }
      if (g_scr.get_window_pv && s->win)
         (void)g_scr.get_window_pv(s->win, QNX_SCREEN_PROP_FRONT_BUFFER, (void **)&front);
      s->front_buf = front;
      pthread_mutex_unlock(&s->mtx);
   } else if (g_scr.get_window_pv && s->win) {
      (void)g_scr.get_window_pv(s->win, QNX_SCREEN_PROP_FRONT_BUFFER, (void **)&front);
      s->front_buf = front;
   }
   return 1;
}

/* drv[23] (+0x5c): GetColorBuffers */
static int sub_get_color_buffers(uint32_t *subdrv, void *subsurf, int buf_idx,
                                 void **out_hostptr, uint64_t *out_gpuaddr,
                                 uint32_t *out_size)
{
   subdrv[3] = 0x3000u;
   qnx_subsurf_t *s = (qnx_subsurf_t *)subsurf;
   if (!s || buf_idx < 0 || buf_idx >= s->buf_count)
      return 0;
   if (out_hostptr) *out_hostptr = s->hostptrs[buf_idx];
   if (out_gpuaddr) *out_gpuaddr = (uint64_t)s->gpuaddrs[buf_idx];
   if (out_size)    *out_size    = s->sizes[buf_idx];
   return 1;
}

/* drv[26] (+0x68): GetPixelOffsets -> QNX SCREEN_FORMAT_RGBA8888 is LE [B,G,R,A]! */
static int sub_get_pixel_offsets(uint32_t *subdrv, void *subsurf,
                                 int *r_off, int *g_off, int *b_off, int *a_off)
{
   (void)subsurf;
   subdrv[3] = 0x3000u;
   if (r_off) *r_off = 16;
   if (g_off) *g_off = 8;
   if (b_off) *b_off = 0;
   if (a_off) *a_off = 24;
   return 1;
}

/* drv[27] (+0x6c): GetBufferFormatQualifier (0 = standard 32bpp RGBA/BGRA) */
static int sub_get_format_qualifier(uint32_t *subdrv, void *subsurf)
{
   (void)subsurf;
   subdrv[3] = 0x3000u;
   return 0;
}

/* drv[36] (+0x90): SetSwapInterval — propagate to QNX Screen & DCVS hint */
static int sub_set_swap_interval(uint32_t *subdrv, void *subsurf, int interval)
{
   subdrv[3] = 0x3000u;
   qnx_subsurf_t *s = (qnx_subsurf_t *)subsurf;
   if (s) {
      if (interval < 0)
         interval = 0;
      if (s->async_enabled) {
         pthread_mutex_lock(&s->mtx);
         while (s->swap_in_progress) {
            s->main_sleeping++;
            pthread_cond_wait(&s->cond, &s->mtx);
            s->main_sleeping--;
         }
         s->swap_interval = interval;
         if (g_scr.set_window_iv && s->win)
            (void)g_scr.set_window_iv(s->win, QNX_SCREEN_PROP_SWAP_INTERVAL, &interval);
         pthread_mutex_unlock(&s->mtx);
      } else {
         s->swap_interval = interval;
         if (g_scr.set_window_iv && s->win)
            (void)g_scr.set_window_iv(s->win, QNX_SCREEN_PROP_SWAP_INTERVAL, &interval);
      }
   }
   return 1;
}

/* drv[14] (+0x38): SwapBuffers */
static int sub_swap_buffers(uint32_t *subdrv, void *subsurf, int buf_idx,
                            egl_ts_wait_fn wait_fn, void *wait_arg1, void *wait_arg2)
{
   subdrv[3] = 0x3000u;
   qnx_subsurf_t *s = (qnx_subsurf_t *)subsurf;
   if (!s || buf_idx < 0 || buf_idx >= s->buf_count) {
      if (wait_fn && wait_arg2)
         wait_fn(wait_arg1, wait_arg2);
      return 0;
   }

   static int cached_dr = -1;
   if (cached_dr < 0) {
      const char *env_dr = getenv("QFD_POST_DIRTY_RECT");
      cached_dr = (env_dr && strcmp(env_dr, "1") == 0) ? 1 : 0;
   }
   const int rect[4] = { 0, 0, s->width, s->height };
   const int post_count = cached_dr ? 1 : 0;
   const int *post_rects = cached_dr ? rect : NULL;

   s->swap_count++;
   if (s->swap_stats) {
      if (s->swap_count <= 5) {
         fprintf(stderr, "qnx_eglsub: swap #%u buf_idx=%d wait_arg2=%p async=%d\n",
                 s->swap_count, buf_idx, wait_arg2, s->async_enabled);
      }
      if ((s->swap_count % 60u) == 0u) {
         uint64_t now = sub_now_us();
         if (s->swap_t0_us) {
            double dt = (double)(now - s->swap_t0_us) / 1000000.0;
            fprintf(stderr, "qnx_eglsub: swaps=%u fps=%.1f\n", s->swap_count, 60.0 / dt);
         }
         s->swap_t0_us = now;
      }
   }

   if (s->async_enabled) {
      /* Hard one-frame DEFER->FLUSH gate matching stock eglsub-screen.so:
       * QNX libscreen only allows a single DEFER(4) post in flight before
       * FLUSH(8) completes; a second concurrent DEFER(4) deadlocks inside
       * libscreen against the updater thread's FLUSH(8). */
      qnx_screen_buf_t front_buf = NULL;
      pthread_mutex_lock(&s->mtx);
      while (s->swap_in_progress || s->buf_pending[buf_idx]) {
         s->main_sleeping++;
         pthread_cond_wait(&s->cond, &s->mtx);
         s->main_sleeping--;
      }
      if (g_scr.get_window_pv && s->win)
         (void)g_scr.get_window_pv(s->win, QNX_SCREEN_PROP_FRONT_BUFFER, (void **)&front_buf);
      s->front_buf = front_buf;
      pthread_mutex_unlock(&s->mtx);

      /* Post DEFER(4) synchronously on calling thread so Screen registers the flip,
       * then let the SCHED_FIFO updater thread wait for GPU fence + issue FLUSH(8).
       * Note: libscreen returns 309 (0x135) on normal deferred success. */
      int dret = g_scr.post_window(s->win, s->bufs[buf_idx], post_count, post_rects,
                                   QNX_SCREEN_POST_DEFER);
      if (!s->logged_defer) {
         if (s->swap_stats || (dret != 0 && dret != 309))
            fprintf(stderr, "qnx_eglsub: DEFER(4) post_window rects=%d ret=%d\n",
                    post_count, dret);
         s->logged_defer = 1;
      }

      pthread_mutex_lock(&s->mtx);
      s->buf_pending[buf_idx] = 1;
      s->swap_in_progress = 1;
      qnx_sub_swap_item_t *slot = &s->q[s->q_tail % QNX_SUB_SWAP_Q_SIZE];
      slot->buf_idx   = buf_idx;
      slot->wait_fn   = wait_fn;
      slot->wait_arg1 = wait_arg1;
      slot->wait_arg2 = wait_arg2;
      s->q_tail++;
      if (s->updater_sleeping > 0)
         pthread_cond_broadcast(&s->cond);

      /* With 2 buffers, libGLESv2_adreno immediately targets the other buffer
       * (1 - buf_idx) for the next frame; if it is currently the active
       * scanout FRONT_BUFFER, wait for FLUSH(8) to flip scanout away first. */
      if (s->buf_count == 2) {
         int next_idx = (buf_idx + 1) % 2;
         if (front_buf && front_buf == s->bufs[next_idx]) {
            while (s->swap_in_progress || s->buf_pending[next_idx]) {
               s->main_sleeping++;
               pthread_cond_wait(&s->cond, &s->mtx);
               s->main_sleeping--;
            }
            if (g_scr.get_window_pv && s->win) {
               (void)g_scr.get_window_pv(s->win, QNX_SCREEN_PROP_FRONT_BUFFER,
                                         (void **)&s->front_buf);
            }
         }
      }
      pthread_mutex_unlock(&s->mtx);
      return 1;
   }

   /* Synchronous fallback */
   (void)gsl_shim_send_swap_buffer_msg(s->swap_interval);
   if (wait_fn && wait_arg2)
      wait_fn(wait_arg1, wait_arg2);
   if (!s->dumped_bmp && s->swap_count >= 240) {
      const char *bp = getenv("QFD_DUMP_BMP");
      if (bp && *bp && s->hostptrs[buf_idx]) {
         s->dumped_bmp = 1;
         sub_dump_bgra_bmp(bp, (const uint8_t *)s->hostptrs[buf_idx],
                           s->width, s->height, s->stride);
      }
   }
   g_scr.post_window(s->win, s->bufs[buf_idx], post_count, post_rects, QNX_SCREEN_POST_DIRECT);
   return 1;
}

int qnx_screen_eglSubDriverMain(uint32_t *drv)
{
   if (!drv || drv[0] != 0x01335241u) {
      fprintf(stderr, "qnx_eglsub: bad subdriver version 0x%x\n", drv ? drv[0] : 0u);
      return 0;
   }

   drv[2]    = 0u;
   drv[3]    = 0x3000u; /* EGL_SUCCESS */
   drv[5]    = (uint32_t)(uintptr_t)sub_init_display;
   drv[6]    = (uint32_t)(uintptr_t)sub_fixup_config;
   drv[7]    = (uint32_t)(uintptr_t)sub_create_window_surface;
   drv[9]    = (uint32_t)(uintptr_t)sub_destroy_surface;
   drv[0x0e] = (uint32_t)(uintptr_t)sub_swap_buffers;
   drv[0x10] = (uint32_t)(uintptr_t)sub_valid_surface;
   drv[0x11] = (uint32_t)(uintptr_t)sub_valid_native_window;
   drv[0x15] = (uint32_t)(uintptr_t)sub_get_surface_attributes;
   drv[0x17] = (uint32_t)(uintptr_t)sub_get_color_buffers;
   drv[0x18] = (uint32_t)(uintptr_t)sub_acquire_buffers;
   drv[0x1a] = (uint32_t)(uintptr_t)sub_get_pixel_offsets;
   drv[0x1b] = (uint32_t)(uintptr_t)sub_get_format_qualifier;
   drv[0x24] = (uint32_t)(uintptr_t)sub_set_swap_interval;
   drv[0x2b] = (uint32_t)(uintptr_t)sub_get_num_buffers;
   drv[0x30] = (uint32_t)(uintptr_t)sub_config_window_match;

   fprintf(stderr, "qnx_eglsub: registered QNX Screen zero-copy subdriver\n");
   return 1;
}
