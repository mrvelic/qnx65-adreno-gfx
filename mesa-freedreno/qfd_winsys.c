#include "qfd_winsys.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#ifdef __QNXNTO__
#include <arm/mmu.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syspage.h>
#include <unistd.h>
#endif

struct qfd_device {
   qfd_gsl_dispatch_t gsl;
   void *library;
   qnx_gsl_handle32_t handle;
   qfd_device_info_t info;
   const char *library_version;
   uint32_t pipe_count;
   uint32_t bo_count;
   int library_is_open;
   pthread_mutex_t mem_lock;
};

struct qfd_pipe {
   qfd_device_t *device;
   qnx_gsl_handle32_t handle;
};

struct qfd_bo {
   qfd_device_t *device;
   qnx_gsl_memdesc32_t memdesc;
   uint32_t alloc_flags;
   void *external_vaddr;
   uint32_t external_paddr_lo;
   int is_external;
#ifdef __QNXNTO__
   void *wc_ptr;
   size_t wc_size;
#endif
};

#ifdef __QNXNTO__
/* ARMv7 Normal Non-Cacheable (Write-Combining), Shareable, Execute-Never
 * small-page PTE attributes from public QNX 6.5 <arm/mmu.h> and ARMv7 ARM
 * (TEX[2:0]=001, C=0, B=0, S=1, XN=1 -> 0x441). */
#define QFD_WC_DEFAULT_SPECIAL \
   ((unsigned int)(ARM_PTE_V6_S | ARM_PTE_V6_SP_TEX(1) | ARM_PTE_V6_SP_XN))

static int g_wc_inited = 0;
static unsigned int g_wc_special = 0;
static unsigned int g_wc_upte_rw = 0;
static unsigned int g_wc_upte_ro = 0;
static unsigned int g_wc_mask_nc = 0;
static int g_wc_logged_bo = 0;
#ifndef SHM_ANON
static unsigned int g_wc_shm_seq = 0;
#endif

static int qfd_env_nonzero(const char *name)
{
   const char *val = getenv(name);
   return val != NULL && val[0] != '\0' && strcmp(val, "0") != 0;
}

static void qfd_wc_init_once(void)
{
   const char *env;
   unsigned int special = QFD_WC_DEFAULT_SPECIAL;
   unsigned int upte_rw = 0;
   unsigned int upte_ro = 0;
   unsigned int mask_nc = 0;
   int state;

   if (__atomic_load_n(&g_wc_inited, __ATOMIC_ACQUIRE) == 2)
      return;
   state = __sync_val_compare_and_swap(&g_wc_inited, 0, 1);
   if (state != 0)
   {
      while (__atomic_load_n(&g_wc_inited, __ATOMIC_ACQUIRE) != 2)
      {
      }
      return;
   }

   env = getenv("QFD_WC_REMAP");
   if (env != NULL && env[0] != '\0')
   {
      char *end = NULL;
      unsigned long parsed;

      errno = 0;
      parsed = strtoul(env, &end, 0);
      if (errno == 0 && end != env && *end == '\0')
      {
         if (parsed == 0ul)
            special = 0u;
         else if (parsed == 1ul)
            special = QFD_WC_DEFAULT_SPECIAL;
         else if (parsed > 1ul && parsed <= (unsigned long)UINT_MAX)
            special = (unsigned int)parsed;
      }
   }

   if (_syspage_ptr != NULL &&
       _syspage_ptr->un.arm.cpu.entry_size >= sizeof(struct arm_cpu_entry))
   {
      const struct arm_cpu_entry *arm_cpu = SYSPAGE_CPU_ENTRY(arm, cpu);
      if (arm_cpu != NULL)
      {
         upte_rw = (unsigned int)arm_cpu->upte_rw;
         upte_ro = (unsigned int)arm_cpu->upte_ro;
         mask_nc = (unsigned int)arm_cpu->mask_nc;
      }
   }

   g_wc_upte_rw = upte_rw;
   g_wc_upte_ro = upte_ro;
   g_wc_mask_nc = mask_nc;
   g_wc_special = special;
   __atomic_store_n(&g_wc_inited, 2, __ATOMIC_RELEASE);

   if (qfd_env_nonzero("QFD_WC_DEBUG") || qfd_env_nonzero("QFD_PERF") ||
       qfd_env_nonzero("QFD_PERF_STATS"))
   {
      fprintf(stderr,
              "qfd_wc: syspage upte_rw=0x%x upte_ro=0x%x mask_nc=0x%x special=0x%x\n",
              upte_rw, upte_ro, mask_nc, special);
   }
}

