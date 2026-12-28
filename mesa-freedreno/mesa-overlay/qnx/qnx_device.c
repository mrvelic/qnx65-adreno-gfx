#include "qnx_priv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct qnx_perf_counters g_qnx_perf;

int
qnx_perf_enabled(void)
{
   static int cached = -1;
   if (cached < 0) {
      const char *v = getenv("QFD_PERF_STATS");
      cached = (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
   }
   return cached;
}

uint64_t
qnx_perf_now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

void
qnx_perf_maybe_report(uint64_t now_us)
{
   struct qnx_perf_counters *p = &g_qnx_perf;
   if (!p->last_report_us) {
      p->last_report_us = now_us;
      return;
   }
   if (now_us - p->last_report_us < 1000000ull)
      return;
   uint64_t dt_ms = (now_us - p->last_report_us) / 1000ull;
   fprintf(stderr,
           "[QFD_PERF %llums] bo_new=%u(%.1fms) bo_del=%u(wait=%.1fms del=%.1fms) "
           "prep=%u(%.1fms) sub=%u(chk=%u ib=%u bo=%u cln=%.1fms gsl=%.1fms) "
           "wait=%u(%.1fms) ts=%u(%.1fms)\n",
           (unsigned long long)dt_ms,
           p->bo_new_cnt, (double)p->bo_new_us / 1000.0,
           p->bo_destroy_cnt, (double)p->bo_destroy_wait_us / 1000.0,
           (double)p->bo_destroy_del_us / 1000.0,
           p->bo_prep_cnt, (double)p->bo_prep_us / 1000.0,
           p->submit_cnt, p->submit_chunks, p->submit_ibs, p->submit_bos,
           (double)p->submit_clean_us / 1000.0,
           (double)p->submit_gsl_us / 1000.0,
           p->wait_cnt, (double)p->wait_us / 1000.0,
           p->ts_read_cnt, (double)p->ts_read_us / 1000.0);
   fflush(stderr);
   memset(p, 0, sizeof(*p));
   p->last_report_us = now_us;
}

uint32_t
qnx_env_u32(const char *name, uint32_t fallback)
{
   const char *val = getenv(name);
   char *end = NULL;
   unsigned long parsed;

   if (!val || !*val)
      return fallback;
   errno = 0;
   parsed = strtoul(val, &end, 0);
   if (errno != 0 || end == val || *end != '\0' || parsed > UINT32_MAX)
      return fallback;
   return (uint32_t)parsed;
}

static void
qnx_device_destroy(struct fd_device *dev)
{
   struct qnx_device *qdev = to_qnx_device(dev);

   qnx_bo_slab_fini(qdev);
   if (qdev->transport)
      qfd_device_close(qdev->transport);
}

static const struct fd_device_funcs qnx_device_funcs = {
   .bo_new = qnx_bo_new,
   .bo_from_handle = qnx_bo_from_handle,
   .handle_from_dmabuf = qnx_handle_from_dmabuf,
   .bo_from_dmabuf = qnx_bo_from_dmabuf,
   .bo_close_handle = qnx_bo_close_handle,
   .pipe_new = qnx_pipe_new,
   .destroy = qnx_device_destroy,
};

struct fd_device *
qnx_device_new(void)
{
   struct qnx_device *qdev = calloc(1, sizeof(*qdev));

   if (!qdev)
      return NULL;
   if (qfd_device_open(NULL, 0, 0, &qdev->transport) != 0) {
      free(qdev);
      return NULL;
   }

   qfd_device_get_info(qdev->transport, &qdev->info);
   qnx_bo_slab_init(qdev);
   qdev->next_handle = 1;
   qdev->base.funcs = &qnx_device_funcs;
   qdev->base.version = FD_VERSION_SOFTPIN;
   qdev->base.bo_size = sizeof(struct qnx_bo);
   {
      const char *ts = getenv("QFD_THREADED_SUBMIT");
      if (!ts || strcmp(ts, "0") != 0) {
         if (util_queue_init(&qdev->base.submit_queue, "sq", 8, 1, 0, NULL))
            fprintf(stderr, "qnx_freedreno: threaded submit_queue enabled=1\n");
      }
   }
   return &qdev->base;
}

int
qnx_device_send_swap_buffer_msg(struct fd_device *dev, int swap_interval)
{
   if (!dev)
      return -EINVAL;
   return qfd_device_send_swap_buffer_msg(to_qnx_device(dev)->transport,
                                          swap_interval);
}
