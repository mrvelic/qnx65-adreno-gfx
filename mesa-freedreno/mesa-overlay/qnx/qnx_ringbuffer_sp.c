#include "qnx_priv.h"

static int
qnx_clean_bo(struct fd_bo *bo)
{
   struct qnx_bo *qbo = to_qnx_bo(bo);
   qfd_bo_t *transport = qbo->transport;

   /* GSLKernel-A320.so (kgsl_pers_allocpmem): bit 27 (0x08000000) is the only
    * cache bit that allocates cached pmem (0x410); all other modes map to
    * uncached pmem (0x10) and need no CPU cache clean before submit.
    * Check our recorded alloc_flags, not memdesc.flags (which libGSLUser
    * populates with internal/priv bits). */
   if ((qfd_bo_alloc_flags(transport) & QFD_MEMFLAGS_CACHED_BIT) == 0)
      return 0;
   return qfd_bo_cache(transport, qbo->slab_offset, bo->size,
                       QFD_CACHE_OPERATION_1);
}

static int
qnx_flush_submit_list(struct list_head *submit_list)
{
   struct fd_submit *last = last_submit(submit_list);
   struct fd_submit_sp *target = to_fd_submit_sp(last);
   struct qnx_pipe *qpipe = to_qnx_pipe(last->pipe);
   qfd_ib_t ibs[QFD_MAX_SUBMIT_IBS];
   uint32_t nr_ibs = 0;
   uint32_t timestamp = qpipe->last_timestamp;
   int ret = 0;

   /* Collect all deferred submits into target first so every referenced BO is
    * attached to target before any chunk is submitted to GSL. */
   foreach_submit_safe (submit, submit_list) {
      struct fd_ringbuffer_sp *primary =
         to_fd_ringbuffer_sp(submit->primary);

      for (unsigned i = 0; i < primary->u.nr_cmds; i++) {
         struct fd_bo *ring_bo = primary->u.cmds[i].ring_bo;

         fd_submit_append_bo(target, ring_bo);
      }

      if (submit == last)
         break;

      struct fd_submit_sp *deferred = to_fd_submit_sp(submit);
      for (unsigned i = 0; i < deferred->nr_bos; i++)
         fd_submit_append_bo(target, deferred->bos[i]);
   }

   int perf = qnx_perf_enabled();
   uint64_t t_clean0 = perf ? qnx_perf_now_us() : 0;
   for (unsigned i = 0; i < target->nr_bos; i++) {
      ret = qnx_clean_bo(target->bos[i]);
      if (ret) {
         fprintf(stderr, "qnx_freedreno: qnx_clean_bo failed: %d\n", ret);
         return ret;
      }
   }
   if (perf) {
      g_qnx_perf.submit_cnt++;
      g_qnx_perf.submit_bos += target->nr_bos;
      g_qnx_perf.submit_clean_us += (qnx_perf_now_us() - t_clean0);
   }

   /* Submit IBs in chunks of up to QFD_MAX_SUBMIT_IBS so large merged submits
    * never fail with -E2BIG and silently drop GPU commands. */
   foreach_submit_safe (submit, submit_list) {
      struct fd_ringbuffer_sp *primary =
         to_fd_ringbuffer_sp(submit->primary);

      for (unsigned i = 0; i < primary->u.nr_cmds; i++) {
         struct fd_bo *ring_bo = primary->u.cmds[i].ring_bo;

         if (nr_ibs == QFD_MAX_SUBMIT_IBS) {
            uint64_t tg0 = perf ? qnx_perf_now_us() : 0;
            __sync_synchronize();
            ret = qfd_pipe_submit(qpipe->transport, ibs, nr_ibs, 0, NULL,
                                  &timestamp);
            if (perf) {
               g_qnx_perf.submit_chunks++;
               g_qnx_perf.submit_ibs += nr_ibs;
               g_qnx_perf.submit_gsl_us += (qnx_perf_now_us() - tg0);
            }
            if (ret) {
               fprintf(stderr, "qnx_freedreno: chunk submit(%u) failed: %d\n",
                       nr_ibs, ret);
               return ret;
            }
            nr_ibs = 0;
         }
         struct qnx_bo *qring = to_qnx_bo(ring_bo);
         ibs[nr_ibs].bo = qring->transport;
         ibs[nr_ibs].offset_bytes = qring->slab_offset +
                                    submit_offset(ring_bo, primary->offset);
         ibs[nr_ibs].size_dwords = primary->u.cmds[i].size / 4;
         nr_ibs++;
      }

      if (submit == last)
         break;
      /* Deferred submits remain on target->submit_list until
       * fd_submit_sp_flush_cleanup() (after out_fence->kfence and
       * pipe->last_submit_fence are published) so qnx_bo_destroy() can never
       * self-deadlock on sq0 waiting for this submit's fence. */
   }

   if (nr_ibs > 0) {
      uint64_t tg0 = perf ? qnx_perf_now_us() : 0;
      __sync_synchronize();
      ret = qfd_pipe_submit(qpipe->transport, ibs, nr_ibs, 0, NULL,
                            &timestamp);
      if (perf) {
         uint64_t tg1 = qnx_perf_now_us();
         g_qnx_perf.submit_chunks++;
         g_qnx_perf.submit_ibs += nr_ibs;
         g_qnx_perf.submit_gsl_us += (tg1 - tg0);
         qnx_perf_maybe_report(tg1);
      }
      if (ret) {
         fprintf(stderr, "qnx_freedreno: submit(%u) failed: %d\n",
                 nr_ibs, ret);
         return ret;
      }
   }
   qpipe->last_timestamp = timestamp;
   target->out_fence->kfence = timestamp;
   target->out_fence->fence_fd = -1;
   return 0;
}

struct fd_submit *
qnx_submit_sp_new(struct fd_pipe *pipe)
{
   return fd_submit_sp_new(pipe, qnx_flush_submit_list);
}
