#include "qfd_winsys.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

typedef struct mock_state {
   unsigned library_open_count;
   unsigned library_close_count;
   unsigned device_open_count;
   unsigned device_close_count;
   unsigned context_create_count;
   unsigned context_destroy_count;
   unsigned alloc_count;
   unsigned free_count;
   unsigned cache_count;
   unsigned submit_count;
   unsigned read_count;
   unsigned wait_count;
   unsigned smmu_map_count;
   unsigned smmu_unmap_count;
   unsigned swap_msg_count;
   int fail_getinfo;
   int fail_smmu_map;
   int last_swap_interval;
   void *last_smmu_vaddr;
   uint32_t last_smmu_size;
   uint32_t last_smmu_flags;
   uint32_t last_unmap_paddr_lo;
   uint32_t last_numibs;
   int allow_multi_ib;
   qnx_gsl_handle32_t context_handle;
   qnx_gsl_direct_ib32_t submitted_ib;
} mock_state_t;

static mock_state_t mock;

static int32_t mock_library_open(uint32_t flags)
{
   mock.library_open_count++;
   return flags == 0 ? 0 : -10;
}

static int32_t mock_library_close(void)
{
   mock.library_close_count++;
   return 0;
}

static const char *mock_library_version(void)
{
   return "mock-gsl-1";
}

static qnx_gsl_handle32_t mock_device_open(uint32_t device_id, uint32_t flags)
{
   mock.device_open_count++;
   return device_id == 1 && flags == 0 ? 0x11u : 0;
}

static int32_t mock_device_close(qnx_gsl_handle32_t device)
{
   mock.device_close_count++;
   return device == 0x11u ? 0 : -11;
}

static int32_t mock_device_getinfo(qnx_gsl_handle32_t device, void *info32)
{
   uint32_t *words = (uint32_t *)info32;
   unsigned i;

   if (mock.fail_getinfo)
      return -19;
   if (device != 0x11u)
      return -12;
   for (i = 0; i < QFD_DEVICE_INFO_WORDS; ++i)
      words[i] = 0xa3200000u + i;
   return 0;
}

static qnx_gsl_handle32_t mock_context_create(qnx_gsl_handle32_t device,
                                               uint32_t type,
                                               uint32_t flags)
{
   mock.context_create_count++;
   return device == 0x11u && type == QFD_CONTEXT_TYPE_3D && flags == 0x20u
                ? mock.context_handle
                : UINT32_MAX;
}

static int32_t mock_context_destroy(qnx_gsl_handle32_t device,
                                    qnx_gsl_handle32_t context)
{
   mock.context_destroy_count++;
   return device == 0x11u && context == mock.context_handle ? 0 : -13;
}

static int32_t mock_alloc(uint32_t size, uint32_t flags,
                          qnx_gsl_memdesc32_t *out)
{
   mock.alloc_count++;
   memset(out, 0, sizeof(*out));
   out->hostptr = 0x1000u;
   out->gpuaddr = 0x2000u;
   out->size = size;
   out->flags = flags;
   return 0;
}

static int32_t mock_free(qnx_gsl_memdesc32_t *memdesc)
{
   mock.free_count++;
   return memdesc->gpuaddr == 0x2000u ? 0 : -14;
}

static int32_t mock_cache(qnx_gsl_memdesc32_t *memdesc, uint32_t offset,
                          uint32_t size, uint32_t operation)
{
   mock.cache_count++;
   return memdesc->gpuaddr == 0x2000u && offset == 0x40u && size == 0x20u &&
                 (operation == QFD_CACHE_CLEAN ||
                  operation == QFD_CACHE_FLUSH)
                ? 0
                : -15;
}

static int32_t mock_smmu_map(void *vaddr, uint32_t size, uint32_t offset,
                             uint32_t reserved, uint32_t *gpuaddr_out,
                             uint32_t flags)
{
   mock.smmu_map_count++;
   if (mock.fail_smmu_map)
      return -20;
   if (vaddr == NULL || size == 0 || offset != 0 || reserved != 0 ||
       gpuaddr_out == NULL)
      return -21;
   mock.last_smmu_vaddr = vaddr;
   mock.last_smmu_size = size;
   mock.last_smmu_flags = flags;
   *gpuaddr_out = 0x3000u;
   return 0;
}

