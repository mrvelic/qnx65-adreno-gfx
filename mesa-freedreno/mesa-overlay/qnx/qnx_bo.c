#include "qnx_priv.h"

static int
qnx_bo_offset(struct fd_bo *bo, uint64_t *offset)
{
   struct qnx_bo *qbo = to_qnx_bo(bo);
   *offset = (uint64_t)qfd_bo_gpuaddr(qbo->transport) + qbo->slab_offset;
   return 0;
}

static void *
qnx_bo_map(struct fd_bo *bo)
{
   struct qnx_bo *qbo = to_qnx_bo(bo);
   uint8_t *base = (uint8_t *)qfd_bo_map(qbo->transport);
   return base ? (void *)(base + qbo->slab_offset) : NULL;
}

static int
qnx_bo_cpu_prep(struct fd_bo *bo, struct fd_pipe *pipe, uint32_t op)
{
   struct qnx_bo *qbo = to_qnx_bo(bo);
   (void)pipe;

   if (op & FD_BO_PREP_READ) {
      /* Uncached / write-combining GSL BOs need only a data memory barrier;
       * sending gsl_memory_cacheoperation(INVALIDATE) triggers munlock +
       * msync(MS_CACHE_ONLY|MS_INVALIDATE) including a full I-cache flush.
       * External SMMU-imported buffers (e.g. QNX Screen swapchain buffers)
       * skip WC remapping and remain CPU-cached as mapped by libscreen, so
       * they MUST invalidate CPU cache lines before readback. */
      if ((qfd_bo_alloc_flags(qbo->transport) & QFD_MEMFLAGS_CACHED_BIT) == 0u &&
          !qfd_bo_is_external(qbo->transport)) {
#if defined(__ARM_ARCH_7A__) || defined(__ARM_ARCH_7__)
         __asm__ __volatile__("dmb" ::: "memory");
#else
         __sync_synchronize();
#endif
         return 0;
      }
      if (qnx_perf_enabled()) {
         uint64_t t0 = qnx_perf_now_us();
         int ret = qfd_bo_cache(qbo->transport, qbo->slab_offset, bo->size,
                                QFD_CACHE_INVALIDATE);
         uint64_t t1 = qnx_perf_now_us();
         g_qnx_perf.bo_prep_cnt++;
         g_qnx_perf.bo_prep_us += (t1 - t0);
         return ret;
      }
      return qfd_bo_cache(qbo->transport, qbo->slab_offset, bo->size,
                          QFD_CACHE_INVALIDATE);
   }
   return 0;
}

static int
qnx_bo_madvise(struct fd_bo *bo, int willneed)
{
   return willneed;
}

static uint64_t
qnx_bo_iova(struct fd_bo *bo)
{
   struct qnx_bo *qbo = to_qnx_bo(bo);
   return (uint64_t)qfd_bo_gpuaddr(qbo->transport) + qbo->slab_offset;
}

static void
qnx_bo_set_name(struct fd_bo *bo, const char *fmt, va_list ap)
{
}

static int
qnx_bo_dmabuf(struct fd_bo *bo)
{
   return -ENOSYS;
}

/* 1 MiB (256 x 4 KiB pages) GSL-backed slab suballocator for small BOs.
 * On QNX 6.5, allocating thousands of individual small BOs causes O(N) scaling
 * inside libGSLUser/GSLKernel + procnto VMA lists (climbing from ~2 ms/BO to
 * 22-32 ms/BO at 5,000+ live BOs in Doom 3). Suballocating <= 128 KiB WC/UC BOs
 * at 4 KiB page granularity collapses 5,500 GSL/VMA entries down to ~50 slabs
 * while preserving 4 KiB hardware alignment and exact per-BO GSL fence waits. */
#define QNX_SLAB_PAGE_SHIFT 12u
#define QNX_SLAB_PAGE_SIZE  (1u << QNX_SLAB_PAGE_SHIFT) /* 4096 */
#define QNX_SLAB_PAGES      256u                        /* 1 MiB per slab */
#define QNX_SLAB_BYTES      (QNX_SLAB_PAGES * QNX_SLAB_PAGE_SIZE)
#define QNX_SLAB_MAX_EMPTY  2u
#define QNX_SLAB_DEFAULT_MAX_BYTES (128u * 1024u)