static void qfd_bo_try_wc_remap(qfd_bo_t *bo)
{
   unsigned int special;
   void *orig_ptr;
   size_t map_size;
   off64_t paddr = 0;
   size_t contig_len = 0;
   int saved_errno = 0;
   int rc;

   qfd_wc_init_once();
   special = g_wc_special;
   if (special == 0u)
      return;
   if (bo->is_external || (bo->alloc_flags & QFD_MEMFLAGS_CACHED_BIT) != 0u)
      return;
   if (bo->memdesc.size < 4096u || bo->memdesc.hostptr == 0u)
      return;

   orig_ptr = (void *)(uintptr_t)bo->memdesc.hostptr;
   if (((uintptr_t)orig_ptr & 4095u) != 0u)
      return;

   map_size = ((size_t)bo->memdesc.size + 4095u) & ~(size_t)4095u;
   rc = mem_offset64(orig_ptr, NOFD, map_size, &paddr, &contig_len);
   if (rc != 0)
   {
      saved_errno = errno;
   }
   else if (paddr < 0 || ((uint64_t)paddr & 4095u) != 0u ||
            contig_len < map_size)
   {
      saved_errno = ENOMEM;
   }
   else
   {
      int fd;
#ifdef SHM_ANON
      fd = shm_open(SHM_ANON, O_RDWR, 0);
#else
      char shm_name[64];
      unsigned int seq = __sync_add_and_fetch(&g_wc_shm_seq, 1u);

      snprintf(shm_name, sizeof(shm_name), "/qfd_wc_%d_%u", (int)getpid(), seq);
      fd = shm_open(shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
      if (fd >= 0)
         (void)shm_unlink(shm_name);
#endif
      if (fd < 0)
      {
         saved_errno = errno;
      }
      else
      {
         if (shm_ctl_special(fd, SHMCTL_PHYS, (uint64_t)paddr,
                             (uint64_t)map_size, special) != 0)
         {
            saved_errno = errno;
         }
         else
         {
            void *wc_ptr = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
                                MAP_SHARED, fd, 0);
            if (wc_ptr == MAP_FAILED)
            {
               saved_errno = errno;
            }
            else
            {
               bo->wc_ptr = wc_ptr;
               bo->wc_size = map_size;
            }
         }
         (void)close(fd);
      }
   }

   if (__sync_bool_compare_and_swap(&g_wc_logged_bo, 0, 1))
   {
      if (bo->wc_ptr != NULL)
      {
         if (qfd_env_nonzero("QFD_WC_DEBUG") || qfd_env_nonzero("QFD_PERF") ||
             qfd_env_nonzero("QFD_PERF_STATS"))
         {
            fprintf(stderr,
                    "qfd_wc: upte_rw=0x%x mask_nc=0x%x special=0x%x "
                    "paddr=0x%llx contig=%zu/%zu -> OK\n",
                    g_wc_upte_rw, g_wc_mask_nc, special,
                    (unsigned long long)paddr, contig_len, map_size);
         }
      }
      else
      {
         fprintf(stderr,
                 "qfd_wc: upte_rw=0x%x mask_nc=0x%x special=0x%x "
                 "paddr=0x%llx contig=%zu/%zu -> fallback(errno=%d)\n",
                 g_wc_upte_rw, g_wc_mask_nc, special,
                 (unsigned long long)paddr, contig_len, map_size,
                 saved_errno);
      }
   }
}
#endif

