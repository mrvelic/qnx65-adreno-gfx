#include "gsl_shim.h"
#include "../gsl-abi/qnx_gsl_abi.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#endif

#if defined(__arm__)
#define GSL_ARM_DSB() __asm__ volatile("dsb" ::: "memory")
#else
#define GSL_ARM_DSB() __sync_synchronize()
#endif

extern void *qnx_neon_memcpy(void *dst, const void *src, size_t n);
extern void *qnx_neon_memset(void *dst, int c, size_t n);

/* =========================================================================
 * QNX libGSLUser.so function pointers (resolved via dlopen)
 * ========================================================================= */
typedef int32_t (*qnx_gsl_cmd_checkts_fn)(uint32_t dev, uint32_t ctx,
                                          uint32_t ts, uint32_t type);
typedef int32_t (*qnx_gsl_cmd_freemem_fn)(uint32_t dev, uint32_t ctx,
                                          qnx_gsl_memdesc32_t *md,
                                          uint32_t ts, uint32_t type);
typedef int32_t (*qnx_gsl_ctx_bindgmem_fn)(uint32_t dev, uint32_t ctx,
                                           const void *gmem_desc,
                                           uint32_t shadow_x, uint32_t shadow_y,
                                           const void *shadow_buf, uint32_t buf_id);
typedef int32_t (*qnx_gsl_ctx_setbinbase_fn)(uint32_t dev, uint32_t ctx,
                                             uint32_t offset);
typedef int32_t (*qnx_gsl_mem_getinfo_fn)(void *info);

static void *g_qnx_gsl_dl = NULL;
static int g_gsl_trace = 0;
static int g_gsl_stats = 0;

static qnx_gsl_library_open_fn          q_library_open;
static qnx_gsl_library_close_fn         q_library_close;
static qnx_gsl_device_open_fn           q_device_open;
static qnx_gsl_device_close_fn          q_device_close;
static qnx_gsl_device_getinfo_fn        q_device_getinfo;
static qnx_gsl_device_send_swap_buffer_msg_fn q_device_send_swap_buffer_msg;
static int g_no_dcvs_msg = 0;
static qnx_gsl_context_create_fn        q_context_create;
static qnx_gsl_context_destroy_fn       q_context_destroy;
static qnx_gsl_memory_alloc_pure_fn     q_memory_alloc_pure;
static qnx_gsl_memory_free_pure_fn      q_memory_free_pure;
static qnx_gsl_memory_cacheoperation_fn q_memory_cacheoperation;
static qnx_gsl_command_issueib_sync_fn  q_command_issueib_sync;
static qnx_gsl_command_readtimestamp_fn q_command_readtimestamp;
static qnx_gsl_command_waittimestamp_fn q_command_waittimestamp;
static qnx_gsl_cmd_checkts_fn           q_command_checktimestamp;
static qnx_gsl_cmd_freemem_fn           q_command_freememontimestamp_pure;
static qnx_gsl_ctx_bindgmem_fn          q_context_bindgmemshadow;
static qnx_gsl_ctx_setbinbase_fn        q_context_setbinbaseoffset;
static qnx_gsl_mem_getinfo_fn           q_memory_getinfo;
static qnx_gsl_smmu_map_fn              q_smmu_map;
static qnx_gsl_smmu_unmap_fn            q_smmu_unmap;

static struct {
   uint32_t issueib_cnt, ipc_cnt, wait_cnt, alloc_cnt, free_cnt, freememts_cnt, cacheop_cnt, syncwait_cnt;
   uint64_t issueib_us, ipc_us, wait_us, alloc_us, free_us, freememts_us, cacheop_us, syncwait_us;
   uint64_t total_qibs, total_dwords;
   uint64_t last_print_us;
} g_stats;

static inline uint64_t gsl_now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void gsl_stats_maybe_print(uint64_t now)
{
   if (!g_gsl_stats) return;
   if (g_stats.last_print_us == 0) {
      g_stats.last_print_us = now;
      return;
   }
   uint64_t dt = now - g_stats.last_print_us;
   if (dt >= 2000000ULL) {
      double s = (double)dt / 1000000.0;
      fprintf(stderr,
              "gsl_stats(%.1fs): ib=%u(%.1fms) ipc=%u(%.1fms q=%llu dw=%llu) wait=%u(%.1fms) alloc=%u(%.1fms) free=%u fmem=%u\n",
              s,
              g_stats.issueib_cnt, g_stats.issueib_us / 1000.0,
              g_stats.ipc_cnt,     g_stats.ipc_us / 1000.0,
              (unsigned long long)g_stats.total_qibs,
              (unsigned long long)g_stats.total_dwords,
              g_stats.wait_cnt,    g_stats.wait_us / 1000.0,
              g_stats.alloc_cnt,   g_stats.alloc_us / 1000.0,
              g_stats.free_cnt,    g_stats.freememts_cnt);
      memset(&g_stats, 0, sizeof(g_stats));
      g_stats.last_print_us = now;
   }
}

/* =========================================================================
 * Async Coalescing GSL Submit Queue (for USER_GENERATED_TS contexts)
 * Eliminates synchronous QNX MsgSend IPC + lazy VFP restore traps on the
 * main GLES thread and coalesces back-to-back IBs for the same context.
 * ========================================================================= */
#define GSL_SUBQ_SIZE       256
#define GSL_SUBQ_INLINE_IBS 16
#define GSL_SUBQ_MAX_MERGE  64
#define GSL_MAX_TRACK_CTXS  32

typedef struct {
   uint32_t dev;
   uint32_t ctx;
   uint32_t ts;
   uint32_t qflags;
   uint32_t qcount;
   qnx_gsl_direct_ib32_t inline_ibs[GSL_SUBQ_INLINE_IBS];
   qnx_gsl_direct_ib32_t *heap_ibs;
} gsl_subq_item_t;

static struct {
   int enabled;
   int coalesce;
   int started;
   int shutdown;
   pthread_t worker;
   pthread_mutex_t mtx;
   pthread_cond_t cond;
   pthread_cond_t prod_cond;
   pthread_cond_t drain_cond;
   uint64_t enq_seq;
   uint64_t done_seq;
   volatile uint32_t pending_count;
   volatile uint32_t last_user_ts_ctx;
   int waiters;
   int worker_sleeping;
   int prod_sleeping;
   int active_valid;
   uint32_t active_ctx;
   uint32_t active_ts;
   uint32_t head;
   uint32_t tail;
   gsl_subq_item_t ring[GSL_SUBQ_SIZE];
   struct {
      uint32_t ctx;
      int active;
      uint32_t next_ts;
   } ctxs[GSL_MAX_TRACK_CTXS];
} g_subq;

static void gsl_subq_track_ctx(uint32_t ctx, int is_user_ts)
{
   if (!g_subq.started) return;
   pthread_mutex_lock(&g_subq.mtx);
   for (int i = 0; i < GSL_MAX_TRACK_CTXS; i++) {
      if (g_subq.ctxs[i].active && g_subq.ctxs[i].ctx == ctx) {
         g_subq.ctxs[i].active = is_user_ts ? 1 : 0;
         g_subq.ctxs[i].next_ts = 0;
         if (!is_user_ts && g_subq.last_user_ts_ctx == ctx)
            g_subq.last_user_ts_ctx = 0xffffffffu;
         pthread_mutex_unlock(&g_subq.mtx);
         return;
      }
   }
   if (is_user_ts) {
      for (int i = 0; i < GSL_MAX_TRACK_CTXS; i++) {
         if (!g_subq.ctxs[i].active) {
            g_subq.ctxs[i].ctx = ctx;
            g_subq.ctxs[i].active = 1;
            g_subq.ctxs[i].next_ts = 0;
            g_subq.last_user_ts_ctx = ctx;
            break;
         }
      }
   }
   pthread_mutex_unlock(&g_subq.mtx);
}

/* Allocate next strictly-increasing client timestamp (1..0xfffffffe) under g_subq.mtx. */
static uint32_t gsl_subq_alloc_ts_locked(uint32_t ctx, uint32_t requested_ts, uint32_t qcount)
{
   for (int i = 0; i < GSL_MAX_TRACK_CTXS; i++) {
      if (g_subq.ctxs[i].active && g_subq.ctxs[i].ctx == ctx) {
         if (qcount == 0)
            return g_subq.ctxs[i].next_ts;
         uint32_t cur = g_subq.ctxs[i].next_ts;
         uint32_t nxt;
         if (requested_ts != 0 && (int32_t)(requested_ts - cur) > 0) {
            nxt = requested_ts;
         } else {
            nxt = cur + 1u;
            if (nxt == 0u || nxt == 0xffffffffu)
               nxt = 1u;
         }
         g_subq.ctxs[i].next_ts = nxt;
         return nxt;
      }
   }
   return requested_ts ? requested_ts : 1u;
}

static int gsl_subq_is_user_ts_ctx(uint32_t ctx)
{
   if (!g_subq.started || !g_subq.enabled) return 0;
   if (ctx != 0xffffffffu && g_subq.last_user_ts_ctx == ctx)
      return 1;
   for (int i = 0; i < GSL_MAX_TRACK_CTXS; i++) {
      if (g_subq.ctxs[i].active && g_subq.ctxs[i].ctx == ctx) {
         g_subq.last_user_ts_ctx = ctx;
         return 1;
      }
   }
   return 0;
}

static int gsl_subq_ts_pending_locked(uint32_t ctx, uint32_t ts)
{
   if (g_subq.active_valid && g_subq.active_ctx == ctx &&
       (int32_t)(g_subq.active_ts - ts) <= 0) {
      return 1;
   }
   for (uint32_t idx = g_subq.head; idx != g_subq.tail; idx++) {
      const gsl_subq_item_t *it = &g_subq.ring[idx % GSL_SUBQ_SIZE];
      if (it->ctx == ctx && (int32_t)(it->ts - ts) <= 0)
         return 1;
   }
   return 0;
}

static void gsl_subq_drain(void)
{
   if (!g_subq.started) return;
   __sync_synchronize();
   if (g_subq.pending_count == 0) return;
   pthread_mutex_lock(&g_subq.mtx);
   uint64_t target = g_subq.enq_seq;
   if (g_subq.done_seq < target) {
      g_subq.waiters++;
      while (g_subq.done_seq < target)
         pthread_cond_wait(&g_subq.drain_cond, &g_subq.mtx);
      g_subq.waiters--;
   }
   pthread_mutex_unlock(&g_subq.mtx);
}

