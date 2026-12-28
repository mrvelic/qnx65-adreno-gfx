/* Host-side unit & concurrency regression test for adreno-v127-shim/gsl_shim.c.
 *
 * Compiles directly against production gsl_shim.c on Linux x86_64/ARM64 under
 * AddressSanitizer + UndefinedBehaviorSanitizer with mocked QNX libGSLUser.so
 * function pointers — catches race conditions, timestamp bugs, coalescing
 * ordering bugs, memory leaks, and ABI translation regressions in <1 second.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Provide host substitutes for the ARMv7 NEON symbols used by gsl_shim.c */
void *qnx_neon_memcpy(void *dst, const void *src, size_t n) { return memcpy(dst, src, n); }
void *qnx_neon_memset(void *dst, int c, size_t n) { return memset(dst, c, n); }

/* Include production gsl_shim.c directly to test internal static helpers & worker */
#include "gsl_shim.c"

/* =========================================================================
 * Mock QNX GSLKernel-A320 backend
 * ========================================================================= */
#define MAX_RECORDED_IBS 8192

static struct {
   pthread_mutex_t mtx;
   pthread_cond_t  gate_cond;
   int gate_hold;          /* when 1, mock issueib blocks until released */
   int in_issueib;         /* >0 while worker is inside mock issueib */
   uint32_t ipc_calls;
   uint32_t ib_count;
   uint32_t ib_addrs[MAX_RECORDED_IBS];
   uint32_t ib_sizes[MAX_RECORDED_IBS];
   uint32_t last_flags;
   uint32_t queued_ts;
   uint32_t retired_ts;
   int auto_retire;
   uint32_t wait_calls;
   uint32_t wait_last_ts;
   uint32_t readts_calls;
   uint32_t checkts_calls;
   uint32_t alloc_calls;
   uint32_t cacheop_calls;
   uint32_t free_calls;
   uint32_t freememts_calls;
   uint32_t dcvs_calls;
   int dcvs_last_interval;
   qnx_gsl_memdesc32_t last_alloc_qmd;
   qnx_gsl_memdesc32_t last_cacheop_qmd;
   qnx_gsl_memdesc32_t last_free_qmd;
   qnx_gsl_memdesc32_t last_freememts_qmd;
} g_mock;

static void mock_reset(void)
{
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.gate_hold = 0;
   g_mock.in_issueib = 0;
   g_mock.ipc_calls = 0;
   g_mock.ib_count = 0;
   g_mock.last_flags = 0;
   g_mock.queued_ts = 0;
   g_mock.retired_ts = 0;
   g_mock.auto_retire = 1;
   g_mock.wait_calls = 0;
   g_mock.wait_last_ts = 0;
   g_mock.readts_calls = 0;
   g_mock.checkts_calls = 0;
   g_mock.alloc_calls = 0;
   g_mock.cacheop_calls = 0;
   g_mock.free_calls = 0;
   g_mock.freememts_calls = 0;
   g_mock.dcvs_calls = 0;
   g_mock.dcvs_last_interval = -999;
   memset(&g_mock.last_alloc_qmd, 0, sizeof(g_mock.last_alloc_qmd));
   memset(&g_mock.last_cacheop_qmd, 0, sizeof(g_mock.last_cacheop_qmd));
   memset(&g_mock.last_free_qmd, 0, sizeof(g_mock.last_free_qmd));
   memset(&g_mock.last_freememts_qmd, 0, sizeof(g_mock.last_freememts_qmd));
   pthread_mutex_unlock(&g_mock.mtx);
}