static int qfd_dispatch_is_complete(const qfd_gsl_dispatch_t *gsl)
{
   return gsl != NULL && gsl->library_open != NULL &&
          gsl->library_close != NULL && gsl->library_version != NULL &&
          gsl->device_open != NULL && gsl->device_close != NULL &&
          gsl->device_getinfo != NULL && gsl->context_create != NULL &&
          gsl->context_destroy != NULL && gsl->memory_alloc_pure != NULL &&
          gsl->memory_free_pure != NULL &&
          gsl->memory_cacheoperation != NULL &&
          gsl->command_issueib_sync != NULL &&
          gsl->command_readtimestamp != NULL &&
          gsl->command_waittimestamp != NULL;
}

static int qfd_load_symbol(void *library, const char *name, void *out,
                           size_t out_size)
{
   const char *error;
   void *symbol;

   if (out_size != sizeof(symbol))
      return -EINVAL;

   dlerror();
   symbol = dlsym(library, name);
   error = dlerror();
   if (error != NULL || symbol == NULL)
      return -ENOENT;

   memcpy(out, &symbol, sizeof(symbol));
   return 0;
}

#define QFD_LOAD(gsl, library, field, name)                                  \
   do                                                                         \
   {                                                                          \
      int load_status = qfd_load_symbol((library), (name), &(gsl)->field,     \
                                        sizeof((gsl)->field));                \
      if (load_status != 0)                                                   \
         return load_status;                                                  \
   } while (0)

#define QFD_LOAD_OPT(gsl, library, field, name)                              \
   do                                                                         \
   {                                                                          \
      (void)qfd_load_symbol((library), (name), &(gsl)->field,                 \
                            sizeof((gsl)->field));                            \
   } while (0)

static int qfd_load_dispatch(void *library, qfd_gsl_dispatch_t *gsl)
{
   memset(gsl, 0, sizeof(*gsl));
   QFD_LOAD(gsl, library, library_open, "gsl_library_open");
   QFD_LOAD(gsl, library, library_close, "gsl_library_close");
   QFD_LOAD(gsl, library, library_version, "gsl_library_version");
   QFD_LOAD(gsl, library, device_open, "gsl_device_open");
   QFD_LOAD(gsl, library, device_close, "gsl_device_close");
   QFD_LOAD(gsl, library, device_getinfo, "gsl_device_getinfo");
   QFD_LOAD(gsl, library, context_create, "gsl_context_create");
   QFD_LOAD(gsl, library, context_destroy, "gsl_context_destroy");
   QFD_LOAD(gsl, library, memory_alloc_pure, "gsl_memory_alloc_pure");
   QFD_LOAD(gsl, library, memory_free_pure, "gsl_memory_free_pure");
   QFD_LOAD(gsl, library, memory_cacheoperation,
            "gsl_memory_cacheoperation");
   QFD_LOAD(gsl, library, command_issueib_sync,
            "gsl_command_issueib_sync");
   QFD_LOAD(gsl, library, command_readtimestamp,
            "gsl_command_readtimestamp");
   QFD_LOAD(gsl, library, command_waittimestamp,
            "gsl_command_waittimestamp");
   QFD_LOAD_OPT(gsl, library, smmu_map, "gsl_smmu_map");
   QFD_LOAD_OPT(gsl, library, smmu_unmap, "gsl_smmu_unmap");
   QFD_LOAD_OPT(gsl, library, device_send_swap_buffer_msg,
                "gsl_device_send_swap_buffer_msg");
   return 0;
}

#undef QFD_LOAD_OPT
#undef QFD_LOAD