static void *gsl_subq_worker_main(void *arg)
{
   (void)arg;
#ifdef __QNXNTO__
   {
      struct sched_param sp;
      memset(&sp, 0, sizeof(sp));
      sp.sched_priority = 20;
      (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
      (void)pthread_setname_np(pthread_self(), "GSL subq");
      /* Opt-in CPU pinning via QFD_SUBQ_CPU=0..3 (default -1 = unpinned so
       * prio-20/prio-25 workers never collide on a single CPU). */
      const char *ce = getenv("QFD_SUBQ_CPU");
      int cpu = (ce && *ce) ? atoi(ce) : -1;
      if (cpu >= 0 && cpu < 4)
         (void)ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << (unsigned)cpu));
   }
#endif
   qnx_gsl_direct_ib32_t merge_buf[GSL_SUBQ_MAX_MERGE];

   for (;;) {
      pthread_mutex_lock(&g_subq.mtx);
      while (g_subq.head == g_subq.tail && !g_subq.shutdown) {
         g_subq.worker_sleeping++;
         pthread_cond_wait(&g_subq.cond, &g_subq.mtx);
         g_subq.worker_sleeping--;
      }
      if (g_subq.head == g_subq.tail && g_subq.shutdown) {
         pthread_mutex_unlock(&g_subq.mtx);
         break;
      }

      gsl_subq_item_t *first = &g_subq.ring[g_subq.head % GSL_SUBQ_SIZE];
      uint32_t dev = first->dev;
      uint32_t ctx = first->ctx;
      uint32_t ts  = first->ts;
      uint32_t min_ts = ts;
      uint32_t qflags = first->qflags;
      uint32_t qcount = first->qcount;
      qnx_gsl_direct_ib32_t *ibs_ptr = first->heap_ibs ? first->heap_ibs : first->inline_ibs;
      qnx_gsl_direct_ib32_t *to_free = first->heap_ibs;
      first->heap_ibs = NULL;
      g_subq.head++;
      uint32_t merged_items = 1;

      /* Coalesce subsequent queued submissions for the same (dev, ctx, qflags)
       * into a single GSLKernel MsgSend IPC when total IBs <= GSL_SUBQ_MAX_MERGE. */
      if (g_subq.coalesce && !to_free && qcount <= GSL_SUBQ_MAX_MERGE) {
         memcpy(merge_buf, ibs_ptr, qcount * sizeof(qnx_gsl_direct_ib32_t));
         ibs_ptr = merge_buf;
         while (g_subq.head != g_subq.tail) {
            gsl_subq_item_t *nxt = &g_subq.ring[g_subq.head % GSL_SUBQ_SIZE];
            if (nxt->dev != dev || nxt->ctx != ctx || nxt->qflags != qflags ||
                qcount + nxt->qcount > GSL_SUBQ_MAX_MERGE) {
               break;
            }
            const qnx_gsl_direct_ib32_t *nsrc = nxt->heap_ibs ? nxt->heap_ibs : nxt->inline_ibs;
            memcpy(merge_buf + qcount, nsrc, nxt->qcount * sizeof(qnx_gsl_direct_ib32_t));
            qcount += nxt->qcount;
            ts = nxt->ts;
            if (nxt->heap_ibs) {
               free(nxt->heap_ibs);
               nxt->heap_ibs = NULL;
            }
            g_subq.head++;
            merged_items++;
         }
      } else if (!to_free) {
         memcpy(merge_buf, ibs_ptr, qcount * sizeof(qnx_gsl_direct_ib32_t));
         ibs_ptr = merge_buf;
      }

      g_subq.active_valid = 1;
      g_subq.active_ctx   = ctx;
      g_subq.active_ts    = min_ts;

      /* Only enter kernel SyncCondvarSignal if producer is actually blocked on full ring */
      if (g_subq.prod_sleeping > 0)
         pthread_cond_signal(&g_subq.prod_cond);
      pthread_mutex_unlock(&g_subq.mtx);

      uint64_t t0 = g_gsl_stats ? gsl_now_us() : 0;
      uint32_t ts_arg = ts;
      int rc = q_command_issueib_sync(dev, ctx, ibs_ptr, qcount, &ts_arg, qflags, NULL);
      if (to_free)
         free(to_free);
      if (rc != 0) {
         fprintf(stderr, "gsl_shim: async issueib_sync(ctx=%u qibs=%u ts=%u) FAILED rc=%d\n",
                 ctx, qcount, ts, rc);
      }

      pthread_mutex_lock(&g_subq.mtx);
      g_subq.active_valid = 0;
      if (g_gsl_stats) {
         uint64_t t1 = gsl_now_us();
         g_stats.ipc_cnt++;
         g_stats.ipc_us += (t1 - t0);
         gsl_stats_maybe_print(t1);
      }
      g_subq.done_seq += merged_items;
      __sync_sub_and_fetch(&g_subq.pending_count, merged_items);
      if (g_subq.waiters > 0)
         pthread_cond_broadcast(&g_subq.drain_cond);
      pthread_mutex_unlock(&g_subq.mtx);
   }
   return NULL;
}

static void gsl_mask_async_signals(sigset_t *old_sigs)
{
   sigset_t all_sigs;
   sigfillset(&all_sigs);
   /* Keep synchronous fault signals unmasked so crash handlers still fire. */
   sigdelset(&all_sigs, SIGSEGV);
   sigdelset(&all_sigs, SIGBUS);
   sigdelset(&all_sigs, SIGFPE);
   sigdelset(&all_sigs, SIGILL);
   sigdelset(&all_sigs, SIGTRAP);
   pthread_sigmask(SIG_SETMASK, &all_sigs, old_sigs);
}

static void gsl_subq_start(void)
{
   if (g_subq.started) return;
   const char *env_a = getenv("QFD_GSL_ASYNC_SUBMIT");
   g_subq.enabled = (!env_a || strcmp(env_a, "0") != 0) ? 1 : 0;
   const char *env_c = getenv("QFD_GSL_COALESCE");
   g_subq.coalesce = (!env_c || strcmp(env_c, "0") != 0) ? 1 : 0;
   if (!g_subq.enabled) return;

   g_subq.shutdown = 0;
   g_subq.enq_seq = 0;
   g_subq.done_seq = 0;
   g_subq.pending_count = 0;
   g_subq.waiters = 0;
   g_subq.worker_sleeping = 0;
   g_subq.prod_sleeping = 0;
   g_subq.active_valid = 0;
   g_subq.head = 0;
   g_subq.tail = 0;
   /* Do NOT wipe g_subq.ctxs here: gsl_subq_start() is called lazily on first
    * submit AFTER shim_gsl_context_create() has already registered contexts
    * via gsl_subq_track_ctx(). */
   g_subq.last_user_ts_ctx = 0xffffffffu;

   if (pthread_mutex_init(&g_subq.mtx, NULL) != 0) return;
   if (pthread_cond_init(&g_subq.cond, NULL) != 0) {
      pthread_mutex_destroy(&g_subq.mtx);
      return;
   }
   if (pthread_cond_init(&g_subq.prod_cond, NULL) != 0) {
      pthread_cond_destroy(&g_subq.cond);
      pthread_mutex_destroy(&g_subq.mtx);
      return;
   }
   if (pthread_cond_init(&g_subq.drain_cond, NULL) != 0) {
      pthread_cond_destroy(&g_subq.prod_cond);
      pthread_cond_destroy(&g_subq.cond);
      pthread_mutex_destroy(&g_subq.mtx);
      return;
   }

   sigset_t old_sigs;
   gsl_mask_async_signals(&old_sigs);
   int rc = pthread_create(&g_subq.worker, NULL, gsl_subq_worker_main, NULL);
   pthread_sigmask(SIG_SETMASK, &old_sigs, NULL);
   if (rc == 0) {
      g_subq.started = 1;
      fprintf(stderr, "gsl_shim: async submit worker started (coalesce=%d)\n", g_subq.coalesce);
   } else {
      pthread_cond_destroy(&g_subq.drain_cond);
      pthread_cond_destroy(&g_subq.prod_cond);
      pthread_cond_destroy(&g_subq.cond);
      pthread_mutex_destroy(&g_subq.mtx);
   }
}

static void gsl_subq_stop(void)
{
   if (!g_subq.started)
      return;
   gsl_subq_drain();
   pthread_mutex_lock(&g_subq.mtx);
   g_subq.shutdown = 1;
   pthread_cond_broadcast(&g_subq.cond);
   pthread_mutex_unlock(&g_subq.mtx);
   pthread_join(g_subq.worker, NULL);
   for (uint32_t idx = g_subq.head; idx != g_subq.tail; idx++) {
      gsl_subq_item_t *it = &g_subq.ring[idx % GSL_SUBQ_SIZE];
      if (it->heap_ibs) {
         free(it->heap_ibs);
         it->heap_ibs = NULL;
      }
   }
   pthread_cond_destroy(&g_subq.drain_cond);
   pthread_cond_destroy(&g_subq.prod_cond);
   pthread_cond_destroy(&g_subq.cond);
   pthread_mutex_destroy(&g_subq.mtx);
   g_subq.started = 0;
   g_subq.shutdown = 0;
   g_subq.head = 0;
   g_subq.tail = 0;
   g_subq.enq_seq = 0;
   g_subq.done_seq = 0;
   g_subq.pending_count = 0;
   g_subq.active_valid = 0;
   g_subq.last_user_ts_ctx = 0xffffffffu;
   memset(g_subq.ctxs, 0, sizeof(g_subq.ctxs));
}

/* Global symbols imported by Android libEGL_adreno.so / libGLESv2_adreno.so */
static uint32_t g_shim_alog_debug_mask = 0;
static uint8_t  g_shim_gsllib[256];

/* Library loading hooks for os_lib_map / os_lib_getaddr / os_lib_unmap */
static gsl_lib_map_hook_fn     g_lib_map_hook = NULL;
static gsl_lib_getaddr_hook_fn g_lib_getaddr_hook = NULL;
static gsl_lib_unmap_hook_fn   g_lib_unmap_hook = NULL;

void gsl_shim_set_lib_hooks(gsl_lib_map_hook_fn map_fn,
                            gsl_lib_getaddr_hook_fn getaddr_fn,
                            gsl_lib_unmap_hook_fn unmap_fn)
{
   g_lib_map_hook = map_fn;
   g_lib_getaddr_hook = getaddr_fn;
   g_lib_unmap_hook = unmap_fn;
}

