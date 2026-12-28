#ifndef FREEDRENO_QNX_PRIV_H
#define FREEDRENO_QNX_PRIV_H

#include "drm/freedreno_priv.h"
#include "drm/freedreno_ringbuffer_sp.h"
#include "qfd_winsys.h"

struct qnx_bo_slab;

struct qnx_device {
   struct fd_device base;
   qfd_device_t *transport;
   qfd_device_info_t info;
   uint32_t next_handle;
   simple_mtx_t slab_lock;
   struct qnx_bo_slab *slabs;
   uint32_t slab_count;
   uint32_t empty_slabs;
   uint32_t slab_max_bytes;
   int slab_enabled;
   int slab_logged;
};
FD_DEFINE_CAST(fd_device, qnx_device);

struct qnx_pipe {
   struct fd_pipe base;
   qfd_pipe_t *transport;
   uint32_t last_timestamp;
};
FD_DEFINE_CAST(fd_pipe, qnx_pipe);

struct qnx_bo {
   struct fd_bo base;
   qfd_bo_t *transport;
   struct qnx_bo_slab *slab;
   uint32_t slab_offset;
   uint16_t slab_page;
   uint16_t slab_pages;
};
FD_DEFINE_CAST(fd_bo, qnx_bo);

void qnx_bo_slab_init(struct qnx_device *qdev);
void qnx_bo_slab_fini(struct qnx_device *qdev);

struct fd_device *qnx_device_new(void);
int qnx_device_send_swap_buffer_msg(struct fd_device *dev, int swap_interval);
uint32_t qnx_env_u32(const char *name, uint32_t fallback);
struct fd_bo *qnx_bo_new(struct fd_device *dev, uint32_t size,
                         uint32_t flags);
struct fd_bo *qnx_bo_from_external(struct fd_device *dev, void *vaddr,
                                   uint32_t paddr_lo, uint32_t size,
                                   uint32_t smmu_flags);
struct fd_bo *qnx_bo_from_handle(struct fd_device *dev, uint32_t size,
                                 uint32_t handle);
uint32_t qnx_handle_from_dmabuf(struct fd_device *dev, int fd);
struct fd_bo *qnx_bo_from_dmabuf(struct fd_device *dev, int fd);
void qnx_bo_close_handle(struct fd_bo *bo);
struct fd_pipe *qnx_pipe_new(struct fd_device *dev, enum fd_pipe_id id,
                             unsigned prio);
struct fd_submit *qnx_submit_sp_new(struct fd_pipe *pipe);

struct qnx_perf_counters {
   uint64_t last_report_us;
   uint32_t bo_new_cnt;
   uint64_t bo_new_us;
   uint32_t bo_destroy_cnt;
   uint64_t bo_destroy_wait_us;
   uint64_t bo_destroy_del_us;
   uint32_t bo_prep_cnt;
   uint64_t bo_prep_us;
   uint32_t submit_cnt;
   uint32_t submit_chunks;
   uint32_t submit_ibs;
   uint32_t submit_bos;
   uint64_t submit_clean_us;
   uint64_t submit_gsl_us;
   uint32_t wait_cnt;
   uint64_t wait_us;
   uint32_t ts_read_cnt;
   uint64_t ts_read_us;
};

extern struct qnx_perf_counters g_qnx_perf;
int qnx_perf_enabled(void);
uint64_t qnx_perf_now_us(void);
void qnx_perf_maybe_report(uint64_t now_us);

#endif