int qfd_device_open_dispatch(const qfd_gsl_dispatch_t *dispatch,
                             uint32_t library_flags,
                             uint32_t device_flags,
                             qfd_device_t **out_device)
{
   qfd_device_t *device;
   int status;

   if (out_device == NULL)
      return -EINVAL;
   *out_device = NULL;
   if (!qfd_dispatch_is_complete(dispatch))
      return -EINVAL;

   device = (qfd_device_t *)calloc(1, sizeof(*device));
   if (device == NULL)
      return -ENOMEM;
   device->gsl = *dispatch;
   pthread_mutex_init(&device->mem_lock, NULL);

   status = device->gsl.library_open(library_flags);
   if (status != 0)
   {
      pthread_mutex_destroy(&device->mem_lock);
      free(device);
      return status;
   }
   device->library_is_open = 1;
   device->library_version = device->gsl.library_version();

   device->handle = device->gsl.device_open(1, device_flags);
   if (device->handle == 0 || device->handle == UINT32_MAX)
   {
      device->gsl.library_close();
      pthread_mutex_destroy(&device->mem_lock);
      free(device);
      return -ENODEV;
   }

   status = device->gsl.device_getinfo(device->handle, device->info.words);
   if (status != 0)
   {
      device->gsl.device_close(device->handle);
      device->gsl.library_close();
      pthread_mutex_destroy(&device->mem_lock);
      free(device);
      return status;
   }

#ifdef __QNXNTO__
   qfd_wc_init_once();
#endif

   *out_device = device;
   return 0;
}

int qfd_device_open(const char *library_path, uint32_t library_flags,
                    uint32_t device_flags, qfd_device_t **out_device)
{
   qfd_gsl_dispatch_t dispatch;
   qfd_device_t *device;
   void *library;
   int status;

   if (out_device == NULL)
      return -EINVAL;
   *out_device = NULL;

   if (library_path == NULL)
      library_path = "libGSLUser.so";
   library = dlopen(library_path, RTLD_NOW | RTLD_LOCAL);
   if (library == NULL)
      return -ENOENT;

   status = qfd_load_dispatch(library, &dispatch);
   if (status != 0)
   {
      dlclose(library);
      return status;
   }

   status = qfd_device_open_dispatch(&dispatch, library_flags, device_flags,
                                     &device);
   if (status != 0)
   {
      dlclose(library);
      return status;
   }

   device->library = library;
   *out_device = device;
   return 0;
}

int qfd_device_close(qfd_device_t *device)
{
   void *library;
   int result = 0;
   int status;

   if (device == NULL)
      return 0;
   if (device->pipe_count != 0 || device->bo_count != 0)
      return -EBUSY;

   library = device->library;
   if (device->handle != 0 && device->handle != UINT32_MAX)
   {
      status = device->gsl.device_close(device->handle);
      if (status != 0)
         result = status;
   }
   if (device->library_is_open)
   {
      status = device->gsl.library_close();
      if (result == 0 && status != 0)
         result = status;
   }

   pthread_mutex_destroy(&device->mem_lock);
   memset(device, 0, sizeof(*device));
   free(device);
   if (library != NULL)
      dlclose(library);
   return result;
}

const char *qfd_device_library_version(const qfd_device_t *device)
{
   return device != NULL ? device->library_version : NULL;
}

qnx_gsl_handle32_t qfd_device_handle(const qfd_device_t *device)
{
   return device != NULL ? device->handle : 0;
}

void qfd_device_get_info(const qfd_device_t *device,
                         qfd_device_info_t *out_info)
{
   if (out_info == NULL)
      return;
   if (device == NULL)
      memset(out_info, 0, sizeof(*out_info));
   else
      *out_info = device->info;
}

int qfd_device_send_swap_buffer_msg(qfd_device_t *device, int swap_interval)
{
   if (device == NULL)
      return -EINVAL;
   if (device->gsl.device_send_swap_buffer_msg == NULL)
      return -ENOSYS;
   return device->gsl.device_send_swap_buffer_msg(swap_interval);
}