/* =========================================================================
 * Android V@127.0 panelSettings_t (0x750 = 1872 bytes)
 * Populated directly from Ghidra decompilation of libgsl.so get_panel_settings()
 * and set_hw_specific_panel_settings().
 * ========================================================================= */
static uint8_t g_panel_settings[0x750];
static char g_panel_app_name[0x50] = "unknown";
static char g_panel_empty_str[4] = "";
static int g_panel_inited = 0;

static inline void ps_w32(uint32_t off, uint32_t val)
{
   *(uint32_t *)(g_panel_settings + off) = val;
}
static inline uint32_t ps_r32(uint32_t off)
{
   return *(uint32_t *)(g_panel_settings + off);
}
static inline void ps_ptr(uint32_t off, const void *p)
{
   /* panelSettings_t is a 32-bit ARM ABI struct with 4-byte pointer slots */
   uint32_t v = (uint32_t)(uintptr_t)p;
   memcpy(g_panel_settings + off, &v, sizeof(v));
}

static void init_panel_settings_defaults(void)
{
   if (g_panel_inited)
      return;
   g_panel_inited = 1;
   memset(g_panel_settings, 0, sizeof(g_panel_settings));

   /* Offsets relative to DAT_0004c460 in Android V@127.0 libgsl.so.
    * Bit 30 (0x40000000) of flags_ext (+0x008) switches default surfaces from
    * RGBA_8888 (0x0f) to BGRA_8888 (0x14) in hardware (verified via REA on
    * eglSetSurfaceDescriptor + libGLESv2_adreno.so FUN_0005e1dc), matching QNX
    * SCREEN_FORMAT_RGBA8888's little-endian [B,G,R,A] scanout byte order. */
   const char *no_swap_rb = getenv("QFD_NO_SWAP_RB");
   uint32_t swap_rb_bit = (no_swap_rb && strcmp(no_swap_rb, "1") == 0) ? 0u : 0x40000000u;
   ps_w32(0x004, 0x01080000u); /* flags */
   ps_w32(0x008, 0x16008121u | swap_rb_bit); /* flags_ext */
   ps_w32(0x00c, 0x10030042u); /* flags_ext2 */
   ps_w32(0x010, 0x0000c030u); /* flags_ext3 */
   ps_w32(0x014, 8u);
   ps_w32(0x018, 0x3bu);
   ps_w32(0x01c, 8u);
   ps_w32(0x020, 0x10u);
   ps_w32(0x024, 0x01900800u);
   ps_w32(0x02c, 3u);
   ps_w32(0x040, 0x10u);
   ps_w32(0x04c, 1u);
   ps_ptr(0x054, "/tmp/resolve_log.txt");
   ps_ptr(0x058, "/tmp/glslvs.txt");
   ps_ptr(0x05c, "/tmp/glslfs.txt");
   ps_ptr(0x068, g_panel_app_name);
   ps_ptr(0x06c, "/tmp/scdevdump.txt");
   ps_ptr(0x074, "/tmp/");
   ps_w32(0x078, 0u);          /* prerotation disabled (0x61 on Android) */
   ps_w32(0x07c, 2u);          /* high graphics memory */
   ps_w32(0x088, 0x50u);
   ps_w32(0x08c, 0x14u);
   ps_w32(0x090, 2u);
   ps_w32(0x0ac, 1u);
   ps_w32(0x0c0, 2u);
   ps_w32(0x0dc, 1u);
   ps_w32(0x0ec, 100u);
   ps_w32(0x0f0, 10000u);
   ps_w32(0x0f4, 0x32u);
   ps_w32(0x0f8, 0x4bu);
   ps_w32(0x0fc, 1u);
   ps_w32(0x134, 1u);
   ps_w32(0x138, 1u);
   ps_ptr(0x160, g_panel_empty_str);
   ps_w32(0x164, 0x50u);
   ps_w32(0x168, 0x50u);
   ps_w32(0x16c, 0x200u);
   /* +0x170 = bins per GSL submit: Android default -8 flushes every binning pass
    * and every 8 bins, which is cheap on Linux ioctl but expensive over QNX MsgSend
    * IPC (~125us/submit). Positive 256 batches all bins of a renderpass into 1 IB. */
   const char *bps_env = getenv("QFD_BINS_PER_SUBMIT");
   int32_t bps = bps_env ? (int32_t)strtol(bps_env, NULL, 0) : 256;
   ps_w32(0x170, (uint32_t)bps);
   ps_w32(0x174, 7u);
   ps_w32(0x188, 0x3f800000u); /* 1.0f */
   ps_w32(0x198, 0x02000000u);
   ps_w32(0x19c, 0x02000000u);
   ps_w32(0x1b0, 0x7fffffffu);
   ps_w32(0x1b8, 0x7fffffffu);
   ps_w32(0x1bc, 0xffffffffu);
   ps_w32(0x1c0, 0xffffffffu);
   ps_w32(0x1e8, 0xffffffffu);
   ps_w32(0x1f0, 0xff000000u);
   ps_w32(0x1f4, 4u);
   ps_w32(0x1fc, 0xffffffffu);
   ps_ptr(0x204, "/tmp/profiler_records");
   ps_w32(0x214, 2u);
   ps_w32(0x218, 2u);
   ps_w32(0x21c, 2u);
   ps_w32(0x220, 2u);
   ps_w32(0x224, 2u);
   ps_ptr(0x6f8, "/tmp/perfCounterDump.txt");
   ps_w32(0x6fc, 1u);
   ps_w32(0x704, 0x10u);
   ps_w32(0x70c, 0x4479c000u); /* 999.0f */
   ps_w32(0x728, 3u);
   ps_w32(0x72c, 1u);
}

static void *shim_get_panel_settings(void)
{
   init_panel_settings_defaults();
   return g_panel_settings;
}

static void shim_set_hw_specific_panel_settings(uint32_t chip_enum)
{
   init_panel_settings_defaults();
   /* Exact mirror of set_hw_specific_panel_settings() in Android libgsl.so */
   if (chip_enum >= 1 && chip_enum <= 0x13) {
      ps_w32(0x078, 0u);
      ps_w32(0x004, ps_r32(0x004) | 0x08000000u);
      ps_w32(0x010, ps_r32(0x010) & 0xfffeffffu);
   } else if (chip_enum == 0x29 || (chip_enum >= 0x2a && chip_enum <= 0x2d) ||
              chip_enum == 0x32 || chip_enum == 0x40) {
      if (chip_enum == 0x29 || chip_enum == 0x32)
         ps_w32(0x078, 0u);
      ps_w32(0x190, 4u);
      if (chip_enum >= 0x29 && chip_enum < 0x2d) {
         ps_w32(0x03c, 0x3fu);
         ps_w32(0x040, ps_r32(0x040) & 0xffffffefu);
      } else if (chip_enum == 0x2d) {
         ps_w32(0x03c, 0x0cu);
      } else {
         ps_w32(0x03c, 0x3cu);
      }
      ps_w32(0x024, ps_r32(0x024) | 0x40u);
      ps_w32(0x010, ps_r32(0x010) & 0xfffeffffu);
   }
   if (g_gsl_trace) {
      fprintf(stderr, "gsl_shim: set_hw_specific_panel_settings(0x%x)\n", chip_enum);
   }
}

/* =========================================================================
 * User-space gsl_syncobj_t (refcounted timestamp list -> QNX waittimestamp)
 * ========================================================================= */
#define MAX_SYNCOBJ_DEPS 16

typedef struct shim_syncobj {
   int refcount;
   int count;
   struct {
      uint32_t dev;
      uint32_t ctx;
      uint32_t ts;
   } deps[MAX_SYNCOBJ_DEPS];
} shim_syncobj_t;

static int shim_gsl_syncobj_create(void **out_so, uint32_t dev, uint32_t ctx, uint32_t ts)
{
   if (!out_so)
      return -5;
   shim_syncobj_t *so = (shim_syncobj_t *)calloc(1, sizeof(*so));
   if (!so)
      return -4;
   so->refcount = 1;
   so->count = 1;
   so->deps[0].dev = dev;
   so->deps[0].ctx = ctx;
   so->deps[0].ts = ts;
   *out_so = so;
   return 0;
}

static int shim_gsl_syncobj_clone(void **out_so, void *in_so)
{
   if (!out_so || !in_so)
      return -5;
   shim_syncobj_t *so = (shim_syncobj_t *)in_so;
   __sync_add_and_fetch(&so->refcount, 1);
   *out_so = so;
   return 0;
}

static void shim_gsl_syncobj_destroy(void *in_so)
{
   if (!in_so)
      return;
   shim_syncobj_t *so = (shim_syncobj_t *)in_so;
   if (__sync_sub_and_fetch(&so->refcount, 1) <= 0)
      free(so);
}

static int shim_gsl_syncobj_merge(void **out_so, void *a_in, void *b_in)
{
   if (!out_so)
      return -5;
   shim_syncobj_t *m = (shim_syncobj_t *)calloc(1, sizeof(*m));
   if (!m)
      return -4;
   m->refcount = 1;
   shim_syncobj_t *srcs[2] = { (shim_syncobj_t *)a_in, (shim_syncobj_t *)b_in };
   for (int s = 0; s < 2; s++) {
      if (!srcs[s])
         continue;
      for (int i = 0; i < srcs[s]->count && m->count < MAX_SYNCOBJ_DEPS; i++) {
         m->deps[m->count++] = srcs[s]->deps[i];
      }
   }
   *out_so = m;
   return 0;
}

static int shim_gsl_syncobj_wait(void *in_so, uint32_t timeout_ms)
{
   if (!in_so)
      return 0;
   gsl_subq_drain();
   shim_syncobj_t *so = (shim_syncobj_t *)in_so;
   for (int i = 0; i < so->count; i++) {
      if (q_command_waittimestamp && so->deps[i].dev && so->deps[i].ctx) {
         int rc = q_command_waittimestamp(so->deps[i].dev, so->deps[i].ctx,
                                          so->deps[i].ts, timeout_ms);
         if (rc != 0)
            return rc;
      }
   }
   return 0;
}

static int shim_gsl_syncobj_create_from_fd(void **out_so, int fd)
{
   (void)fd;
   return shim_gsl_syncobj_create(out_so, 0, 0, 0);
}

static int shim_gsl_syncobj_dup_fd(void *in_so, int *out_fd)
{
   (void)in_so;
   if (out_fd)
      *out_fd = -1;
   return -1;
}