struct qnx_bo_slab {
   struct qnx_bo_slab *next;
   qfd_bo_t *transport;
   uint64_t used[4]; /* 256 bits: 1 = allocated, 0 = free */
   uint16_t free_pages;
};

static int
qnx_slab_find_run(const uint64_t used[4], uint32_t npages)
{
   if (npages == 1u) {
      for (int w = 0; w < 4; w++) {
         uint64_t avail = ~used[w];
         if (avail)
            return (w << 6) + __builtin_ctzll(avail);
      }
      return -1;
   }
   uint32_t run = 0;
   uint32_t start = 0;
   for (int w = 0; w < 4; w++) {
      uint64_t u = used[w];
      if (u == ~0ull) {
         run = 0;
         continue;
      }
      if (u == 0ull) {
         if (run == 0)
            start = (uint32_t)(w << 6);
         run += 64u;
         if (run >= npages)
            return (int)start;
         continue;
      }
      for (uint32_t b = 0; b < 64u; b++) {
         if ((u & (1ull << b)) == 0ull) {
            if (run == 0)
               start = (uint32_t)((w << 6) + b);
            if (++run == npages)
               return (int)start;
         } else {
            run = 0;
         }
      }
   }
   return -1;
}

static inline void
qnx_slab_mark(uint64_t used[4], uint32_t page, uint32_t npages, int set)
{
   for (uint32_t i = 0; i < npages; i++) {
      uint32_t p = page + i;
      if (set)
         used[p >> 6] |= (1ull << (p & 63u));
      else
         used[p >> 6] &= ~(1ull << (p & 63u));
   }
}

void
qnx_bo_slab_init(struct qnx_device *qdev)
{
   simple_mtx_init(&qdev->slab_lock, mtx_plain);
   qdev->slabs = NULL;
   qdev->slab_count = 0;
   qdev->empty_slabs = 0;
   qdev->slab_logged = 0;

   const char *en = getenv("QFD_BO_SLAB");
   qdev->slab_enabled = (!en || strcmp(en, "0") != 0) ? 1 : 0;

   uint32_t max_b = qnx_env_u32("QFD_BO_SLAB_MAX", QNX_SLAB_DEFAULT_MAX_BYTES);
   if (max_b < QNX_SLAB_PAGE_SIZE)
      max_b = QNX_SLAB_PAGE_SIZE;
   if (max_b > (QNX_SLAB_BYTES / 2u))
      max_b = QNX_SLAB_BYTES / 2u;
   qdev->slab_max_bytes = max_b;
}

void
qnx_bo_slab_fini(struct qnx_device *qdev)
{
   simple_mtx_lock(&qdev->slab_lock);
   struct qnx_bo_slab *s = qdev->slabs;
   qdev->slabs = NULL;
   qdev->slab_count = 0;
   qdev->empty_slabs = 0;
   simple_mtx_unlock(&qdev->slab_lock);

   while (s) {
      struct qnx_bo_slab *next = s->next;
      if (s->transport)
         qfd_bo_del(s->transport);
      free(s);
      s = next;
   }
   simple_mtx_destroy(&qdev->slab_lock);
}

static int
qnx_slab_alloc(struct qnx_device *qdev, uint32_t npages, uint32_t qflags,
               struct qnx_bo_slab **out_slab, uint32_t *out_page)
{
   simple_mtx_lock(&qdev->slab_lock);
   for (struct qnx_bo_slab *s = qdev->slabs; s != NULL; s = s->next) {
      if (s->free_pages < npages)
         continue;
      int page = qnx_slab_find_run(s->used, npages);
      if (page >= 0) {
         if (s->free_pages == QNX_SLAB_PAGES && qdev->empty_slabs > 0)
            qdev->empty_slabs--;
         qnx_slab_mark(s->used, (uint32_t)page, npages, 1);
         s->free_pages -= (uint16_t)npages;
         *out_slab = s;
         *out_page = (uint32_t)page;
         simple_mtx_unlock(&qdev->slab_lock);
         return 0;
      }
   }
   simple_mtx_unlock(&qdev->slab_lock);