int qfd_pipe_new(qfd_device_t *device, uint32_t context_type,
                 uint32_t context_flags, qfd_pipe_t **out_pipe)
{
   qfd_pipe_t *pipe;

   if (out_pipe == NULL)
      return -EINVAL;
   *out_pipe = NULL;
   if (device == NULL)
      return -EINVAL;

   pipe = (qfd_pipe_t *)calloc(1, sizeof(*pipe));
   if (pipe == NULL)
      return -ENOMEM;
   pipe->device = device;
   pipe->handle = device->gsl.context_create(device->handle, context_type,
                                             context_flags);
   /* MU1316 OpenGLES20 accepts context 0 and rejects only 0xffffffff
    * (stock call site 0x9f40c..0x9f420).  The QEMU server also deliberately
    * assigns context ids starting at zero. */
   if (pipe->handle == UINT32_MAX)
   {
      free(pipe);
      return -ENODEV;
   }

   device->pipe_count++;
   *out_pipe = pipe;
   return 0;
}

int qfd_pipe_del(qfd_pipe_t *pipe)
{
   qfd_device_t *device;
   int status;

   if (pipe == NULL)
      return 0;
   device = pipe->device;
   status = device->gsl.context_destroy(device->handle, pipe->handle);
   if (device->pipe_count != 0)
      device->pipe_count--;
   memset(pipe, 0, sizeof(*pipe));
   free(pipe);
   return status;
}

qnx_gsl_handle32_t qfd_pipe_handle(const qfd_pipe_t *pipe)
{
   return pipe != NULL ? pipe->handle : 0;
}

int qfd_bo_new_ex(qfd_device_t *device, uint32_t size, uint32_t allocation_flags,
                  int allow_wc_remap, qfd_bo_t **out_bo)
{
   qfd_bo_t *bo;
   int status;

   if (out_bo == NULL)
      return -EINVAL;
   *out_bo = NULL;
   if (device == NULL || size == 0)
      return -EINVAL;

   bo = (qfd_bo_t *)calloc(1, sizeof(*bo));
   if (bo == NULL)
      return -ENOMEM;
   bo->device = device;
   bo->alloc_flags = allocation_flags;

   pthread_mutex_lock(&device->mem_lock);
   status = device->gsl.memory_alloc_pure(size, allocation_flags,
                                          &bo->memdesc);
   if (status != 0)
   {
      pthread_mutex_unlock(&device->mem_lock);
      free(bo);
      return status;
   }

   if ((bo->memdesc.gpuaddr >> 32) != 0 || bo->memdesc.gpuaddr == 0 ||
       bo->memdesc.size < size || bo->memdesc.size > UINT32_MAX)
   {
      device->gsl.memory_free_pure(&bo->memdesc);
      pthread_mutex_unlock(&device->mem_lock);
      free(bo);
      return -EOVERFLOW;
   }

#ifdef __QNXNTO__
   if (allow_wc_remap)
      qfd_bo_try_wc_remap(bo);
#else
   (void)allow_wc_remap;
#endif

   device->bo_count++;
   pthread_mutex_unlock(&device->mem_lock);
   *out_bo = bo;
   return 0;
}

int qfd_bo_new(qfd_device_t *device, uint32_t size, uint32_t allocation_flags,
               qfd_bo_t **out_bo)
{
   return qfd_bo_new_ex(device, size, allocation_flags, 1, out_bo);
}