/* =========================================================================
 * Verbatim QNX 32-byte memdesc side table
 * QNX libGSLUser.so + GSLKernel-A320.so pack 6 wire words into qnx_gsl_memdesc32_t:
 *   +0x00 uva (hostptr), +0x08 gpuaddr, +0x10 size_lo, +0x14 priv (size_hi),
 *   +0x18 kva (flags_lo), +0x1c qflags (flags_hi).
 * Android's 40B gsl_memdesc_t cannot hold priv/kva/qflags, so we preserve the
 * exact unmodified 32-byte qnx_gsl_memdesc32_t returned by q_memory_alloc_pure
 * and pass it verbatim to free / freememontimestamp / cacheoperation.
 * ========================================================================= */
#define GSL_MD_TABLE_BUCKETS 4096u

typedef struct gsl_md_entry {
   qnx_gsl_memdesc32_t qmd;
   struct gsl_md_entry *next_gpu;
   struct gsl_md_entry *next_host;
} gsl_md_entry_t;

static struct {
   pthread_mutex_t mtx;
   gsl_md_entry_t *gpu_buckets[GSL_MD_TABLE_BUCKETS];
   gsl_md_entry_t *host_buckets[GSL_MD_TABLE_BUCKETS];
} g_md_table = { PTHREAD_MUTEX_INITIALIZER, { NULL }, { NULL } };

static inline uint32_t gsl_md_hash_u32(uint32_t v)
{
   v ^= v >> 16;
   v *= 0x85ebca6bu;
   v ^= v >> 13;
   v *= 0xc2b2ae35u;
   v ^= v >> 16;
   return v & (GSL_MD_TABLE_BUCKETS - 1u);
}

static inline uint32_t gsl_md_hash_u64(uint64_t v)
{
   return gsl_md_hash_u32((uint32_t)v ^ (uint32_t)(v >> 32));
}

static void gsl_md_unlink_locked(gsl_md_entry_t *target)
{
   if (target->qmd.gpuaddr != 0) {
      uint32_t gb = gsl_md_hash_u64(target->qmd.gpuaddr);
      gsl_md_entry_t **pp = &g_md_table.gpu_buckets[gb];
      while (*pp) {
         if (*pp == target) {
            *pp = target->next_gpu;
            break;
         }
         pp = &(*pp)->next_gpu;
      }
   }
   if (target->qmd.hostptr != 0) {
      uint32_t hb = gsl_md_hash_u32(target->qmd.hostptr);
      gsl_md_entry_t **pp = &g_md_table.host_buckets[hb];
      while (*pp) {
         if (*pp == target) {
            *pp = target->next_host;
            break;
         }
         pp = &(*pp)->next_host;
      }
   }
}

static int gsl_md_insert(const qnx_gsl_memdesc32_t *qmd)
{
   if (!qmd || (qmd->gpuaddr == 0 && qmd->hostptr == 0))
      return 0;
   gsl_md_entry_t *entry = (gsl_md_entry_t *)malloc(sizeof(*entry));
   if (!entry)
      return 0;
   memcpy(&entry->qmd, qmd, sizeof(*qmd));
   entry->next_gpu = NULL;
   entry->next_host = NULL;

   gsl_md_entry_t *stale_gpu = NULL;
   gsl_md_entry_t *stale_host = NULL;
   pthread_mutex_lock(&g_md_table.mtx);
   if (qmd->gpuaddr != 0) {
      uint32_t gb = gsl_md_hash_u64(qmd->gpuaddr);
      for (gsl_md_entry_t *e = g_md_table.gpu_buckets[gb]; e; e = e->next_gpu) {
         if (e->qmd.gpuaddr == qmd->gpuaddr) {
            stale_gpu = e;
            gsl_md_unlink_locked(stale_gpu);
            break;
         }
      }
   }
   if (qmd->hostptr != 0) {
      uint32_t hb = gsl_md_hash_u32(qmd->hostptr);
      for (gsl_md_entry_t *e = g_md_table.host_buckets[hb]; e; e = e->next_host) {
         if (e->qmd.hostptr == qmd->hostptr) {
            stale_host = e;
            gsl_md_unlink_locked(stale_host);
            break;
         }
      }
   }
   if (qmd->gpuaddr != 0) {
      uint32_t gb = gsl_md_hash_u64(qmd->gpuaddr);
      entry->next_gpu = g_md_table.gpu_buckets[gb];
      g_md_table.gpu_buckets[gb] = entry;
   }
   if (qmd->hostptr != 0) {
      uint32_t hb = gsl_md_hash_u32(qmd->hostptr);
      entry->next_host = g_md_table.host_buckets[hb];
      g_md_table.host_buckets[hb] = entry;
   }
   pthread_mutex_unlock(&g_md_table.mtx);

   free(stale_gpu);
   free(stale_host);
   return 1;
}

static int gsl_md_lookup(const android_gsl_memdesc_t *amd,
                         qnx_gsl_memdesc32_t *out_qmd, int remove)
{
   if (!amd || !out_qmd)
      return 0;
   uint64_t gpuaddr = amd->gpuaddr;
   uint32_t hostptr = (uint32_t)(uintptr_t)amd->hostptr;
   if (gpuaddr == 0 && hostptr == 0)
      return 0;

   gsl_md_entry_t *found = NULL;
   pthread_mutex_lock(&g_md_table.mtx);
   if (gpuaddr != 0) {
      uint32_t gb = gsl_md_hash_u64(gpuaddr);
      for (gsl_md_entry_t *e = g_md_table.gpu_buckets[gb]; e; e = e->next_gpu) {
         if (e->qmd.gpuaddr == gpuaddr) {
            found = e;
            break;
         }
      }
   }
   if (!found && hostptr != 0) {
      uint32_t hb = gsl_md_hash_u32(hostptr);
      for (gsl_md_entry_t *e = g_md_table.host_buckets[hb]; e; e = e->next_host) {
         if (e->qmd.hostptr == hostptr) {
            found = e;
            break;
         }
      }
   }
   if (found) {
      memcpy(out_qmd, &found->qmd, sizeof(*out_qmd));
      if (remove)
         gsl_md_unlink_locked(found);
   }
   pthread_mutex_unlock(&g_md_table.mtx);

   if (found && remove)
      free(found);
   return found ? 1 : 0;
}

static void gsl_md_clear(void)
{
   pthread_mutex_lock(&g_md_table.mtx);
   /* Unlink entries with gpuaddr via gsl_md_unlink_locked (removes from both
    * gpu_buckets and host_buckets so nothing is double-freed). */
   for (uint32_t i = 0; i < GSL_MD_TABLE_BUCKETS; i++) {
      gsl_md_entry_t *e;
      while ((e = g_md_table.gpu_buckets[i]) != NULL) {
         gsl_md_unlink_locked(e);
         free(e);
      }
   }
   /* Free any remaining entries keyed only by hostptr (gpuaddr == 0). */
   for (uint32_t i = 0; i < GSL_MD_TABLE_BUCKETS; i++) {
      gsl_md_entry_t *e;
      while ((e = g_md_table.host_buckets[i]) != NULL) {
         g_md_table.host_buckets[i] = e->next_host;
         free(e);
      }
   }
   pthread_mutex_unlock(&g_md_table.mtx);
}

/* =========================================================================
 * GSL ABI translator (Android V@127.0 <-> QNX 6.5.0 libGSLUser.so)
 * ========================================================================= */
static uint32_t translate_alloc_flags(uint32_t aflags)
{
   /* Android KGSL and QNX GSLKernel swap cache modes 0 and 1 (bits 26..27):
    *   Android: 0=WRITECOMBINE, 1=UNCACHED,     2=WRITETHROUGH, 3=WRITEBACK
    *   QNX:     0=UNCACHED,     1=WRITECOMBINE, 2=WRITETHROUGH, 3=WRITEBACK
    * Preserve alignment (bits 16..23), defaulting to 4K, and strip Android-only
    * high bits (USE_CPU_MAP 0x10000000, GPUONLY 0x8). */
   uint32_t acache = aflags & 0x0c000000u;
   uint32_t qcache;
   if (acache == 0x00000000u)
      qcache = QNX_GSL_MEMFLAGS_WRITECOMBINE;
   else if (acache == 0x04000000u)
      qcache = QNX_GSL_MEMFLAGS_UNCACHED;
   else
      qcache = acache;
   uint32_t align_bits = aflags & 0x00ff0000u;
   if (align_bits == 0)
      align_bits = QNX_GSL_MEMFLAGS_ALIGN_4K;
   return qcache | align_bits;
}

static void android_to_qnx_md(const android_gsl_memdesc_t *a, qnx_gsl_memdesc32_t *q)
{
   memset(q, 0, sizeof(*q));
   q->hostptr = (uint32_t)(uintptr_t)a->hostptr;
   q->gpuaddr = a->gpuaddr;
   q->size = (uint64_t)(a->mmapsize ? a->mmapsize : a->size);
   q->flags = (uint64_t)translate_alloc_flags(a->flags);
}

static int g_gsl_lib_refcount = 0;

static int shim_gsl_library_open(uint32_t flags)
{
   if (g_gsl_trace)
      fprintf(stderr, "gsl_shim: gsl_library_open(0x%x)\n", flags);
   int rc = q_library_open ? q_library_open(0) : -1;
   if (rc == 0)
      g_gsl_lib_refcount++;
   return rc;
}

static int shim_gsl_library_close(void)
{
   if (g_gsl_trace)
      fprintf(stderr, "gsl_shim: gsl_library_close() ref=%d\n", g_gsl_lib_refcount);
   if (g_gsl_lib_refcount > 0)
      g_gsl_lib_refcount--;
   if (g_gsl_lib_refcount == 0) {
      gsl_subq_stop();
      gsl_md_clear();
   } else {
      gsl_subq_drain();
   }
   return q_library_close ? q_library_close() : 0;
}

static uint32_t shim_gsl_device_open(uint32_t dev_id, uint32_t flags)
{
   if (dev_id != 1) {
      /* Only GSL_DEVICE_3D (1) exists on MHI2Q APQ8064 QNX */
      return 0;
   }
   uint32_t h = q_device_open ? q_device_open(1, 0) : 0;
   if (g_gsl_trace)
      fprintf(stderr, "gsl_shim: gsl_device_open(id=%u, flags=0x%x) -> %u\n", dev_id, flags, h);
   return h;
}

static int shim_gsl_device_close(uint32_t dev)
{
   if (!dev)
      return 0;
   gsl_subq_drain();
   return q_device_close ? q_device_close(dev) : 0;
}