static int32_t mock_smmu_unmap(uint32_t gpuaddr, uint32_t size, uint32_t flags)
{
   mock.smmu_unmap_count++;
   if (gpuaddr != 0x3000u || size != mock.last_smmu_size || flags != 0u)
      return -22;
   mock.last_unmap_paddr_lo = gpuaddr;
   return 0;
}

static int32_t mock_send_swap_buffer_msg(int swap_interval)
{
   mock.swap_msg_count++;
   mock.last_swap_interval = swap_interval;
   return 0;
}

static int32_t mock_submit(qnx_gsl_handle32_t device,
                           qnx_gsl_handle32_t context,
                           const qnx_gsl_direct_ib32_t *ibs,
                           uint32_t num_ibs, uint32_t *timestamp,
                           uint32_t flags, const void *syncobj)
{
   mock.submit_count++;
   mock.last_numibs = num_ibs;
   if (mock.allow_multi_ib) {
      if (device != 0x11u || context != mock.context_handle || num_ibs == 0 ||
          syncobj != NULL)
         return -16;
      mock.submitted_ib = ibs[0];
      *timestamp = 77u + mock.submit_count;
      return 0;
   }
   if (device != 0x11u || context != 0x22u || num_ibs != 1 ||
       flags != 0x55u || syncobj != NULL)
      return -16;
   mock.submitted_ib = ibs[0];
   *timestamp = 77u;
   return 0;
}

static int32_t mock_read(qnx_gsl_handle32_t device,
                         qnx_gsl_handle32_t context, uint32_t type,
                         uint32_t *timestamp)
{
   mock.read_count++;
   if (device != 0x11u || context != 0x22u || type != 2u)
      return -17;
   *timestamp = 77u;
   return 0;
}

static int32_t mock_wait(qnx_gsl_handle32_t device,
                         qnx_gsl_handle32_t context, uint32_t timestamp,
                         uint32_t timeout)
{
   mock.wait_count++;
   return device == 0x11u && context == 0x22u && timestamp == 77u &&
                 timeout == 1000u
                ? 0
                : -18;
}

static qfd_gsl_dispatch_t mock_dispatch(void)
{
   qfd_gsl_dispatch_t dispatch;

   memset(&dispatch, 0, sizeof(dispatch));
   dispatch.library_open = mock_library_open;
   dispatch.library_close = mock_library_close;
   dispatch.library_version = mock_library_version;
   dispatch.device_open = mock_device_open;
   dispatch.device_close = mock_device_close;
   dispatch.device_getinfo = mock_device_getinfo;
   dispatch.context_create = mock_context_create;
   dispatch.context_destroy = mock_context_destroy;
   dispatch.memory_alloc_pure = mock_alloc;
   dispatch.memory_free_pure = mock_free;
   dispatch.memory_cacheoperation = mock_cache;
   dispatch.command_issueib_sync = mock_submit;
   dispatch.command_readtimestamp = mock_read;
   dispatch.command_waittimestamp = mock_wait;
   return dispatch;
}