int qfd_bo_import_external(qfd_device_t *device, void *vaddr,
                           uint32_t paddr_lo, uint32_t size,
                           uint32_t smmu_flags, qfd_bo_t **out_bo)
{
   qfd_bo_t *bo;
   uint32_t gpuaddr = 0;
   int status;

   if (out_bo == NULL)
      return -EINVAL;
   *out_bo = NULL;
   if (device == NULL || vaddr == NULL || size == 0)
      return -EINVAL;
   if (device->gsl.smmu_map == NULL || device->gsl.smmu_unmap == NULL)
      return -ENOSYS;

   bo = (qfd_bo_t *)calloc(1, sizeof(*bo));
   if (bo == NULL)
      return -ENOMEM;

   pthread_mutex_lock(&device->mem_lock);
   status = device->gsl.smmu_map(vaddr, size, 0u, 0u, &gpuaddr, smmu_flags);
   if (status != 0)
   {
      pthread_mutex_unlock(&device->mem_lock);
      free(bo);
      return status;
   }
   if (gpuaddr == 0)
   {
      (void)device->gsl.smmu_unmap(gpuaddr, size, 0u);
      pthread_mutex_unlock(&device->mem_lock);
      free(bo);
      return -EOVERFLOW;
   }

   bo->device = device;
   bo->is_external = 1;
   bo->external_vaddr = vaddr;
   bo->external_paddr_lo = paddr_lo;
   bo->memdesc.hostptr = (qnx_gsl_ptr32_t)(uintptr_t)vaddr;
   bo->memdesc.gpuaddr = gpuaddr;
   bo->memdesc.size = size;
   bo->memdesc.flags = smmu_flags;

   device->bo_count++;
   pthread_mutex_unlock(&device->mem_lock);
   *out_bo = bo;
   return 0;
}

int qfd_bo_del(qfd_bo_t *bo)
{
   qfd_device_t *device;
   int status;

   if (bo == NULL)
      return 0;
   device = bo->device;
   pthread_mutex_lock(&device->mem_lock);
#ifdef __QNXNTO__
   if (bo->wc_ptr != NULL)
   {
      (void)munmap(bo->wc_ptr, bo->wc_size);
      bo->wc_ptr = NULL;
      bo->wc_size = 0;
   }
#endif
   if (bo->is_external)
      status = device->gsl.smmu_unmap != NULL
                     ? device->gsl.smmu_unmap((uint32_t)bo->memdesc.gpuaddr,
                                              (uint32_t)bo->memdesc.size, 0u)
                     : -ENOSYS;
   else
      status = device->gsl.memory_free_pure(&bo->memdesc);
   if (device->bo_count != 0)
      device->bo_count--;
   pthread_mutex_unlock(&device->mem_lock);
   memset(bo, 0, sizeof(*bo));
   free(bo);
   return status;
}

void *qfd_bo_map(const qfd_bo_t *bo)
{
   if (bo == NULL)
      return NULL;
   if (bo->is_external)
      return bo->external_vaddr;
#ifdef __QNXNTO__
   if (bo->wc_ptr != NULL)
      return bo->wc_ptr;
#endif
   return (void *)(uintptr_t)bo->memdesc.hostptr;
}

uint32_t qfd_bo_gpuaddr(const qfd_bo_t *bo)
{
   return bo != NULL ? (uint32_t)bo->memdesc.gpuaddr : 0;
}

uint32_t qfd_bo_size(const qfd_bo_t *bo)
{
   return bo != NULL ? (uint32_t)bo->memdesc.size : 0;
}

uint64_t qfd_bo_flags(const qfd_bo_t *bo)
{
   return bo != NULL ? bo->memdesc.flags : 0;
}

uint32_t qfd_bo_alloc_flags(const qfd_bo_t *bo)
{
   return bo != NULL ? bo->alloc_flags : 0;
}

int qfd_bo_is_external(const qfd_bo_t *bo)
{
   return (bo != NULL && bo->is_external != 0) ? 1 : 0;
}

static int qfd_range_valid(const qfd_bo_t *bo, uint32_t offset,
                           uint32_t size)
{
   uint64_t end;

   if (bo == NULL || size == 0)
      return 0;
   end = (uint64_t)offset + size;
   return end <= bo->memdesc.size;
}