static int shim_gsl_device_getinfo(uint32_t dev, void *info32)
{
   if (!info32)
      return -1;
   memset(info32, 0, 0x20);
   int rc = q_device_getinfo ? q_device_getinfo(dev, info32) : -1;
   uint32_t *w = (uint32_t *)info32;
   if (rc == 0) {
      /* Ensure Android-expected gpu_id = 320 (0x140) at +0x18 if QNX left it 0 */
      if (w[6] == 0)
         w[6] = 320u;
   }
   if (g_gsl_trace) {
      fprintf(stderr,
              "gsl_shim: gsl_device_getinfo(dev=%u) rc=%d w=[%u, 0x%x, %u, 0x%x, 0x%x, 0x%x, %u, 0x%x]\n",
              dev, rc, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
   }
   return rc;
}

static int shim_gsl_device_setpowerstate(uint32_t dev, uint32_t flags)
{
   (void)dev; (void)flags;
   return 0;
}

static uint32_t shim_gsl_context_create(uint32_t dev, uint32_t type, uint32_t flags)
{
   /* Mask to QNX-verified context flags (0x02|0x08|0x10|0x20|0x80 = 0xba).
    * Per QNX libGSLUser.so next_timestamp() (0x150e8): setting BOTH bit 31
    * (0x80000000) and bit 7 (0x80) enables client-supplied strictly-increasing
    * timestamps, allowing our async submit worker to assign *timestamp on
    * Thread 1 in O(1) and coalesce consecutive IBs without timestamp mismatch. */
   const char *env_a = getenv("QFD_GSL_ASYNC_SUBMIT");
   int async_on = (!env_a || strcmp(env_a, "0") != 0) ? 1 : 0;
   uint32_t qflags = flags & 0x000000ffu;
   if (async_on) {
      qflags |= (0x80000000u | QNX_GSL_CONTEXT_FLAG_USER_GENERATED_TS);
   } else if (flags & 0x80000000u) {
      qflags |= (0x80000000u | QNX_GSL_CONTEXT_FLAG_USER_GENERATED_TS);
   }
   uint32_t ctx = q_context_create ? q_context_create(dev, type, qflags) : 0xffffffffu;
   if (ctx != 0xffffffffu && async_on) {
      gsl_subq_start();
      gsl_subq_track_ctx(ctx, 1);
#ifdef __QNXNTO__
      {
         /* Opt-in main GL thread pinning via QFD_GL_CPU=0..3 (default -1 =
          * unpinned so child threads never inherit RUNMASK=CPU 0). */
         const char *ge = getenv("QFD_GL_CPU");
         int gcpu = (ge && *ge) ? atoi(ge) : -1;
         if (gcpu >= 0 && gcpu < 4)
            (void)ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << (unsigned)gcpu));
      }
#endif
   }
   fprintf(stderr, "gsl_shim: gsl_context_create(dev=%u, type=%u, aflags=0x%x -> qflags=0x%x) -> ctx=%u\n",
           dev, type, flags, qflags, ctx);
   return ctx;
}

static int shim_gsl_context_destroy(uint32_t dev, uint32_t ctx)
{
   gsl_subq_drain();
   gsl_subq_track_ctx(ctx, 0);
   if (g_gsl_trace)
      fprintf(stderr, "gsl_shim: gsl_context_destroy(dev=%u, ctx=%u)\n", dev, ctx);
   return q_context_destroy ? q_context_destroy(dev, ctx) : 0;
}

static int shim_gsl_context_bindgmemshadow(uint32_t dev, uint32_t ctx,
                                           const void *gmem_desc,
                                           uint32_t sx, uint32_t sy,
                                           const void *shadow_buf, uint32_t buf_id)
{
   if (q_context_bindgmemshadow)
      return q_context_bindgmemshadow(dev, ctx, gmem_desc, sx, sy, shadow_buf, buf_id);
   return 0;
}

static int shim_gsl_context_setbinbaseoffset(uint32_t dev, uint32_t ctx, uint32_t off)
{
   if (q_context_setbinbaseoffset)
      return q_context_setbinbaseoffset(dev, ctx, off);
   return 0;
}

static int shim_gsl_memory_alloc_pure(uint32_t size, uint32_t flags,
                                      android_gsl_memdesc_t *out_md)
{
   if (!out_md || !q_memory_alloc_pure)
      return -1;
   memset(out_md, 0, sizeof(*out_md));
   uint32_t aligned_sz = (size + 4095u) & ~4095u;
   if (aligned_sz == 0)
      aligned_sz = 4096u;
   uint32_t qflags = translate_alloc_flags(flags);

   qnx_gsl_memdesc32_t qmd;
   memset(&qmd, 0, sizeof(qmd));
   uint64_t t0 = g_gsl_stats ? gsl_now_us() : 0;
   int rc = q_memory_alloc_pure(aligned_sz, qflags, &qmd);
   if (g_gsl_stats) {
      uint64_t t1 = gsl_now_us();
      g_stats.alloc_cnt++;
      g_stats.alloc_us += (t1 - t0);
   }
   if (rc != 0) {
      fprintf(stderr, "gsl_shim: gsl_memory_alloc_pure(sz=%u, aflags=0x%x, qflags=0x%x) FAILED rc=%d\n",
              aligned_sz, flags, qflags, rc);
      return rc;
   }
   if (!gsl_md_insert(&qmd)) {
      fprintf(stderr, "gsl_shim: gsl_md_insert OOM/invalid (host=0x%x gpu=0x%llx)\n",
              qmd.hostptr, (unsigned long long)qmd.gpuaddr);
      if (q_memory_free_pure)
         q_memory_free_pure(&qmd);
      return -4;
   }
   out_md->hostptr  = (void *)(uintptr_t)qmd.hostptr;
   out_md->gpuaddr  = qmd.gpuaddr;
   out_md->size     = aligned_sz;
   out_md->flags    = flags;
   out_md->priv_id  = 0;
   out_md->mmapsize = (uint32_t)qmd.size;
   if (g_gsl_trace) {
      fprintf(stderr, "gsl_shim: alloc sz=%u aflags=0x%x -> host=%p gpu=0x%llx\n",
              aligned_sz, flags, out_md->hostptr, (unsigned long long)out_md->gpuaddr);
   }
   return 0;
}

static int shim_gsl_memory_free_pure(android_gsl_memdesc_t *md)
{
   if (!md || (!md->hostptr && !md->gpuaddr) || !q_memory_free_pure)
      return 0;
   qnx_gsl_memdesc32_t qmd;
   if (!gsl_md_lookup(md, &qmd, 1)) {
      if (g_gsl_trace) {
         fprintf(stderr, "gsl_shim: free_pure untracked/double-free host=%p gpu=0x%llx\n",
                 md->hostptr, (unsigned long long)md->gpuaddr);
      }
      memset(md, 0, sizeof(*md));
      return 0;
   }
   gsl_subq_drain();
   uint64_t t0 = g_gsl_stats ? gsl_now_us() : 0;
   int rc = q_memory_free_pure(&qmd);
   if (g_gsl_stats) {
      g_stats.free_cnt++;
      g_stats.free_us += (gsl_now_us() - t0);
   }
   memset(md, 0, sizeof(*md));
   return rc;
}

static int shim_gsl_command_freememontimestamp_pure(uint32_t dev, uint32_t ctx,
                                                    android_gsl_memdesc_t *md,
                                                    uint32_t ts, uint32_t ts_type)
{
   if (!md || (!md->hostptr && !md->gpuaddr))
      return 0;
   qnx_gsl_memdesc32_t qmd;
   if (!gsl_md_lookup(md, &qmd, 1)) {
      if (g_gsl_trace) {
         fprintf(stderr, "gsl_shim: freememts untracked/double-free host=%p gpu=0x%llx\n",
                 md->hostptr, (unsigned long long)md->gpuaddr);
      }
      memset(md, 0, sizeof(*md));
      return 0;
   }
   if (g_subq.started && g_subq.pending_count > 0) {
      pthread_mutex_lock(&g_subq.mtx);
      int pending = gsl_subq_ts_pending_locked(ctx, ts);
      pthread_mutex_unlock(&g_subq.mtx);
      if (pending)
         gsl_subq_drain();
   }
   int rc = 0;
   uint64_t t0 = g_gsl_stats ? gsl_now_us() : 0;
   if (q_command_freememontimestamp_pure) {
      rc = q_command_freememontimestamp_pure(dev, ctx, &qmd, ts, ts_type);
   } else {
      if (q_command_waittimestamp)
         q_command_waittimestamp(dev, ctx, ts, 5000);
      if (q_memory_free_pure)
         rc = q_memory_free_pure(&qmd);
   }
   if (g_gsl_stats) {
      g_stats.freememts_cnt++;
      g_stats.freememts_us += (gsl_now_us() - t0);
   }
   memset(md, 0, sizeof(*md));
   return rc;
}

static int shim_gsl_memory_cacheoperation(android_gsl_memdesc_t *md,
                                          uint32_t offsetbytes,
                                          uint32_t sizebytes,
                                          uint32_t operation)
{
   if (!md || (!md->hostptr && !md->gpuaddr) || !q_memory_cacheoperation)
      return 0;
   uint32_t acache = md->flags & 0x0c000000u;
   if (acache == 0x00000000u || acache == 0x04000000u) {
      /* WC / UC mappings are not in CPU L1/L2 cache; drain write buffer only. */
      GSL_ARM_DSB();
      return 0;
   }
   qnx_gsl_memdesc32_t qmd;
   if (!gsl_md_lookup(md, &qmd, 0))
      android_to_qnx_md(md, &qmd);
   uint64_t t0 = g_gsl_stats ? gsl_now_us() : 0;
   int rc = q_memory_cacheoperation(&qmd, offsetbytes, sizebytes, operation & 3u);
   if (g_gsl_stats) {
      g_stats.cacheop_cnt++;
      g_stats.cacheop_us += (gsl_now_us() - t0);
   }
   return rc;
}

static int shim_gsl_memory_read(const android_gsl_memdesc_t *md, void *dst,
                                uint32_t sizebytes, uint32_t offsetbytes)
{
   if (!md || !md->hostptr || !dst)
      return -1;
   qnx_neon_memcpy(dst, (const uint8_t *)md->hostptr + offsetbytes, sizebytes);
   return 0;
}

static int shim_gsl_memory_write(const android_gsl_memdesc_t *md, const void *src,
                                 uint32_t sizebytes, uint32_t offsetbytes)
{
   if (!md || !md->hostptr || !src)
      return -1;
   qnx_neon_memcpy((uint8_t *)md->hostptr + offsetbytes, src, sizebytes);
   return 0;
}