   /* Allocate a new 1 MiB WC slab outside slab_lock so concurrent frees never
    * block on GSLKernel allocation. */
   struct qnx_bo_slab *ns = calloc(1, sizeof(*ns));
   if (!ns)
      return -ENOMEM;
   if (qfd_bo_new_ex(qdev->transport, QNX_SLAB_BYTES, qflags, 1,
                     &ns->transport) != 0) {
      free(ns);
      return -ENOMEM;
   }
   ns->free_pages = (uint16_t)(QNX_SLAB_PAGES - npages);
   qnx_slab_mark(ns->used, 0, npages, 1);

   simple_mtx_lock(&qdev->slab_lock);
   ns->next = qdev->slabs;
   qdev->slabs = ns;
   qdev->slab_count++;
   int should_log = !qdev->slab_logged;
   qdev->slab_logged = 1;
   simple_mtx_unlock(&qdev->slab_lock);

   if (should_log) {
      fprintf(stderr,
              "qnx_bo: small-BO slab suballocator enabled (slab=%u KiB, max=%u KiB)\n",
              QNX_SLAB_BYTES / 1024u, qdev->slab_max_bytes / 1024u);
   }
   *out_slab = ns;
   *out_page = 0;
   return 0;
}

static void
qnx_slab_free(struct qnx_device *qdev, struct qnx_bo_slab *slab,
              uint32_t page, uint32_t npages)
{
   struct qnx_bo_slab *to_destroy = NULL;

   simple_mtx_lock(&qdev->slab_lock);
   qnx_slab_mark(slab->used, page, npages, 0);
   slab->free_pages += (uint16_t)npages;
   if (slab->free_pages == QNX_SLAB_PAGES) {
      if (qdev->empty_slabs >= QNX_SLAB_MAX_EMPTY) {
         struct qnx_bo_slab **pp = &qdev->slabs;
         while (*pp && *pp != slab)
            pp = &(*pp)->next;
         if (*pp == slab) {
            *pp = slab->next;
            qdev->slab_count--;
            to_destroy = slab;
         }
      } else {
         qdev->empty_slabs++;
      }
   }
   simple_mtx_unlock(&qdev->slab_lock);

   if (to_destroy) {
      if (to_destroy->transport)
         qfd_bo_del(to_destroy->transport);
      free(to_destroy);
   }
}

static void
qnx_bo_destroy(struct fd_bo *bo)
{
   struct qnx_bo *qbo = to_qnx_bo(bo);
   struct fd_device *dev = bo->dev;
   struct qnx_device *qdev = to_qnx_device(dev);
   uint32_t handle = bo->handle;
   int perf = qnx_perf_enabled();
   uint64_t t0 = perf ? qnx_perf_now_us() : 0;

   /* QNX GSL does not refcount non-IB BOs per submit, so we must wait for all
    * GPU submits referencing this BO to retire before freeing or SMMU-unmapping
    * its GPU VA.  bo->refcnt is already 0 here and deferred submits have been
    * flushed by fd_bo_del()/fd_bo_del_list_nocache(). */
   for (int i = 0; i < bo->nr_fences; i++)
      fd_fence_wait(bo->fences[i]);

   uint64_t t1 = perf ? qnx_perf_now_us() : 0;
   fd_bo_fini_fences(bo);
   simple_mtx_lock(&table_lock);
   _mesa_hash_table_remove_key(dev->handle_table, &handle);
   simple_mtx_unlock(&table_lock);
   if (qbo->slab)
      qnx_slab_free(qdev, qbo->slab, qbo->slab_page, qbo->slab_pages);
   else
      qfd_bo_del(qbo->transport);
   if (perf) {
      uint64_t t2 = qnx_perf_now_us();
      g_qnx_perf.bo_destroy_cnt++;
      g_qnx_perf.bo_destroy_wait_us += (t1 - t0);
      g_qnx_perf.bo_destroy_del_us += (t2 - t1);
   }
   free(qbo);
}

static const struct fd_bo_funcs qnx_bo_funcs = {
   .offset = qnx_bo_offset,
   .map = qnx_bo_map,
   .cpu_prep = qnx_bo_cpu_prep,
   .madvise = qnx_bo_madvise,
   .iova = qnx_bo_iova,
   .set_name = qnx_bo_set_name,
   .dmabuf = qnx_bo_dmabuf,
   .destroy = qnx_bo_destroy,
};