int qfd_bo_cache(qfd_bo_t *bo, uint32_t offset_bytes, uint32_t size_bytes,
                 uint32_t operation)
{
   if (!qfd_range_valid(bo, offset_bytes, size_bytes))
      return -ERANGE;
   if (operation != QFD_CACHE_CLEAN &&
       operation != QFD_CACHE_INVALIDATE &&
       operation != QFD_CACHE_FLUSH)
      return -EINVAL;
   if (bo->is_external)
   {
#ifdef __QNXNTO__
      uintptr_t start = (uintptr_t)bo->external_vaddr + offset_bytes;
      uintptr_t aligned = start & ~(uintptr_t)4095u;
      size_t len = (size_t)(start - aligned) + size_bytes;
      int msync_flags = 0x02000000; /* MS_CACHE_ONLY, matching GSLKernel & eglsub-screen.so */

      if (operation == QFD_CACHE_CLEAN || operation == QFD_CACHE_FLUSH)
         msync_flags |= 0x2; /* MS_SYNC */
      if (operation == QFD_CACHE_INVALIDATE || operation == QFD_CACHE_FLUSH)
         msync_flags |= 0x4; /* MS_INVALIDATE */
      /* Stock GSLKernel (FUN_000404b4) and eglsub-screen.so always munlock()
       * immediately before msync(). */
      (void)munlock((void *)aligned, len);
      return msync((void *)aligned, len, msync_flags) == 0 ? 0 : -errno;
#else
      return 0;
#endif
   }
   return bo->device->gsl.memory_cacheoperation(&bo->memdesc, offset_bytes,
                                                size_bytes, operation);
}

int qfd_pipe_submit(qfd_pipe_t *pipe, const qfd_ib_t *ibs, uint32_t num_ibs,
                    uint32_t submit_flags, const void *syncobj,
                    uint32_t *inout_timestamp)
{
   qnx_gsl_direct_ib32_t direct[QFD_MAX_SUBMIT_IBS];
   uint32_t i;

   if (pipe == NULL || ibs == NULL || inout_timestamp == NULL ||
       num_ibs == 0 || num_ibs > QFD_MAX_SUBMIT_IBS)
      return -EINVAL;

   for (i = 0; i < num_ibs; ++i)
   {
      uint64_t size_bytes = (uint64_t)ibs[i].size_dwords * 4u;
      uint64_t gpuaddr;

      if (ibs[i].bo == NULL || ibs[i].bo->device != pipe->device ||
          (ibs[i].offset_bytes & 3u) != 0 || size_bytes == 0 ||
          size_bytes > UINT32_MAX ||
          !qfd_range_valid(ibs[i].bo, ibs[i].offset_bytes,
                           (uint32_t)size_bytes))
         return -ERANGE;

      gpuaddr = ibs[i].bo->memdesc.gpuaddr + ibs[i].offset_bytes;
      if (gpuaddr > UINT32_MAX)
         return -EOVERFLOW;

      direct[i].gpuaddr_lo = (uint32_t)gpuaddr;
      direct[i].gpuaddr_hi_or_pad = 0;
      direct[i].sizedwords = ibs[i].size_dwords;
      direct[i].ctrl_or_reserved = 0;
   }

   /* Drain ARMv7 write-combining / store buffers to PoC before handing IBs to GSL. */
#if defined(__ARM_ARCH_7A__) || defined(__ARM_ARCH_7__)
   __asm__ __volatile__("dsb sy" ::: "memory");
#else
   __sync_synchronize();
#endif

   return pipe->device->gsl.command_issueib_sync(
         pipe->device->handle, pipe->handle, direct, num_ibs,
         inout_timestamp, submit_flags, syncobj);
}

int qfd_pipe_read_timestamp(qfd_pipe_t *pipe, uint32_t timestamp_type,
                            uint32_t *out_timestamp)
{
   if (pipe == NULL || out_timestamp == NULL)
      return -EINVAL;
   return pipe->device->gsl.command_readtimestamp(
         pipe->device->handle, pipe->handle, timestamp_type, out_timestamp);
}

int qfd_pipe_wait_timestamp(qfd_pipe_t *pipe, uint32_t timestamp,
                            uint32_t timeout)
{
   if (pipe == NULL)
      return -EINVAL;
   return pipe->device->gsl.command_waittimestamp(
         pipe->device->handle, pipe->handle, timestamp, timeout);
}

int qfd_timestamp_after(uint32_t a, uint32_t b)
{
   return (int32_t)(a - b) > 0;
}