static int shim_gsl_memory_set(const android_gsl_memdesc_t *md, uint32_t offsetbytes,
                               uint32_t value, uint32_t sizebytes)
{
   if (!md || !md->hostptr)
      return -1;
   qnx_neon_memset((uint8_t *)md->hostptr + offsetbytes, (int)(value & 0xffu), sizebytes);
   return 0;
}

static int shim_gsl_memory_copy(const android_gsl_memdesc_t *dst,
                                const android_gsl_memdesc_t *src,
                                uint32_t dst_off, uint32_t src_off, uint32_t sizebytes)
{
   if (!dst || !dst->hostptr || !src || !src->hostptr)
      return -1;
   qnx_neon_memcpy((uint8_t *)dst->hostptr + dst_off,
                   (const uint8_t *)src->hostptr + src_off, sizebytes);
   return 0;
}

static int shim_gsl_memory_read_multiple(void *dst, const android_gsl_memdesc_t *md,
                                         uint32_t src_stride, uint32_t dst_stride,
                                         uint32_t sizebytes, uint32_t count,
                                         uint32_t src_off)
{
   if (!dst || !md || !md->hostptr)
      return -1;
   uint8_t *d = (uint8_t *)dst;
   const uint8_t *s = (const uint8_t *)md->hostptr + src_off;
   for (uint32_t i = 0; i < count; i++) {
      qnx_neon_memcpy(d, s, sizebytes);
      d += dst_stride;
      s += src_stride;
   }
   return 0;
}

static int shim_gsl_memory_write_multiple(const android_gsl_memdesc_t *md,
                                          const void *src,
                                          uint32_t src_stride, uint32_t dst_stride,
                                          uint32_t sizebytes, uint32_t count,
                                          uint32_t dst_off)
{
   if (!src || !md || !md->hostptr)
      return -1;
   uint8_t *d = (uint8_t *)md->hostptr + dst_off;
   const uint8_t *s = (const uint8_t *)src;
   for (uint32_t i = 0; i < count; i++) {
      qnx_neon_memcpy(d, s, sizebytes);
      s += src_stride;
      d += dst_stride;
   }
   return 0;
}

static int shim_gsl_memory_copy_multiple(const android_gsl_memdesc_t *dst,
                                         const android_gsl_memdesc_t *src,
                                         uint32_t dst_stride, uint32_t src_stride,
                                         uint32_t sizebytes, uint32_t count,
                                         uint32_t dst_off, uint32_t src_off)
{
   if (!dst || !dst->hostptr || !src || !src->hostptr)
      return -1;
   uint8_t *d = (uint8_t *)dst->hostptr + dst_off;
   const uint8_t *s = (const uint8_t *)src->hostptr + src_off;
   for (uint32_t i = 0; i < count; i++) {
      qnx_neon_memcpy(d, s, sizebytes);
      d += dst_stride;
      s += src_stride;
   }
   return 0;
}

static int shim_gsl_memory_getinfo(void *info)
{
   if (!info)
      return -1;
   memset(info, 0, 4);
   if (q_memory_getinfo)
      return q_memory_getinfo(info);
   return 0;
}

static int shim_gsl_memory_notify(const android_gsl_memdesc_t *md,
                                  uint32_t off, uint32_t sz)
{
   (void)md; (void)off; (void)sz;
   return 0;
}

static int shim_gsl_command_issueib_sync(uint32_t dev, uint32_t ctx,
                                         const android_gsl_ibdesc_t *aibs,
                                         uint32_t num_ibs,
                                         uint32_t *timestamp,
                                         uint32_t flags,
                                         void *syncobj)
{
   if (!q_command_issueib_sync)
      return -1;

   if (syncobj)
      shim_gsl_syncobj_wait(syncobj, 5000);

   /* Convert Android 24B gsl_ibdesc_t -> QNX 16B qnx_gsl_direct_ib32_t,
    * filtering out GSL_CMDBATCH_FLAG_MEMLIST alloc-list entries ((flags&1) && (ctrl&3)!=0). */
   qnx_gsl_direct_ib32_t stack_ibs[32];
   qnx_gsl_direct_ib32_t *qibs = stack_ibs;
   if (num_ibs > 32) {
      qibs = (qnx_gsl_direct_ib32_t *)malloc(num_ibs * sizeof(*qibs));
      if (!qibs)
         return -4;
   }

   uint32_t qcount = 0;
   uint64_t sum_dw = 0;
   for (uint32_t i = 0; i < num_ibs; i++) {
      if ((flags & 1u) && ((aibs[i].ctrl & 3u) != 0))
         continue;
      if (aibs[i].sizedwords == 0)
         continue;
      qibs[qcount].gpuaddr_lo = aibs[i].gpuaddr_lo;
      qibs[qcount].gpuaddr_hi_or_pad = 0;
      qibs[qcount].sizedwords = aibs[i].sizedwords;
      qibs[qcount].ctrl_or_reserved = 0;
      sum_dw += aibs[i].sizedwords;
      qcount++;
   }

   /* Clear MEMLIST flag (bit 0) since alloc-list entries were filtered out */
   uint32_t qflags = flags & ~1u;
   GSL_ARM_DSB();

   uint64_t t0 = g_gsl_stats ? gsl_now_us() : 0;
   int rc = 0;

   if (timestamp && gsl_subq_is_user_ts_ctx(ctx)) {
      if (qcount == 0) {
         pthread_mutex_lock(&g_subq.mtx);
         *timestamp = gsl_subq_alloc_ts_locked(ctx, *timestamp, 0);
         pthread_mutex_unlock(&g_subq.mtx);
         if (qibs != stack_ibs) free(qibs);
         return 0;
      }
      qnx_gsl_direct_ib32_t *heap_copy = NULL;
      if (qcount > GSL_SUBQ_INLINE_IBS) {
         heap_copy = (qnx_gsl_direct_ib32_t *)malloc(qcount * sizeof(*heap_copy));
         if (!heap_copy) {
            if (qibs != stack_ibs) free(qibs);
            return -4;
         }
         memcpy(heap_copy, qibs, qcount * sizeof(*heap_copy));
      }
      pthread_mutex_lock(&g_subq.mtx);
      while ((g_subq.tail - g_subq.head) >= GSL_SUBQ_SIZE) {
         g_subq.prod_sleeping++;
         pthread_cond_wait(&g_subq.prod_cond, &g_subq.mtx);
         g_subq.prod_sleeping--;
      }
      uint32_t assigned_ts = gsl_subq_alloc_ts_locked(ctx, *timestamp, qcount);
      *timestamp = assigned_ts;
      gsl_subq_item_t *slot = &g_subq.ring[g_subq.tail % GSL_SUBQ_SIZE];
      slot->dev = dev;
      slot->ctx = ctx;
      slot->ts  = assigned_ts;
      slot->qflags = qflags;
      slot->qcount = qcount;
      slot->heap_ibs = heap_copy;
      if (!heap_copy && qcount > 0)
         memcpy(slot->inline_ibs, qibs, qcount * sizeof(qnx_gsl_direct_ib32_t));
      g_subq.tail++;
      g_subq.enq_seq++;
      __sync_add_and_fetch(&g_subq.pending_count, 1u);
      if (g_gsl_stats) {
         uint64_t t1 = gsl_now_us();
         g_stats.issueib_cnt++;
         g_stats.issueib_us += (t1 - t0);
         g_stats.total_qibs += qcount;
         g_stats.total_dwords += sum_dw;
      }
      /* Only call SyncCondvarSignal kernel call when worker is actually asleep */
      if (g_subq.worker_sleeping > 0)
         pthread_cond_signal(&g_subq.cond);
      pthread_mutex_unlock(&g_subq.mtx);
   } else {
      gsl_subq_drain();
      rc = q_command_issueib_sync(dev, ctx, qibs, qcount, timestamp, qflags, NULL);
      if (g_gsl_stats) {
         uint64_t t1 = gsl_now_us();
         g_stats.issueib_cnt++;
         g_stats.issueib_us += (t1 - t0);
         g_stats.ipc_cnt++;
         g_stats.ipc_us += (t1 - t0);
         g_stats.total_qibs += qcount;
         g_stats.total_dwords += sum_dw;
         gsl_stats_maybe_print(t1);
      }
   }
   if (g_gsl_trace || rc != 0) {
      fprintf(stderr,
              "gsl_shim: issueib_sync(dev=%u ctx=%u aibs=%u->qibs=%u aflags=0x%x ts=%u) rc=%d\n",
              dev, ctx, num_ibs, qcount, flags, timestamp ? *timestamp : 0, rc);
   }

   if (qibs != stack_ibs)
      free(qibs);
   return rc;
}

static int shim_gsl_command_readtimestamp(uint32_t dev, uint32_t ctx,
                                          uint32_t type, uint32_t *ts)
{
   if (type == 1 /* GSL_TIMESTAMP_QUEUED */)
      gsl_subq_drain();
   return q_command_readtimestamp ? q_command_readtimestamp(dev, ctx, type, ts) : -1;
}

static int shim_gsl_command_waittimestamp(uint32_t dev, uint32_t ctx,
                                          uint32_t ts, uint32_t timeout_ms)
{
   if (!q_command_waittimestamp)
      return 0;
   gsl_subq_drain();
   uint64_t t0 = g_gsl_stats ? gsl_now_us() : 0;
   int rc = q_command_waittimestamp(dev, ctx, ts, timeout_ms);
   if (g_gsl_stats) {
      uint64_t t1 = gsl_now_us();
      g_stats.wait_cnt++;
      g_stats.wait_us += (t1 - t0);
      gsl_stats_maybe_print(t1);
   }
   return rc;
}

static int shim_gsl_command_checktimestamp(uint32_t dev, uint32_t ctx,
                                           uint32_t ts, uint32_t type)
{
   if (g_subq.started) {
      /* Fast lock-free/brief check: if ts hasn't even been submitted to GSLKernel yet,
       * it cannot be retired (type=2). If type=1 (QUEUED), drain first. */
      if (type == 1) {
         gsl_subq_drain();
      } else if (g_subq.pending_count > 0) {
         pthread_mutex_lock(&g_subq.mtx);
         int pending = gsl_subq_ts_pending_locked(ctx, ts);
         pthread_mutex_unlock(&g_subq.mtx);
         if (pending)
            return 0;
      }
   }
   /* QNX libGSLUser gsl_command_checktimestamp hardcodes ts_id=2 (RETIRED), so
    * use readtimestamp for QUEUED (type=1) queries to preserve exact semantics. */
   if (type == 2 && q_command_checktimestamp)
      return q_command_checktimestamp(dev, ctx, ts, type);
   uint32_t cur = 0;
   if (q_command_readtimestamp && q_command_readtimestamp(dev, ctx, type, &cur) == 0)
      return ((int32_t)(cur - ts) >= 0) ? 1 : 0;
   return 1;
}