static uint32_t
qnx_bo_alloc_flags(uint32_t size, uint32_t flags)
{
   (void)flags;
   /* APQ8064 Adreno 320 is not hardware cache-coherent with ARMv7 D-cache;
    * always allocate write-combining BOs unless explicitly overridden via env. */
   static int flags_inited = 0;
   static uint32_t cached_flags = QFD_MEMFLAGS_FREEDRENO_DEFAULT;
   uint32_t qflags;
   if (__builtin_expect(!__atomic_load_n(&flags_inited, __ATOMIC_ACQUIRE), 0)) {
      uint32_t val = qnx_env_u32("QFD_BO_FLAGS", QFD_MEMFLAGS_FREEDRENO_DEFAULT);
      __atomic_store_n(&cached_flags, val, __ATOMIC_RELAXED);
      __atomic_store_n(&flags_inited, 1, __ATOMIC_RELEASE);
   }
   qflags = __atomic_load_n(&cached_flags, __ATOMIC_RELAXED);
   /* Alignment promotion (> 4 KiB) is opt-in only (QFD_BO_ALIGN_PROMOTE=1).
    * Stock QNX Adreno always passes 0x000c0000 (4 KiB); passing 16<<16 /
    * 20<<16 bypasses libGSLUser.so's slab allocator into direct GSLKernel
    * aligned allocations and causes intermittent /dev/mem SEGV_MAPERR faults
    * on live QNX 6.5 hardware, while 4 KiB alignment shows zero regression
    * on qnx_gles2_bench and gameplay. */
   static int promote = -1;
   int do_promote = __atomic_load_n(&promote, __ATOMIC_ACQUIRE);
   if (__builtin_expect(do_promote < 0, 0)) {
      const char *env = getenv("QFD_BO_ALIGN_PROMOTE");
      do_promote = (env && strcmp(env, "1") == 0) ? 1 : 0;
      int expected = -1;
      if (__atomic_compare_exchange_n(&promote, &expected, do_promote,
                                      false, __ATOMIC_RELEASE,
                                      __ATOMIC_ACQUIRE)) {
         if (do_promote)
            fprintf(stderr, "qnx_bo: QFD_BO_ALIGN_PROMOTE=1 enabled (opt-in)\n");
      } else {
         do_promote = expected;
      }
   }
   if (do_promote && (qflags & 0x00ff0000u) == 0x000c0000u) {
      if (size >= (1024u * 1024u))
         qflags = (qflags & ~0x00ff0000u) | (20u << 16); /* 1 MiB section */
      else if (size >= (64u * 1024u))
         qflags = (qflags & ~0x00ff0000u) | (16u << 16); /* 64 KiB large page */
   }
   return qflags;
}

static uint32_t
qnx_alloc_handle(struct qnx_device *qdev)
{
   uint32_t handle = p_atomic_inc_return(&qdev->next_handle);
   if (!handle)
      handle = p_atomic_inc_return(&qdev->next_handle);
   return handle;
}