#define CHECK(condition)                                                      \
   do                                                                         \
   {                                                                          \
      if (!(condition))                                                       \
      {                                                                       \
         fprintf(stderr, "selftest failure at line %d: %s\n", __LINE__,      \
                 #condition);                                                 \
         return 1;                                                            \
      }                                                                       \
   } while (0)

int main(void)
{
   qfd_gsl_dispatch_t dispatch = mock_dispatch();
   qfd_device_info_t info;
   qfd_device_t *device = NULL;
   qfd_pipe_t *pipe = NULL;
   qfd_bo_t *bo = NULL;
   qfd_ib_t ib;
   uint32_t timestamp = 0;

   memset(&mock, 0, sizeof(mock));
   mock.context_handle = 0x22u;
   CHECK(qfd_device_open("__qfd_library_that_does_not_exist__.so", 0, 0,
                         &device) == -ENOENT);
   CHECK(device == NULL);

   mock.fail_getinfo = 1;
   CHECK(qfd_device_open_dispatch(&dispatch, 0, 0, &device) == -19);
   CHECK(device == NULL);
   CHECK(mock.device_close_count == 1u);
   CHECK(mock.library_close_count == 1u);

   /* Context id zero is valid in the MU1316 ABI. */
   memset(&mock, 0, sizeof(mock));
   mock.context_handle = 0;
   CHECK(qfd_device_open_dispatch(&dispatch, 0, 0, &device) == 0);
   CHECK(qfd_pipe_new(device, QFD_CONTEXT_TYPE_3D, 0x20u, &pipe) == 0);
   CHECK(qfd_pipe_handle(pipe) == 0);
   CHECK(qfd_pipe_del(pipe) == 0);
   pipe = NULL;
   CHECK(qfd_device_close(device) == 0);
   device = NULL;

   memset(&mock, 0, sizeof(mock));
   mock.context_handle = 0x22u;
   CHECK(qfd_device_open_dispatch(&dispatch, 0, 0, &device) == 0);
   CHECK(device != NULL);
   CHECK(qfd_device_handle(device) == 0x11u);
   CHECK(strcmp(qfd_device_library_version(device), "mock-gsl-1") == 0);
   qfd_device_get_info(device, &info);
   CHECK(info.words[0] == 0xa3200000u);
   CHECK(info.words[7] == 0xa3200007u);

   CHECK(qfd_pipe_new(device, QFD_CONTEXT_TYPE_3D, 0x20u, &pipe) == 0);
   CHECK(qfd_pipe_handle(pipe) == 0x22u);
   CHECK(qfd_bo_new(device, 4096u, 0xc0300u, &bo) == 0);
   CHECK(qfd_bo_map(bo) == (void *)(uintptr_t)0x1000u);
   CHECK(qfd_bo_gpuaddr(bo) == 0x2000u);
   CHECK(qfd_bo_size(bo) == 4096u);
   CHECK(qfd_bo_flags(bo) == 0xc0300u);
   CHECK(qfd_device_close(device) == -EBUSY);

   CHECK(qfd_bo_cache(bo, 0x40u, 0x20u, QFD_CACHE_OPERATION_1) == 0);
   CHECK(qfd_bo_cache(bo, 0x40u, 0x20u, QFD_CACHE_FLUSH) == 0);
   CHECK(qfd_bo_cache(bo, 0x40u, 0x20u, 99u) == -EINVAL);
   CHECK(qfd_bo_cache(bo, 4080u, 32u, QFD_CACHE_OPERATION_1) == -ERANGE);

   ib.bo = bo;
   ib.offset_bytes = 0x40u;
   ib.size_dwords = 4u;
   CHECK(qfd_pipe_submit(pipe, &ib, 1, 0x55u, NULL, &timestamp) == 0);
   CHECK(timestamp == 77u);
   CHECK(mock.submitted_ib.gpuaddr_lo == 0x2040u);
   CHECK(mock.submitted_ib.gpuaddr_hi_or_pad == 0);
   CHECK(mock.submitted_ib.sizedwords == 4u);
   CHECK(mock.submitted_ib.ctrl_or_reserved == 0);

   ib.offset_bytes = 4092u;
   ib.size_dwords = 2u;
   CHECK(qfd_pipe_submit(pipe, &ib, 1, 0, NULL, &timestamp) == -ERANGE);
   CHECK(mock.submit_count == 1u);

   CHECK(qfd_pipe_read_timestamp(pipe, 2u, &timestamp) == 0);
   CHECK(timestamp == 77u);
   CHECK(qfd_pipe_wait_timestamp(pipe, timestamp, 1000u) == 0);
   CHECK(qfd_timestamp_after(1u, UINT32_MAX));
   CHECK(!qfd_timestamp_after(UINT32_MAX, 1u));

   CHECK(qfd_bo_del(bo) == 0);
   CHECK(qfd_pipe_del(pipe) == 0);
   CHECK(qfd_device_close(device) == 0);

   CHECK(mock.library_open_count == 1u);
   CHECK(mock.library_close_count == 1u);
   CHECK(mock.device_open_count == 1u);
   CHECK(mock.device_close_count == 1u);
   CHECK(mock.context_create_count == 1u);
   CHECK(mock.context_destroy_count == 1u);
   CHECK(mock.alloc_count == 1u);
   CHECK(mock.free_count == 1u);
   CHECK(mock.cache_count == 2u);
   CHECK(mock.submit_count == 1u);
   CHECK(mock.read_count == 1u);
   CHECK(mock.wait_count == 1u);

   /* Optional SMMU/swap fields left NULL must return -ENOSYS without breaking open. */
   {
      uint8_t dummy_buf[64];
      qfd_bo_t *ext_bo = NULL;

      memset(&mock, 0, sizeof(mock));
      mock.context_handle = 0x22u;
      CHECK(qfd_device_open_dispatch(&dispatch, 0, 0, &device) == 0);
      CHECK(qfd_bo_import_external(device, dummy_buf, 0x88000000u,
                                   sizeof(dummy_buf),
                                   QFD_SMMU_FLAGS_EGLSUB_SCREEN,
                                   &ext_bo) == -ENOSYS);
      CHECK(ext_bo == NULL);
      CHECK(qfd_device_send_swap_buffer_msg(device, 1) == -ENOSYS);
      CHECK(qfd_device_close(device) == 0);
      device = NULL;
   }

   /* Verify named flag constants match MHI2Q GSLKernel / eglsub-screen RE. */
   CHECK(QFD_CONTEXT_FLAG_NO_GMEM_ALLOC == 0x00000002u);
   CHECK(QFD_CONTEXT_FLAG_SAVE_GMEM == 0x00000008u);
   CHECK(QFD_CONTEXT_FLAG_PREAMBLE == 0x00000010u);
   CHECK(QFD_CONTEXT_FLAG_TRASH_STATE == 0x00000020u);
   CHECK(QFD_CONTEXT_FLAG_USER_GENERATED_TS == 0x00000080u);
   CHECK(QFD_CONTEXT_FLAGS_FREEDRENO_DEFAULT == 0x00000002u);
   CHECK(QFD_MEMFLAGS_UNCACHED == 0x00000000u);
   CHECK(QFD_MEMFLAGS_WRITECOMBINE == 0x04000000u);
   CHECK(QFD_MEMFLAGS_WRITETHROUGH == 0x08000000u);
   CHECK(QFD_MEMFLAGS_WRITEBACK == 0x0c000000u);
   CHECK(QFD_MEMFLAGS_GPUREADWRITE == 0x00000000u);
   CHECK(QFD_MEMFLAGS_ALIGN_4K == 0x000c0000u);
   CHECK(QFD_MEMFLAGS_FREEDRENO_DEFAULT == 0x000c0000u);
   CHECK(QFD_CACHE_CLEAN == 1 && QFD_CACHE_OPERATION_1 == 1);
   CHECK(QFD_CACHE_INVALIDATE == 2 && QFD_CACHE_OPERATION_2 == 2);
   CHECK(QFD_CACHE_FLUSH == 3);
   CHECK(QFD_SMMU_FLAGS_EGLSUB_SCREEN == 0x1600u);

   /* Wired SMMU import/unmap and swap buffer message tests. */
   {
      uint8_t ext_buf[128];
      qfd_bo_t *ext_bo = NULL;
      const uint32_t ext_size = 4096u * 32u;
      const uint32_t ext_paddr = 0x88100000u;

      dispatch.smmu_map = mock_smmu_map;
      dispatch.smmu_unmap = mock_smmu_unmap;
      dispatch.device_send_swap_buffer_msg = mock_send_swap_buffer_msg;

      memset(&mock, 0, sizeof(mock));
      mock.context_handle = 0x22u;
      CHECK(qfd_device_open_dispatch(&dispatch, 0, 0, &device) == 0);

      CHECK(qfd_bo_import_external(device, NULL, ext_paddr, ext_size,
                                   QFD_SMMU_FLAGS_EGLSUB_SCREEN,
                                   &ext_bo) == -EINVAL);
      CHECK(qfd_bo_import_external(device, ext_buf, ext_paddr, 0u,
                                   QFD_SMMU_FLAGS_EGLSUB_SCREEN,
                                   &ext_bo) == -EINVAL);

      mock.fail_smmu_map = 1;
      CHECK(qfd_bo_import_external(device, ext_buf, ext_paddr, ext_size,
                                   QFD_SMMU_FLAGS_EGLSUB_SCREEN,
                                   &ext_bo) == -20);
      CHECK(ext_bo == NULL);
      CHECK(mock.smmu_map_count == 1u);
      mock.fail_smmu_map = 0;

      CHECK(qfd_bo_import_external(device, ext_buf, ext_paddr, ext_size,
                                   QFD_SMMU_FLAGS_EGLSUB_SCREEN,
                                   &ext_bo) == 0);
      CHECK(ext_bo != NULL);
      CHECK(mock.smmu_map_count == 2u);
      CHECK(mock.last_smmu_vaddr == ext_buf);
      CHECK(mock.last_smmu_size == ext_size);
      CHECK(mock.last_smmu_flags == 0x1600u);
      CHECK(qfd_bo_map(ext_bo) == ext_buf);
      CHECK(qfd_bo_gpuaddr(ext_bo) == 0x3000u);
      CHECK(qfd_bo_size(ext_bo) == ext_size);
      CHECK(qfd_bo_flags(ext_bo) == 0x1600u);
      CHECK(qfd_bo_is_external(ext_bo) == 1);
      CHECK(qfd_bo_is_external(NULL) == 0);
      CHECK(qfd_device_close(device) == -EBUSY);

      CHECK(qfd_device_send_swap_buffer_msg(device, 1) == 0);
      CHECK(mock.swap_msg_count == 1u);
      CHECK(mock.last_swap_interval == 1);

      /* External BO cache ops (clean, invalidate, flush) and bounds checks. */
      CHECK(qfd_bo_cache(ext_bo, 0u, ext_size, QFD_CACHE_CLEAN) == 0);
      CHECK(qfd_bo_cache(ext_bo, 0u, ext_size, QFD_CACHE_INVALIDATE) == 0);
      CHECK(qfd_bo_cache(ext_bo, 0u, ext_size, QFD_CACHE_FLUSH) == 0);
      CHECK(qfd_bo_cache(ext_bo, 0u, ext_size, 99u) == -EINVAL);
      CHECK(qfd_bo_cache(ext_bo, ext_size, 4u, QFD_CACHE_INVALIDATE) == -ERANGE);

      CHECK(qfd_bo_del(ext_bo) == 0);
      ext_bo = NULL;
      CHECK(mock.smmu_unmap_count == 1u);
      CHECK(mock.last_unmap_paddr_lo == 0x3000u);
      CHECK(mock.free_count == 0u);

      CHECK(qfd_device_close(device) == 0);
      device = NULL;
   }

   /* Large IB batch submission regression (QFD_MAX_SUBMIT_IBS raised to 256). */
   {
      qfd_ib_t large_ibs[QFD_MAX_SUBMIT_IBS + 1u];
      uint32_t ts = 0;

      CHECK(QFD_MAX_SUBMIT_IBS == 256u);
      memset(&mock, 0, sizeof(mock));
      mock.context_handle = 0x24u;
      mock.allow_multi_ib = 1;
      CHECK(qfd_device_open_dispatch(&dispatch, 0, 0, &device) == 0);
      CHECK(qfd_pipe_new(device, QFD_CONTEXT_TYPE_3D, 0x20u, &pipe) == 0);
      CHECK(qfd_bo_new(device, 65536u, 0x040c0000u, &bo) == 0);

      for (uint32_t i = 0; i < QFD_MAX_SUBMIT_IBS + 1u; i++) {
         large_ibs[i].bo = bo;
         large_ibs[i].offset_bytes = 0u;
         large_ibs[i].size_dwords = 4u;
      }

      /* 128 IBs (formerly failed with -E2BIG at 64) must succeed. */
      CHECK(qfd_pipe_submit(pipe, large_ibs, 128u, 0u, NULL, &ts) == 0);
      CHECK(mock.last_numibs == 128u);
      CHECK(qfd_pipe_submit(pipe, large_ibs, QFD_MAX_SUBMIT_IBS, 0u, NULL,
                            &ts) == 0);
      CHECK(mock.last_numibs == QFD_MAX_SUBMIT_IBS);
      /* Over-limit must return -EINVAL cleanly. */
      CHECK(qfd_pipe_submit(pipe, large_ibs, QFD_MAX_SUBMIT_IBS + 1u, 0u, NULL,
                            &ts) == -EINVAL);

      CHECK(qfd_bo_del(bo) == 0);
      bo = NULL;
      CHECK(qfd_pipe_del(pipe) == 0);
      pipe = NULL;
      CHECK(qfd_device_close(device) == 0);
      device = NULL;
   }

   puts("qfd_winsys_selftest: PASS");
   return 0;
}

#undef CHECK