static int shim_gsl_command_resetstatus(uint32_t dev, uint32_t *status)
{
   (void)dev;
   if (status)
      *status = 0;
   return 0;
}

static int shim_gsl_command_insertfence(uint32_t dev, uint32_t ctx, void *syncobj)
{
   (void)dev; (void)ctx;
   return shim_gsl_syncobj_wait(syncobj, 5000);
}

static int shim_gsl_timestamp_cmp(uint32_t a, uint32_t b)
{
   if (a == b)
      return 0;
   int32_t diff = (int32_t)(a - b);
   return (diff > 0) ? 1 : -1;
}

/* Optional/stubbed GSL diagnostics & power helpers */
static int shim_gsl_perfcounter_select(void) { return -1; }
static int shim_gsl_perfcounter_deselect(void) { return 0; }
static int shim_gsl_perfcounter_read(void) { return -1; }
static int shim_gsl_set_constraint(uint32_t dev, uint32_t c, void *data) { (void)dev; (void)c; (void)data; return 0; }
static int shim_gsl_set_pwrctrl(uint32_t dev, uint32_t s) { (void)dev; (void)s; return 0; }
static int shim_gsl_cffdump_surface_params_write(void) { return 0; }
static int shim_gsl_cffdump_writeverifyfile(void) { return 0; }

/* =========================================================================
 * Qualcomm OS abstraction layer (os_* functions from Android libgsl.so)
 * ========================================================================= */
static void *shim_os_mutex_create(const char *name)
{
   (void)name;
   pthread_mutex_t *m = (pthread_mutex_t *)calloc(1, sizeof(*m));
   if (!m)
      return NULL;
   pthread_mutexattr_t attr;
   pthread_mutexattr_init(&attr);
   /* Android libgsl os_mutex_create ALWAYS sets PTHREAD_MUTEX_RECURSIVE! */
   pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
   if (pthread_mutex_init(m, &attr) != 0) {
      pthread_mutexattr_destroy(&attr);
      free(m);
      return NULL;
   }
   pthread_mutexattr_destroy(&attr);
   return m;
}

static void *shim_os_mutex_open(const char *name)
{
   (void)name;
   return NULL; /* Android libgsl os_mutex_open always returns 0 */
}

static int shim_os_mutex_free(void *m)
{
   if (!m)
      return 0;
   pthread_mutex_destroy((pthread_mutex_t *)m);
   free(m);
   return 0;
}

static int shim_os_mutex_lock(void *m)
{
   return m ? pthread_mutex_lock((pthread_mutex_t *)m) : 0;
}

static int shim_os_mutex_unlock(void *m)
{
   return m ? pthread_mutex_unlock((pthread_mutex_t *)m) : 0;
}

static void *shim_os_createSemaphore(void)
{
   sem_t *s = (sem_t *)calloc(1, sizeof(*s));
   if (!s)
      return NULL;
   if (sem_init(s, 0, 0) != 0) {
      free(s);
      return NULL;
   }
   return s;
}

static void shim_os_deleteSemaphore(void *s)
{
   if (!s)
      return;
   sem_destroy((sem_t *)s);
   free(s);
}

static int shim_os_postSemaphore(void *s)
{
   return s ? sem_post((sem_t *)s) : -1;
}

static int shim_os_waitOnSemaphore(void *s)
{
   if (!s)
      return -1;
   int rc;
   while ((rc = sem_wait((sem_t *)s)) != 0 && errno == EINTR)
      ;
   return rc;
}

static int shim_os_timedWaitOnSemaphore(void *s, int timeout_sec)
{
   if (!s)
      return -1;
   struct timespec ts;
   clock_gettime(CLOCK_REALTIME, &ts);
   ts.tv_sec += timeout_sec;
   return sem_timedwait((sem_t *)s, &ts);
}

typedef struct {
   void (*fn)(void *);
   void *arg;
   volatile int started;
   uint32_t tid;
} os_thread_trampoline_t;

static void *os_thread_trampoline(void *p)
{
   os_thread_trampoline_t *t = (os_thread_trampoline_t *)p;
   void (*fn)(void *) = t->fn;
   void *arg = t->arg;
   t->tid = (uint32_t)(uintptr_t)pthread_self();
   __sync_synchronize();
   t->started = 1;
   fn(arg);
   return NULL;
}

static void *shim_os_thread_create(void (*fn)(void *), void *arg, uint32_t *out_tid)
{
   pthread_t *th = (pthread_t *)calloc(1, sizeof(*th));
   if (!th)
      return NULL;
   os_thread_trampoline_t tr = { fn, arg, 0, 0 };
   sigset_t old_sigs;
   gsl_mask_async_signals(&old_sigs);
   int rc = pthread_create(th, NULL, os_thread_trampoline, &tr);
   pthread_sigmask(SIG_SETMASK, &old_sigs, NULL);
   if (rc != 0) {
      free(th);
      return NULL;
   }
   while (!tr.started)
      usleep(1000);
   if (out_tid)
      *out_tid = tr.tid;
   return th;
}

static void shim_os_thread_destroy(void *th)
{
   if (!th)
      return;
   pthread_join(*(pthread_t *)th, NULL);
   free(th);
}

static void shim_os_thread_exit(void)
{
   pthread_exit(NULL);
}

static uint32_t shim_os_thread_getid(void)
{
   return (uint32_t)(uintptr_t)pthread_self();
}

static int shim_os_tls_alloc(void)
{
   pthread_key_t k;
   if (pthread_key_create(&k, NULL) != 0)
      return -1;
   return (int)k + 1; /* Android libgsl returns key + 1 */
}

static int shim_os_tls_free(int key)
{
   if (key <= 0)
      return -1;
   return pthread_key_delete((pthread_key_t)(key - 1)) == 0 ? 0 : -1;
}

static int shim_os_tls_write(int key, void *val)
{
   if (key <= 0)
      return -1;
   return pthread_setspecific((pthread_key_t)(key - 1), val) == 0 ? 0 : -1;
}

static void *shim_os_nameshare_malloc(size_t size, const char *name, int zero)
{
   (void)name;
   return zero ? calloc(size ? size : 1, 1) : malloc(size ? size : 1);
}

static void *shim_os_nameshare_map(const char *name, void *ptr)
{
   (void)name;
   return ptr;
}

static void shim_os_nameshare_free(void *ptr)
{
   free(ptr);
}

