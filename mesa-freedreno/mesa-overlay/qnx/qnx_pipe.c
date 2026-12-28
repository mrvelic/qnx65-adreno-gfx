#include "qnx_priv.h"

static int
qnx_pipe_get_param(struct fd_pipe *pipe, enum fd_param_id param,
                   uint64_t *value)
{
   struct qnx_device *qdev = to_qnx_device(pipe->dev);
   uint32_t timestamp;
   int ret;

   switch (param) {
   case FD_DEVICE_ID:
      *value = 1;
      return 0;
   case FD_GPU_ID:
      *value = qdev->info.words[6];
      return 0;
   case FD_GMEM_SIZE:
      *value = qdev->info.words[7];
      return 0;
   case FD_GMEM_BASE:
      *value = qdev->info.words[4];
      return 0;
   case FD_CHIP_ID: {
      /* GSLKernel-A320.so reports 0x03020000 on APQ8064, which triggers Mesa's
       * is_a3xx_p0() pre-draw dummy CP_DRAW_INDX workaround on every draw.
       * Android V@127.0 runs hang-free on this silicon as A320v2 (0x03020002).
       * Override with QFD_CHIP_ID=0x03020000 to re-enable p0 workarounds. */
      uint32_t cid = qdev->info.words[1];
      if (cid == 0x03020000u)
         cid = qnx_env_u32("QFD_CHIP_ID", 0x03020002u);
      *value = cid;
      return 0;
   }
   case FD_TIMESTAMP:
      /* GSLKernel-A320.so readtimestamp id 3 = last-issued counter (used by
       * stock OpenGLES20.so); id 2 is CP-retired. */
      if (qnx_perf_enabled()) {
         uint64_t t0 = qnx_perf_now_us();
         ret = qfd_pipe_read_timestamp(to_qnx_pipe(pipe)->transport, 3,
                                       &timestamp);
         uint64_t t1 = qnx_perf_now_us();
         g_qnx_perf.ts_read_cnt++;
         g_qnx_perf.ts_read_us += (t1 - t0);
      } else {
         ret = qfd_pipe_read_timestamp(to_qnx_pipe(pipe)->transport, 3,
                                       &timestamp);
      }
      if (!ret)
         *value = timestamp;
      return ret;
   case FD_NR_PRIORITIES:
      *value = 1;
      return 0;
   case FD_VA_SIZE:
      *value = 32;
      return 0;
   case FD_MAX_FREQ:
   case FD_CTX_FAULTS:
   case FD_GLOBAL_FAULTS:
   case FD_SUSPEND_COUNT:
   case FD_UCHE_TRAP_BASE:
      *value = 0;
      return 0;
   default:
      return -EINVAL;
   }
}

static int
qnx_pipe_set_param(struct fd_pipe *pipe, enum fd_param_id param, uint64_t value)
{
   return -ENOSYS;
}

static int
qnx_pipe_wait(struct fd_pipe *pipe, const struct fd_fence *fence,
              uint64_t timeout_ns)
{
   uint32_t timeout_ms;
   int perf = qnx_perf_enabled();
   uint64_t t0 = perf ? qnx_perf_now_us() : 0;
   int ret;

   if (timeout_ns == UINT64_MAX)
      timeout_ms = UINT32_MAX;
   else
      timeout_ms = MIN2(DIV_ROUND_UP(timeout_ns, 1000000ull), UINT32_MAX);
   ret = qfd_pipe_wait_timestamp(to_qnx_pipe(pipe)->transport,
                                 fence->kfence, timeout_ms);
   if (perf) {
      g_qnx_perf.wait_cnt++;
      g_qnx_perf.wait_us += (qnx_perf_now_us() - t0);
   }
   if (!ret) {
      uint32_t cur = __atomic_load_n(&pipe->control->fence, __ATOMIC_ACQUIRE);
      while (fd_fence_after(fence->ufence, cur)) {
         if (__atomic_compare_exchange_n(&pipe->control->fence, &cur,
                                         fence->ufence, false,
                                         __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            break;
      }
   }
   return ret;
}

static void
qnx_pipe_destroy(struct fd_pipe *pipe)
{
   struct qnx_pipe *qpipe = to_qnx_pipe(pipe);

   fd_pipe_sp_ringpool_fini(pipe);
   qfd_pipe_del(qpipe->transport);
   free(qpipe);
}

static const struct fd_pipe_funcs qnx_pipe_funcs = {
   .ringbuffer_new_object = fd_ringbuffer_sp_new_object,
   .submit_new = qnx_submit_sp_new,
   .flush = fd_pipe_sp_flush,
   .get_param = qnx_pipe_get_param,
   .set_param = qnx_pipe_set_param,
   .wait = qnx_pipe_wait,
   .destroy = qnx_pipe_destroy,
};

struct fd_pipe *
qnx_pipe_new(struct fd_device *dev, enum fd_pipe_id id, unsigned prio)
{
   struct qnx_pipe *qpipe;

   if (id != FD_PIPE_3D)
      return NULL;
   /* GSL exposes one 3D queue.  Freedreno uses priority 1 for its bootstrap
    * pipe and priority 0 when Gallium creates a normal context; both map to
    * that same queue here. */
   (void)prio;
   qpipe = calloc(1, sizeof(*qpipe));
   if (!qpipe)
      return NULL;
   qpipe->base.dev = dev;
   qpipe->base.funcs = &qnx_pipe_funcs;
   if (qfd_pipe_new(to_qnx_device(dev)->transport, QFD_CONTEXT_TYPE_3D,
                    qnx_env_u32("QFD_CONTEXT_FLAGS",
                                QFD_CONTEXT_FLAGS_FREEDRENO_DEFAULT),
                    &qpipe->transport) != 0) {
      free(qpipe);
      return NULL;
   }
   fd_pipe_sp_ringpool_init(&qpipe->base);
   return &qpipe->base;
}