static int32_t mock_issueib_sync(qnx_gsl_handle32_t dev, qnx_gsl_handle32_t ctx,
                                 const qnx_gsl_direct_ib32_t *ibs, uint32_t n_ibs,
                                 uint32_t *ts, uint32_t flags, const void *syncobj)
{
   (void)dev; (void)ctx; (void)syncobj;
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.in_issueib++;
   pthread_cond_broadcast(&g_mock.gate_cond);
   while (g_mock.gate_hold)
      pthread_cond_wait(&g_mock.gate_cond, &g_mock.mtx);
   g_mock.ipc_calls++;
   g_mock.last_flags = flags;
   for (uint32_t i = 0; i < n_ibs; i++) {
      if (g_mock.ib_count < MAX_RECORDED_IBS) {
         g_mock.ib_addrs[g_mock.ib_count] = ibs[i].gpuaddr_lo;
         g_mock.ib_sizes[g_mock.ib_count] = ibs[i].sizedwords;
         g_mock.ib_count++;
      }
   }
   if (ts) {
      g_mock.queued_ts = *ts;
      if (g_mock.auto_retire)
         g_mock.retired_ts = *ts;
   }
   g_mock.in_issueib--;
   pthread_cond_broadcast(&g_mock.gate_cond);
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

static int32_t mock_readtimestamp(qnx_gsl_handle32_t dev, qnx_gsl_handle32_t ctx,
                                  uint32_t type, uint32_t *ts)
{
   (void)dev; (void)ctx;
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.readts_calls++;
   *ts = (type == 1) ? g_mock.queued_ts : g_mock.retired_ts;
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

static int32_t mock_checktimestamp(uint32_t dev, uint32_t ctx, uint32_t ts, uint32_t type)
{
   (void)dev; (void)ctx; (void)type;
   /* Intentionally mirrors QNX libGSLUser.so which always compares against RETIRED (2) */
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.checkts_calls++;
   int done = ((int32_t)(g_mock.retired_ts - ts) >= 0) ? 1 : 0;
   pthread_mutex_unlock(&g_mock.mtx);
   return done;
}

static int32_t mock_waittimestamp(qnx_gsl_handle32_t dev, qnx_gsl_handle32_t ctx,
                                  uint32_t ts, uint32_t timeout_ms)
{
   (void)dev; (void)ctx; (void)timeout_ms;
   pthread_mutex_lock(&g_mock.mtx);
   /* Queue MUST already be drained before GSLKernel waits on ts! */
   assert((int32_t)(g_mock.queued_ts - ts) >= 0);
   g_mock.wait_calls++;
   g_mock.wait_last_ts = ts;
   g_mock.retired_ts = ts;
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

static int32_t mock_mem_alloc(uint32_t size, uint32_t flags, qnx_gsl_memdesc32_t *out)
{
   pthread_mutex_lock(&g_mock.mtx);
   uint32_t idx = ++g_mock.alloc_calls;
   uint32_t uva = 0x50000000u + idx * 0x1000u;
   uint32_t gpu = 0x80000000u + idx * 0x1000u;
   /* Pack non-zero opaque QNX kernel fields into reserved04, priv (size hi),
    * kva (flags lo), and qflags (flags hi) to verify bit-for-bit round-trip. */
   out->hostptr    = uva;
   out->reserved04 = 0xA5A50000u ^ idx;
   out->gpuaddr    = (uint64_t)gpu;
   out->size       = (uint64_t)size | ((uint64_t)(0xBEEF0000u + idx) << 32);
   out->flags      = (uint64_t)(0xFE000000u + idx * 16u) | ((uint64_t)(flags | 0x80000000u) << 32);
   memcpy(&g_mock.last_alloc_qmd, out, sizeof(*out));
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

static int32_t mock_cacheop(qnx_gsl_memdesc32_t *md, uint32_t off, uint32_t sz, uint32_t op)
{
   (void)off; (void)sz; (void)op;
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.cacheop_calls++;
   if (md)
      memcpy(&g_mock.last_cacheop_qmd, md, sizeof(*md));
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

static int32_t mock_mem_free(qnx_gsl_memdesc32_t *md)
{
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.free_calls++;
   if (md)
      memcpy(&g_mock.last_free_qmd, md, sizeof(*md));
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

static int32_t mock_freememts(uint32_t dev, uint32_t ctx, qnx_gsl_memdesc32_t *md,
                              uint32_t ts, uint32_t type)
{
   (void)dev; (void)ctx; (void)type;
   pthread_mutex_lock(&g_mock.mtx);
   assert((int32_t)(g_mock.queued_ts - ts) >= 0);
   g_mock.freememts_calls++;
   if (md)
      memcpy(&g_mock.last_freememts_qmd, md, sizeof(*md));
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

static qnx_gsl_handle32_t mock_ctx_create(qnx_gsl_handle32_t dev, uint32_t type, uint32_t flags)
{
   (void)dev; (void)type;
   assert((flags & QNX_GSL_CONTEXT_FLAG_USER_GENERATED_TS) != 0);
   return 7u;
}

static int32_t mock_ctx_destroy(qnx_gsl_handle32_t dev, qnx_gsl_handle32_t ctx)
{
   (void)dev; (void)ctx;
   return 0;
}

static int32_t mock_dcvs_swap_msg(int interval)
{
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.dcvs_calls++;
   g_mock.dcvs_last_interval = interval;
   pthread_mutex_unlock(&g_mock.mtx);
   return 0;
}

/* =========================================================================
 * Individual Tests
 * ========================================================================= */
static void test_cache_flag_translation(void)
{
   /* Android 0=WC -> QNX 1<<26 (WC), default 4K align */
   assert(translate_alloc_flags(0x00000000u) == (QNX_GSL_MEMFLAGS_WRITECOMBINE | QNX_GSL_MEMFLAGS_ALIGN_4K));
   /* Android 1<<26=UC -> QNX 0 (UC), preserve explicit 64K align (0x10<<16) */
   assert(translate_alloc_flags(0x04100000u) == (QNX_GSL_MEMFLAGS_UNCACHED | 0x00100000u));
   /* Android WT/WB preserved, Android-only USE_CPU_MAP (0x10000000) & GPUONLY (0x8) stripped */
   assert(translate_alloc_flags(0x180c0008u) == (QNX_GSL_MEMFLAGS_WRITETHROUGH | QNX_GSL_MEMFLAGS_ALIGN_4K));
   assert(translate_alloc_flags(0x1c0c0000u) == (QNX_GSL_MEMFLAGS_WRITEBACK | QNX_GSL_MEMFLAGS_ALIGN_4K));

   /* Cacheop WC/UC fast-path skips QNX IPC; WB forwards */
   mock_reset();
   android_gsl_memdesc_t md;
   memset(&md, 0, sizeof(md));
   md.hostptr = (void *)0x12345000;
   md.size = 4096;
   md.flags = 0x00000000u; /* Android WC */
   assert(shim_gsl_memory_cacheoperation(&md, 0, 4096, 1) == 0);
   md.flags = 0x04000000u; /* Android UC */
   assert(shim_gsl_memory_cacheoperation(&md, 0, 4096, 1) == 0);
   assert(g_mock.cacheop_calls == 0);
   md.flags = 0x0c000000u; /* Android WB */
   assert(shim_gsl_memory_cacheoperation(&md, 0, 4096, 1) == 0);
   assert(g_mock.cacheop_calls == 1);
   printf("PASS test_cache_flag_translation\n");
}

static void test_panel_settings_and_compress(void)
{
   g_panel_inited = 0;
   unsetenv("QFD_NO_SWAP_RB");
   unsetenv("QFD_BINS_PER_SUBMIT");
   init_panel_settings_defaults();
   assert((ps_r32(0x008) & 0x40000000u) == 0x40000000u); /* BGRA hardware bit ON */
   assert(ps_r32(0x170) == 256u);                        /* batched bins per submit */
   assert(ps_r32(0x1cc) == 0u);                          /* 64 KB max IB chunk */
   assert((ps_r32(0x00c) & 0x40u) == 0x40u);             /* cmdbuf pool enabled */

   g_panel_inited = 0;
   setenv("QFD_NO_SWAP_RB", "1", 1);
   setenv("QFD_BINS_PER_SUBMIT", "32", 1);
   init_panel_settings_defaults();
   assert((ps_r32(0x008) & 0x40000000u) == 0u);
   assert(ps_r32(0x170) == 32u);
   unsetenv("QFD_NO_SWAP_RB");
   unsetenv("QFD_BINS_PER_SUBMIT");

   /* os_compress / os_uncompress symmetric identity copy */
   const char src[] = "Adreno-V127-ShaderBinary-Payload!";
   char comp[128] = {0}, uncomp[128] = {0};
   size_t clen = sizeof(comp), ulen = sizeof(uncomp);
   assert(shim_os_compress(comp, &clen, src, sizeof(src)) == 0);
   assert(clen == sizeof(src));
   assert(shim_os_uncompress(uncomp, &ulen, comp, clen) == 0);
   assert(ulen == sizeof(src) && memcmp(src, uncomp, sizeof(src)) == 0);
   size_t tiny = 4;
   assert(shim_os_compress(comp, &tiny, src, sizeof(src)) == -1);
   printf("PASS test_panel_settings_and_compress\n");
}

static void test_timestamp_wrap_and_dcvs(void)
{
   assert(shim_gsl_timestamp_cmp(5, 5) == 0);
   assert(shim_gsl_timestamp_cmp(6, 5) == 1);
   assert(shim_gsl_timestamp_cmp(5, 6) == -1);
   assert(shim_gsl_timestamp_cmp(0x00000002u, 0xfffffffeu) == 1);
   assert(shim_gsl_timestamp_cmp(0xfffffffeu, 0x00000002u) == -1);

   mock_reset();
   g_no_dcvs_msg = 0;
   assert(gsl_shim_send_swap_buffer_msg(1) == 0);
   assert(g_mock.dcvs_calls == 1 && g_mock.dcvs_last_interval == 1);
   g_no_dcvs_msg = 1;
   assert(gsl_shim_send_swap_buffer_msg(0) == 0);
   assert(g_mock.dcvs_calls == 1);
   g_no_dcvs_msg = 0;
   printf("PASS test_timestamp_wrap_and_dcvs\n");
}

static void test_async_coalesce_memlist_and_duplicate_ts(void)
{
   mock_reset();
   uint32_t ctx = shim_gsl_context_create(1, 1, 0x80000010u /* USER_GENERATED_TS | PREAMBLE */);
   assert(ctx == 7u);
   assert(g_subq.started == 1);

   /* 1. Test MEMLIST filtering + heap >16 IB path under ASan */
   android_gsl_ibdesc_t big[24];
   memset(big, 0, sizeof(big));
   for (uint32_t i = 0; i < 24; i++) {
      big[i].gpuaddr_lo = 0x10000000u + i * 0x1000u;
      big[i].sizedwords = (i == 23) ? 0u : (10u + i);
      big[i].ctrl = (i % 4 == 0) ? 1u : 0u; /* 6 alloc-list entries to strip */
   }
   uint32_t ts = 1;
   assert(shim_gsl_command_issueib_sync(1, ctx, big, 24, &ts, 0x1u /* MEMLIST */, NULL) == 0);
   gsl_subq_drain();
   /* 24 total - 6 MEMLIST (0,4,8,12,16,20) - 1 zero-sized (23) = 17 valid IBs */
   assert(g_mock.ib_count == 17);
   assert((g_mock.last_flags & 1u) == 0); /* MEMLIST bit cleared */
   assert(g_mock.ib_addrs[0] == 0x10001000u);
   assert(g_mock.ib_addrs[16] == 0x10016000u);

   /* 2. Test duplicate mid-pass timestamps (ts=5,5,5) + coalescing while worker blocked */
   mock_reset();
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.gate_hold = 1;
   g_mock.auto_retire = 1;
   pthread_mutex_unlock(&g_mock.mtx);

   /* First submit ts=5 enters mock_issueib_sync and blocks on gate_hold */
   android_gsl_ibdesc_t one = { 0x20000000u, 0, 0, 16, 0, 0 };
   ts = 5;
   assert(shim_gsl_command_issueib_sync(1, ctx, &one, 1, &ts, 0, NULL) == 0);

   /* Wait until worker is actively inside mock_issueib_sync */
   pthread_mutex_lock(&g_mock.mtx);
   while (g_mock.in_issueib == 0)
      pthread_cond_wait(&g_mock.gate_cond, &g_mock.mtx);
   pthread_mutex_unlock(&g_mock.mtx);

   /* While first ts=5 is in-flight, checktimestamp(5) MUST return 0 */
   assert(shim_gsl_command_checktimestamp(1, ctx, 5, 2) == 0);

   /* Queue 19 more submits: two with ts=0 (auto-assigned 6, 7), then ts=8..24 */
   for (uint32_t k = 1; k <= 19; k++) {
      android_gsl_ibdesc_t ib = { 0x20000000u + k * 0x100u, 0, 0, 16 + k, 0, 0 };
      uint32_t kts = (k <= 2) ? 0u : (5u + k);
      assert(shim_gsl_command_issueib_sync(1, ctx, &ib, 1, &kts, 0, NULL) == 0);
      assert(kts == 5u + k);
   }
   /* Queued items MUST keep checktimestamp(6)==0 even before release */
   assert(shim_gsl_command_checktimestamp(1, ctx, 6, 2) == 0);

   /* Release gate -> all 19 queued items should coalesce into 1 single IPC! */
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.gate_hold = 0;
   pthread_cond_broadcast(&g_mock.gate_cond);
   pthread_mutex_unlock(&g_mock.mtx);

   gsl_subq_drain();
   assert(g_mock.ib_count == 20);
   assert(g_mock.ipc_calls == 2); /* 1 initial + 1 coalesced batch of 19! */
   for (uint32_t k = 0; k < 20; k++) {
      assert(g_mock.ib_addrs[k] == 0x20000000u + k * 0x100u);
      assert(g_mock.ib_sizes[k] == 16 + k);
   }
   assert(g_mock.queued_ts == 24u);
   assert(shim_gsl_command_checktimestamp(1, ctx, 24, 2) == 1);

   /* 3. Test QUEUED (type=1) vs RETIRED (type=2) checktimestamp semantics */
   pthread_mutex_lock(&g_mock.mtx);
   g_mock.auto_retire = 0; /* queued_ts advances, retired_ts stays at 24 */
   pthread_mutex_unlock(&g_mock.mtx);
   ts = 0;
   assert(shim_gsl_command_issueib_sync(1, ctx, &one, 1, &ts, 0, NULL) == 0);
   assert(ts == 25u);
   /* type=1 (QUEUED) must drain and return 1 even though retired_ts==24 */
   assert(shim_gsl_command_checktimestamp(1, ctx, 25, 1) == 1);
   /* type=2 (RETIRED) must return 0 since GPU hasn't retired 25 yet */
   assert(shim_gsl_command_checktimestamp(1, ctx, 25, 2) == 0);

   /* 4. Test syncobj_wait + freememontimestamp drain safety */
   ts = 26;
   assert(shim_gsl_command_issueib_sync(1, ctx, &one, 1, &ts, 0, NULL) == 0);
   void *so = NULL;
   assert(shim_gsl_syncobj_create(&so, 1, ctx, 26) == 0);
   assert(shim_gsl_syncobj_wait(so, 1000) == 0); /* asserts queued_ts >= 26 inside mock */
   shim_gsl_syncobj_destroy(so);

   ts = 27;
   assert(shim_gsl_command_issueib_sync(1, ctx, &one, 1, &ts, 0, NULL) == 0);
   android_gsl_memdesc_t fmd;
   assert(shim_gsl_memory_alloc_pure(4096, 0, &fmd) == 0);
   assert(shim_gsl_command_freememontimestamp_pure(1, ctx, &fmd, 27, 2) == 0);
   assert(g_mock.freememts_calls == 1);

   /* 5. Ring-full backpressure stress (>400 rapid submits on 256-slot ring) */
   mock_reset();
   for (uint32_t i = 0; i < 450; i++) {
      android_gsl_ibdesc_t ib = { 0x30000000u + i * 4u, 0, 0, 8, 0, 0 };
      uint32_t its = 100u + i;
      assert(shim_gsl_command_issueib_sync(1, ctx, &ib, 1, &its, 0, NULL) == 0);
      if ((i & 31) == 0)
         (void)shim_gsl_command_checktimestamp(1, ctx, its, 2);
   }
   assert(shim_gsl_command_waittimestamp(1, ctx, 549u, 1000) == 0);
   assert(g_mock.ib_count == 450);
   assert(g_subq.pending_count == 0);

   assert(shim_gsl_context_destroy(1, ctx) == 0);
   printf("PASS test_async_coalesce_memlist_and_duplicate_ts (450 submits -> %u IPCs)\n",
          g_mock.ipc_calls);
}

static void test_memdesc_verbatim_preservation(void)
{
   mock_reset();

   /* 1. alloc (WB cached) -> cacheop -> free: verify priv/kva/qflags bit-for-bit */
   android_gsl_memdesc_t md1;
   assert(shim_gsl_memory_alloc_pure(8192, 0x0c0c0000u /* WB + 4K */, &md1) == 0);
   qnx_gsl_memdesc32_t expected1 = g_mock.last_alloc_qmd;
   assert(md1.hostptr == (void *)(uintptr_t)expected1.hostptr);
   assert(md1.gpuaddr == expected1.gpuaddr);
   assert(md1.mmapsize == (uint32_t)expected1.size);

   assert(shim_gsl_memory_cacheoperation(&md1, 0, 8192, 3) == 0);
   assert(g_mock.cacheop_calls == 1);
   assert(memcmp(&g_mock.last_cacheop_qmd, &expected1, sizeof(expected1)) == 0);

   /* Duplicate copy to test double-free guard */
   android_gsl_memdesc_t md1_dup = md1;
   assert(shim_gsl_memory_free_pure(&md1) == 0);
   assert(g_mock.free_calls == 1);
   assert(memcmp(&g_mock.last_free_qmd, &expected1, sizeof(expected1)) == 0);
   assert(md1.hostptr == NULL && md1.gpuaddr == 0);

   /* Second free on saved copy must be ignored (no second q_memory_free_pure) */
   assert(shim_gsl_memory_free_pure(&md1_dup) == 0);
   assert(g_mock.free_calls == 1);

   /* 2. alloc -> freememontimestamp: verify priv/kva/qflags bit-for-bit + double-free guard */
   uint32_t ctx = shim_gsl_context_create(1, 1, 0x80000010u);
   android_gsl_ibdesc_t one = { 0x40000000u, 0, 0, 8, 0, 0 };
   uint32_t ts = 1;
   assert(shim_gsl_command_issueib_sync(1, ctx, &one, 1, &ts, 0, NULL) == 0);

   android_gsl_memdesc_t md2;
   assert(shim_gsl_memory_alloc_pure(16384, 0x000c0000u /* WC */, &md2) == 0);
   qnx_gsl_memdesc32_t expected2 = g_mock.last_alloc_qmd;
   android_gsl_memdesc_t md2_dup = md2;

   assert(shim_gsl_command_freememontimestamp_pure(1, ctx, &md2, ts, 2) == 0);
   assert(g_mock.freememts_calls == 1);
   assert(memcmp(&g_mock.last_freememts_qmd, &expected2, sizeof(expected2)) == 0);
   assert(md2.hostptr == NULL && md2.gpuaddr == 0);

   assert(shim_gsl_command_freememontimestamp_pure(1, ctx, &md2_dup, ts, 2) == 0);
   assert(g_mock.freememts_calls == 1);

   /* 3. hostptr fallback lookup when caller zeros gpuaddr */
   android_gsl_memdesc_t md3;
   assert(shim_gsl_memory_alloc_pure(4096, 0x0c0c0000u /* WB */, &md3) == 0);
   qnx_gsl_memdesc32_t expected3 = g_mock.last_alloc_qmd;
   md3.gpuaddr = 0;
   assert(shim_gsl_memory_cacheoperation(&md3, 0, 4096, 1) == 0);
   assert(g_mock.cacheop_calls == 2);
   assert(memcmp(&g_mock.last_cacheop_qmd, &expected3, sizeof(expected3)) == 0);
   assert(shim_gsl_memory_free_pure(&md3) == 0);
   assert(g_mock.free_calls == 2);
   assert(memcmp(&g_mock.last_free_qmd, &expected3, sizeof(expected3)) == 0);

   /* 4. >4096 live BOs (hash chaining + zero leak check under ASan/LSan) */
   enum { N_BOS = 5000 };
   android_gsl_memdesc_t *bos = (android_gsl_memdesc_t *)calloc(N_BOS, sizeof(*bos));
   qnx_gsl_memdesc32_t *exp = (qnx_gsl_memdesc32_t *)calloc(N_BOS, sizeof(*exp));
   assert(bos && exp);
   for (int i = 0; i < N_BOS; i++) {
      assert(shim_gsl_memory_alloc_pure(4096, 0x000c0000u, &bos[i]) == 0);
      exp[i] = g_mock.last_alloc_qmd;
   }
   for (int i = N_BOS - 1; i >= 0; i--) {
      assert(shim_gsl_memory_free_pure(&bos[i]) == 0);
      assert(memcmp(&g_mock.last_free_qmd, &exp[i], sizeof(exp[i])) == 0);
   }
   free(bos);
   free(exp);

   assert(shim_gsl_context_destroy(1, ctx) == 0);

   /* 5. Verify shim_gsl_library_close() stops worker, frees residual BOs, and is double-close safe */
   android_gsl_memdesc_t leaked_both, leaked_host;
   assert(shim_gsl_memory_alloc_pure(4096, 0x000c0000u, &leaked_both) == 0);
   qnx_gsl_memdesc32_t host_only_qmd;
   memset(&host_only_qmd, 0, sizeof(host_only_qmd));
   host_only_qmd.hostptr = 0x60001000u;
   assert(gsl_md_insert(&host_only_qmd) == 1);
   (void)leaked_host;
   assert(shim_gsl_library_close() == 0);
   assert(g_subq.started == 0);
   assert(shim_gsl_library_close() == 0);
   printf("PASS test_memdesc_verbatim_preservation (5000+ BOs, priv/kva/qflags exact + close teardown)\n");
}

int main(void)
{
   pthread_mutex_init(&g_mock.mtx, NULL);
   pthread_cond_init(&g_mock.gate_cond, NULL);

   q_context_create = mock_ctx_create;
   q_context_destroy = mock_ctx_destroy;
   q_command_issueib_sync = mock_issueib_sync;
   q_command_readtimestamp = mock_readtimestamp;
   q_command_checktimestamp = mock_checktimestamp;
   q_command_waittimestamp = mock_waittimestamp;
   q_memory_alloc_pure = mock_mem_alloc;
   q_memory_cacheoperation = mock_cacheop;
   q_memory_free_pure = mock_mem_free;
   q_command_freememontimestamp_pure = mock_freememts;
   q_device_send_swap_buffer_msg = mock_dcvs_swap_msg;

   test_cache_flag_translation();
   test_panel_settings_and_compress();
   test_timestamp_wrap_and_dcvs();
   test_async_coalesce_memlist_and_duplicate_ts();
   test_memdesc_verbatim_preservation();

   /* Cleanly stop worker so ASan/LSan reports 0 leaked threads/allocations */
   if (g_subq.started) {
      pthread_mutex_lock(&g_subq.mtx);
      g_subq.shutdown = 1;
      pthread_cond_broadcast(&g_subq.cond);
      pthread_mutex_unlock(&g_subq.mtx);
      pthread_join(g_subq.worker, NULL);
   }
   printf("ALL HOST GSL SHIM UNIT & CONCURRENCY TESTS PASSED\n");
   return 0;
}