static int64_t shim_os_timestamp(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void shim_os_currenttime(int *h, int *m, int *s, int *ms)
{
   struct timeval tv;
   gettimeofday(&tv, NULL);
   struct tm tm_now;
   localtime_r(&tv.tv_sec, &tm_now);
   if (h) *h = tm_now.tm_hour;
   if (m) *m = tm_now.tm_min;
   if (s) *s = tm_now.tm_sec;
   if (ms) *ms = (int)(tv.tv_usec / 1000);
}

static void shim_gfx_os_sleep(int ms)
{
   if (ms > 0)
      usleep((useconds_t)ms * 1000u);
}

static int shim_os_interlock_incr(int *p)
{
   return __sync_add_and_fetch(p, 1);
}

static int shim_os_memcmp(const void *a, const void *b, size_t n)
{
   return memcmp(a, b, n);
}

static int shim_os_process_getid(void)
{
   return (int)getpid();
}

static const char *shim_os_process_getname(void)
{
   return "qnx_adreno_shim";
}

static int shim_os_get_cpu_count(void) { return 4; }
static int shim_os_get_online_cpus(void) { return 4; }
static int shim_os_set_cpu_affinity(uint32_t mask) { (void)mask; return 0; }
static void shim_os_enable_memoryleakcheck(int en) { (void)en; }
static void shim_os_exit(int code) { exit(code); }
static int shim_os_log(const char *msg) { (void)msg; return 0; }
static uint32_t shim_os_log_get_flags(void) { return 0; }
static void shim_os_logsystem(const char *fmt, ...) { (void)fmt; }

/* Program binary / EGL blob cache compression: verified via Ghidra
 * (core_glLinkProgram 0x69b88 + FUN_00069754) that libGLESv2_adreno.so does
 * NOT check return values of os_compress/os_uncompress and allocates dst with
 * src_len + 0x200 bytes. Identity copy is 100% symmetric and zero-overhead. */
static int shim_os_compress(void *dst, size_t *dst_len, const void *src, size_t src_len)
{
   if (!dst || !dst_len || !src || *dst_len < src_len)
      return -1;
   qnx_neon_memcpy(dst, src, src_len);
   *dst_len = src_len;
   return 0;
}

static int shim_os_uncompress(void *dst, size_t *dst_len, const void *src, size_t src_len)
{
   if (!dst || !dst_len || !src || *dst_len < src_len)
      return -1;
   qnx_neon_memcpy(dst, src, src_len);
   *dst_len = src_len;
   return 0;
}

static void *shim_os_lib_map(const char *name)
{
   if (g_gsl_trace)
      fprintf(stderr, "gsl_shim: os_lib_map('%s')\n", name ? name : "(null)");
   if (g_lib_map_hook)
      return g_lib_map_hook(name);
   return NULL;
}

static void *shim_os_lib_getaddr(void *handle, const char *sym)
{
   if (g_gsl_trace)
      fprintf(stderr, "gsl_shim: os_lib_getaddr(%p, '%s')\n", handle, sym ? sym : "(null)");
   if (g_lib_getaddr_hook)
      return g_lib_getaddr_hook(handle, sym);
   return NULL;
}

static int shim_os_lib_unmap(void *handle)
{
   if (g_lib_unmap_hook)
      return g_lib_unmap_hook(handle);
   return 0;
}

/* =========================================================================
 * Init & symbol table
 * ========================================================================= */
int gsl_shim_init(void)
{
   init_panel_settings_defaults();
   g_gsl_trace = (getenv("QFD_GSL_TRACE") != NULL);
   g_gsl_stats = (getenv("QFD_GSL_STATS") != NULL);
   const char *ndcvs = getenv("QFD_NO_DCVS_MSG");
   g_no_dcvs_msg = (ndcvs && strcmp(ndcvs, "1") == 0);

   if (g_qnx_gsl_dl)
      return 0;

   g_qnx_gsl_dl = dlopen("libGSLUser.so", RTLD_LAZY | RTLD_GLOBAL);
   if (!g_qnx_gsl_dl)
      g_qnx_gsl_dl = dlopen("/usr/lib/libGSLUser.so", RTLD_LAZY | RTLD_GLOBAL);
   if (!g_qnx_gsl_dl)
      g_qnx_gsl_dl = dlopen("/lib/libGSLUser.so", RTLD_LAZY | RTLD_GLOBAL);
   if (!g_qnx_gsl_dl) {
      fprintf(stderr, "gsl_shim: dlopen(libGSLUser.so) failed: %s\n", dlerror());
      return -1;
   }

#define LOAD_Q(name) do { \
   q_##name = dlsym(g_qnx_gsl_dl, "gsl_" #name); \
   if (!q_##name) \
      fprintf(stderr, "gsl_shim: WARN missing QNX symbol gsl_%s\n", #name); \
} while (0)

   LOAD_Q(library_open);
   LOAD_Q(library_close);
   LOAD_Q(device_open);
   LOAD_Q(device_close);
   LOAD_Q(device_getinfo);
   LOAD_Q(device_send_swap_buffer_msg);
   LOAD_Q(context_create);
   LOAD_Q(context_destroy);
   LOAD_Q(memory_alloc_pure);
   LOAD_Q(memory_free_pure);
   LOAD_Q(memory_cacheoperation);
   LOAD_Q(command_issueib_sync);
   LOAD_Q(command_readtimestamp);
   LOAD_Q(command_waittimestamp);
   LOAD_Q(command_checktimestamp);
   LOAD_Q(command_freememontimestamp_pure);
   LOAD_Q(context_bindgmemshadow);
   LOAD_Q(context_setbinbaseoffset);
   LOAD_Q(memory_getinfo);
   LOAD_Q(smmu_map);
   LOAD_Q(smmu_unmap);
#undef LOAD_Q

   if (!q_library_open || !q_device_open || !q_memory_alloc_pure ||
       !q_command_issueib_sync || !q_context_create) {
      fprintf(stderr, "gsl_shim: required QNX GSL symbols missing!\n");
      return -1;
   }
   return 0;
}

int gsl_shim_smmu_map(void *vaddr, uint32_t size, uint32_t *gpuaddr_out, uint32_t flags)
{
   if (!q_smmu_map || !vaddr || !gpuaddr_out)
      return -1;
   return q_smmu_map(vaddr, size, 0u, 0u, gpuaddr_out, flags);
}

int gsl_shim_smmu_unmap(uint32_t gpuaddr, uint32_t size, uint32_t flags)
{
   if (!q_smmu_unmap || !gpuaddr)
      return 0;
   return q_smmu_unmap(gpuaddr, size, flags);
}

int gsl_shim_send_swap_buffer_msg(int swap_interval)
{
   if (g_no_dcvs_msg || !q_device_send_swap_buffer_msg)
      return 0;
   return q_device_send_swap_buffer_msg(swap_interval);
}

typedef struct {
   const char *name;
   void *addr;
} gsl_sym_entry_t;

#define GSYM(n, fn) { n, (void *)(uintptr_t)(fn) }

static const gsl_sym_entry_t g_gsl_syms[] = {
   /* Data globals */
   GSYM("g_alogDebugMask", &g_shim_alog_debug_mask),
   GSYM("gsllib", g_shim_gsllib),

   /* Panel settings */
   GSYM("get_panel_settings", shim_get_panel_settings),
   GSYM("set_hw_specific_panel_settings", shim_set_hw_specific_panel_settings),

   /* Core GSL API */
   GSYM("gsl_library_open", shim_gsl_library_open),
   GSYM("gsl_library_close", shim_gsl_library_close),
   GSYM("gsl_device_open", shim_gsl_device_open),
   GSYM("gsl_device_close", shim_gsl_device_close),
   GSYM("gsl_device_getinfo", shim_gsl_device_getinfo),
   GSYM("gsl_device_setpowerstate", shim_gsl_device_setpowerstate),
   GSYM("gsl_context_create", shim_gsl_context_create),
   GSYM("gsl_context_destroy", shim_gsl_context_destroy),
   GSYM("gsl_context_bindgmemshadow", shim_gsl_context_bindgmemshadow),
   GSYM("gsl_context_setbinbaseoffset", shim_gsl_context_setbinbaseoffset),
   GSYM("gsl_memory_alloc_pure", shim_gsl_memory_alloc_pure),
   GSYM("gsl_memory_free_pure", shim_gsl_memory_free_pure),
   GSYM("gsl_memory_cacheoperation", shim_gsl_memory_cacheoperation),
   GSYM("gsl_memory_read", shim_gsl_memory_read),
   GSYM("gsl_memory_write", shim_gsl_memory_write),
   GSYM("gsl_memory_set", shim_gsl_memory_set),
   GSYM("gsl_memory_copy", shim_gsl_memory_copy),
   GSYM("gsl_memory_read_multiple", shim_gsl_memory_read_multiple),
   GSYM("gsl_memory_write_multiple", shim_gsl_memory_write_multiple),
   GSYM("gsl_memory_copy_multiple", shim_gsl_memory_copy_multiple),
   GSYM("gsl_memory_getinfo", shim_gsl_memory_getinfo),
   GSYM("gsl_memory_notify", shim_gsl_memory_notify),
   GSYM("gsl_command_issueib_sync", shim_gsl_command_issueib_sync),
   GSYM("gsl_command_readtimestamp", shim_gsl_command_readtimestamp),
   GSYM("gsl_command_waittimestamp", shim_gsl_command_waittimestamp),
   GSYM("gsl_command_checktimestamp", shim_gsl_command_checktimestamp),
   GSYM("gsl_command_resetstatus", shim_gsl_command_resetstatus),
   GSYM("gsl_command_freememontimestamp_pure", shim_gsl_command_freememontimestamp_pure),
   GSYM("gsl_command_insertfence", shim_gsl_command_insertfence),
   GSYM("gsl_timestamp_cmp", shim_gsl_timestamp_cmp),

   /* User-space sync objects */
   GSYM("gsl_syncobj_create", shim_gsl_syncobj_create),
   GSYM("gsl_syncobj_clone", shim_gsl_syncobj_clone),
   GSYM("gsl_syncobj_destroy", shim_gsl_syncobj_destroy),
   GSYM("gsl_syncobj_merge", shim_gsl_syncobj_merge),
   GSYM("gsl_syncobj_wait", shim_gsl_syncobj_wait),
   GSYM("gsl_syncobj_create_from_fd", shim_gsl_syncobj_create_from_fd),
   GSYM("gsl_syncobj_dup_fd", shim_gsl_syncobj_dup_fd),

   /* Optional/stubbed GSL APIs */
   GSYM("gsl_perfcounter_select", shim_gsl_perfcounter_select),
   GSYM("gsl_perfcounter_deselect", shim_gsl_perfcounter_deselect),
   GSYM("gsl_perfcounter_read", shim_gsl_perfcounter_read),
   GSYM("gsl_set_constraint", shim_gsl_set_constraint),
   GSYM("gsl_set_pwrctrl", shim_gsl_set_pwrctrl),
   GSYM("gsl_cffdump_surface_params_write", shim_gsl_cffdump_surface_params_write),
   GSYM("gsl_cffdump_writeverifyfile", shim_gsl_cffdump_writeverifyfile),

   /* Qualcomm OS layer */
   GSYM("os_mutex_create", shim_os_mutex_create),
   GSYM("os_mutex_open", shim_os_mutex_open),
   GSYM("os_mutex_free", shim_os_mutex_free),
   GSYM("os_mutex_lock", shim_os_mutex_lock),
   GSYM("os_mutex_unlock", shim_os_mutex_unlock),
   GSYM("os_createSemaphore", shim_os_createSemaphore),
   GSYM("os_deleteSemaphore", shim_os_deleteSemaphore),
   GSYM("os_postSemaphore", shim_os_postSemaphore),
   GSYM("os_waitOnSemaphore", shim_os_waitOnSemaphore),
   GSYM("os_timedWaitOnSemaphore", shim_os_timedWaitOnSemaphore),
   GSYM("os_thread_create", shim_os_thread_create),
   GSYM("os_thread_destroy", shim_os_thread_destroy),
   GSYM("os_thread_exit", shim_os_thread_exit),
   GSYM("os_thread_getid", shim_os_thread_getid),
   GSYM("os_tls_alloc", shim_os_tls_alloc),
   GSYM("os_tls_free", shim_os_tls_free),
   GSYM("os_tls_write", shim_os_tls_write),
   GSYM("os_nameshare_malloc", shim_os_nameshare_malloc),
   GSYM("os_nameshare_map", shim_os_nameshare_map),
   GSYM("os_nameshare_free", shim_os_nameshare_free),
   GSYM("os_timestamp", shim_os_timestamp),
   GSYM("os_currenttime", shim_os_currenttime),
   GSYM("gfx_os_sleep", shim_gfx_os_sleep),
   GSYM("os_interlock_incr", shim_os_interlock_incr),
   GSYM("os_memcmp", shim_os_memcmp),
   GSYM("os_process_getid", shim_os_process_getid),
   GSYM("os_process_getname", shim_os_process_getname),
   GSYM("os_get_cpu_count", shim_os_get_cpu_count),
   GSYM("os_get_online_cpus", shim_os_get_online_cpus),
   GSYM("os_set_cpu_affinity", shim_os_set_cpu_affinity),
   GSYM("os_enable_memoryleakcheck", shim_os_enable_memoryleakcheck),
   GSYM("os_exit", shim_os_exit),
   GSYM("os_log", shim_os_log),
   GSYM("os_log_get_flags", shim_os_log_get_flags),
   GSYM("os_logsystem", shim_os_logsystem),
   GSYM("os_compress", shim_os_compress),
   GSYM("os_uncompress", shim_os_uncompress),
   GSYM("os_lib_map", shim_os_lib_map),
   GSYM("os_lib_getaddr", shim_os_lib_getaddr),
   GSYM("os_lib_unmap", shim_os_lib_unmap),
};

void *gsl_shim_resolve(const char *name)
{
   if (!name)
      return NULL;
   const size_t n = sizeof(g_gsl_syms) / sizeof(g_gsl_syms[0]);
   for (size_t i = 0; i < n; i++) {
      if (strcmp(g_gsl_syms[i].name, name) == 0)
         return g_gsl_syms[i].addr;
   }
   return NULL;
}