struct fd_bo *
qnx_bo_new(struct fd_device *dev, uint32_t size, uint32_t flags)
{
   struct qnx_device *qdev = to_qnx_device(dev);
   struct qnx_bo *qbo = calloc(1, sizeof(*qbo));
   int perf = qnx_perf_enabled();
   uint64_t t0 = perf ? qnx_perf_now_us() : 0;
   uint32_t qflags;

   if (!qbo)
      return NULL;
   if (size == 0)
      size = QNX_SLAB_PAGE_SIZE;
   qflags = qnx_bo_alloc_flags(size, flags);

   /* Fast path: suballocate small WC/UC BOs (<= slab_max_bytes) from 1 MiB
    * GSL slabs at 4 KiB page granularity. Falls back to direct GSL alloc if
    * a 1 MiB contiguous slab cannot be allocated. */
   if (qdev->slab_enabled && size <= qdev->slab_max_bytes &&
       (flags & (FD_BO_SHARED | FD_BO_SCANOUT)) == 0u &&
       (qflags & QFD_MEMFLAGS_CACHED_BIT) == 0u) {
      uint32_t npages = (size + QNX_SLAB_PAGE_SIZE - 1u) >> QNX_SLAB_PAGE_SHIFT;
      struct qnx_bo_slab *slab = NULL;
      uint32_t page = 0;
      /* Always use 4 KiB GSL alignment for slab backing BOs (matches stock
       * QNX Adreno and avoids GSLKernel aligned-BO /dev/mem faults). */
      uint32_t slab_qflags = (qflags & ~0x00ff0000u) | 0x000c0000u;
      if (qnx_slab_alloc(qdev, npages, slab_qflags, &slab, &page) == 0) {
         if (perf) {
            g_qnx_perf.bo_new_cnt++;
            g_qnx_perf.bo_new_us += (qnx_perf_now_us() - t0);
         }
         qbo->transport = slab->transport;
         qbo->slab = slab;
         qbo->slab_page = (uint16_t)page;
         qbo->slab_pages = (uint16_t)npages;
         qbo->slab_offset = page << QNX_SLAB_PAGE_SHIFT;
         qbo->base.size = npages << QNX_SLAB_PAGE_SHIFT;
         qbo->base.handle = qnx_alloc_handle(qdev);
         {
            uint8_t *base = (uint8_t *)qfd_bo_map(slab->transport);
            qbo->base.map = base ? (void *)(base + qbo->slab_offset) : NULL;
         }
         qbo->base.funcs = &qnx_bo_funcs;
         fd_bo_init_common(&qbo->base, dev);
         return &qbo->base;
      }
   }

   /* Skip shm_ctl_special WC remapping on FD_BO_NOMAP BOs (one-shot shader
    * binaries, pvtmem, GPU-only buffers): they never benefit from WC burst
    * writes, and keeping them Strongly-Ordered avoids ~1.3 ms/BO of startup
    * remap syscalls and guarantees synchronous DRAM visibility from ir3q. */
   if (qfd_bo_new_ex(qdev->transport, size, qflags,
                     (flags & FD_BO_NOMAP) == 0u, &qbo->transport) != 0) {
      free(qbo);
      return NULL;
   }
   if (perf) {
      g_qnx_perf.bo_new_cnt++;
      g_qnx_perf.bo_new_us += (qnx_perf_now_us() - t0);
   }
   qbo->base.size = qfd_bo_size(qbo->transport);
   qbo->base.handle = qnx_alloc_handle(qdev);
   qbo->base.map = qfd_bo_map(qbo->transport);
   qbo->base.funcs = &qnx_bo_funcs;
   fd_bo_init_common(&qbo->base, dev);
   return &qbo->base;
}

struct fd_bo *
qnx_bo_from_external(struct fd_device *dev, void *vaddr, uint32_t paddr_lo,
                     uint32_t size, uint32_t smmu_flags)
{
   struct qnx_device *qdev = to_qnx_device(dev);
   struct qnx_bo *qbo = calloc(1, sizeof(*qbo));

   if (!qbo)
      return NULL;
   if (qfd_bo_import_external(qdev->transport, vaddr, paddr_lo, size,
                              smmu_flags, &qbo->transport) != 0) {
      free(qbo);
      return NULL;
   }
   qbo->base.size = qfd_bo_size(qbo->transport);
   qbo->base.handle = qnx_alloc_handle(qdev);
   qbo->base.map = qfd_bo_map(qbo->transport);
   qbo->base.funcs = &qnx_bo_funcs;
   fd_bo_init_common(&qbo->base, dev);
   simple_mtx_lock(&table_lock);
   _mesa_hash_table_insert(dev->handle_table, &qbo->base.handle, &qbo->base);
   simple_mtx_unlock(&table_lock);
   return &qbo->base;
}

struct fd_bo *
qnx_bo_from_handle(struct fd_device *dev, uint32_t size, uint32_t handle)
{
   return NULL;
}

uint32_t
qnx_handle_from_dmabuf(struct fd_device *dev, int fd)
{
   return 0;
}

struct fd_bo *
qnx_bo_from_dmabuf(struct fd_device *dev, int fd)
{
   return NULL;
}

void
qnx_bo_close_handle(struct fd_bo *bo)
{
}
