/*
 * Standalone QNX Screen SMMU-import probe for MHI2Q Adreno 320.
 *
 * Opens a QNX Screen context + window via libscreen.so.1, allocates Screen
 * window buffers, queries POINTER / STRIDE / BUFFER_SIZE / PHYSICAL_ADDRESS,
 * computes size = stride * ((height + 31) & ~31) (matching eglsub-screen.so),
 * imports the buffer into GSL via qfd_bo_import_external(..., 0x1600u, &bo),
 * optionally runs a CP_MEM_WRITE into the imported buffer (--memwrite), and
 * unmaps/tears down cleanly.
 */

#include "qfd_winsys.h"

#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define QFD_A3XX_CP_MEM_WRITE 0x3du
#define QFD_TYPE3_HEADER(opcode, payload_dwords)                              \
   (0xc0000000u | (((payload_dwords) - 1u) << 16) | ((opcode) << 8))

typedef void *qfd_screen_context_t;
typedef void *qfd_screen_window_t;
typedef void *qfd_screen_buffer_t;

typedef int (*qfd_screen_create_context_fn)(qfd_screen_context_t *, int);
typedef int (*qfd_screen_destroy_context_fn)(qfd_screen_context_t);
typedef int (*qfd_screen_create_window_fn)(qfd_screen_window_t *,
                                           qfd_screen_context_t);
typedef int (*qfd_screen_destroy_window_fn)(qfd_screen_window_t);
typedef int (*qfd_screen_set_window_property_iv_fn)(qfd_screen_window_t, int,
                                                    const int *);
typedef int (*qfd_screen_get_window_property_iv_fn)(qfd_screen_window_t, int,
                                                    int *);
typedef int (*qfd_screen_get_window_property_pv_fn)(qfd_screen_window_t, int,
                                                    void **);
typedef int (*qfd_screen_create_window_buffers_fn)(qfd_screen_window_t, int);
typedef int (*qfd_screen_destroy_window_buffers_fn)(qfd_screen_window_t);
typedef int (*qfd_screen_get_buffer_property_iv_fn)(qfd_screen_buffer_t, int,
                                                    int *);
typedef int (*qfd_screen_get_buffer_property_pv_fn)(qfd_screen_buffer_t, int,
                                                    void **);
typedef int (*qfd_screen_get_buffer_property_llv_fn)(qfd_screen_buffer_t, int,
                                                     long long *);

enum {
   QFD_SCREEN_PROPERTY_BUFFER_SIZE = 0x05,
   QFD_SCREEN_PROPERTY_FORMAT = 0x0e,
   QFD_SCREEN_PROPERTY_POINTER = 0x22,
   QFD_SCREEN_PROPERTY_RENDER_BUFFERS = 0x25,
   QFD_SCREEN_PROPERTY_SIZE = 0x28,
   QFD_SCREEN_PROPERTY_STRIDE = 0x2c,
   QFD_SCREEN_PROPERTY_USAGE = 0x30,
   QFD_SCREEN_PROPERTY_RENDER_BUFFER_COUNT = 0x35,
   QFD_SCREEN_PROPERTY_PHYSICAL_ADDRESS = 0x37
};

enum {
   QFD_SCREEN_FORMAT_RGBA8888 = 8,
   QFD_SCREEN_USAGE_READ = 1 << 1,
   QFD_SCREEN_USAGE_WRITE = 1 << 2,
   QFD_SCREEN_USAGE_NATIVE = 1 << 3,
   QFD_SCREEN_USAGE_OPENGL_ES2 = 1 << 5
};

typedef struct qfd_screen_api {
   void *lib;
   qfd_screen_create_context_fn create_context;
   qfd_screen_destroy_context_fn destroy_context;
   qfd_screen_create_window_fn create_window;
   qfd_screen_destroy_window_fn destroy_window;
   qfd_screen_set_window_property_iv_fn set_window_iv;
   qfd_screen_get_window_property_iv_fn get_window_iv;
   qfd_screen_get_window_property_pv_fn get_window_pv;
   qfd_screen_create_window_buffers_fn create_window_buffers;
   qfd_screen_destroy_window_buffers_fn destroy_window_buffers;
   qfd_screen_get_buffer_property_iv_fn get_buffer_iv;
   qfd_screen_get_buffer_property_pv_fn get_buffer_pv;
   qfd_screen_get_buffer_property_llv_fn get_buffer_llv;
} qfd_screen_api_t;

static int load_symbol(void *lib, const char *name, void *out, size_t out_size)
{
   void *sym;
   const char *err;

   if (out_size != sizeof(sym))
      return -1;
   dlerror();
   sym = dlsym(lib, name);
   err = dlerror();
   if (err != NULL || sym == NULL)
      return -1;
   memcpy(out, &sym, sizeof(sym));
   return 0;
}

#define LOAD_REQ(api, field, sym)                                             \
   do                                                                         \
   {                                                                          \
      if (load_symbol((api)->lib, (sym), &(api)->field,                       \
                      sizeof((api)->field)) != 0)                             \
      {                                                                       \
         fprintf(stderr, "qfd_screen_import: missing %s\n", (sym));           \
         return -1;                                                           \
      }                                                                       \
   } while (0)

static int load_screen_api(qfd_screen_api_t *api)
{
   static const char *const paths[] = {
      "/proc/boot/libscreen.so.1",
      "libscreen.so.1",
      NULL
   };
   size_t i;

   memset(api, 0, sizeof(*api));
   for (i = 0; paths[i] != NULL && api->lib == NULL; ++i)
      api->lib = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
   if (api->lib == NULL)
   {
      fprintf(stderr, "qfd_screen_import: dlopen(libscreen.so.1): %s\n",
              dlerror());
      return -1;
   }

   LOAD_REQ(api, create_context, "screen_create_context");
   LOAD_REQ(api, destroy_context, "screen_destroy_context");
   LOAD_REQ(api, create_window, "screen_create_window");
   LOAD_REQ(api, destroy_window, "screen_destroy_window");
   LOAD_REQ(api, set_window_iv, "screen_set_window_property_iv");
   LOAD_REQ(api, get_window_iv, "screen_get_window_property_iv");
   LOAD_REQ(api, get_window_pv, "screen_get_window_property_pv");
   LOAD_REQ(api, create_window_buffers, "screen_create_window_buffers");
   LOAD_REQ(api, destroy_window_buffers, "screen_destroy_window_buffers");
   LOAD_REQ(api, get_buffer_iv, "screen_get_buffer_property_iv");
   LOAD_REQ(api, get_buffer_pv, "screen_get_buffer_property_pv");
   (void)load_symbol(api->lib, "screen_get_buffer_property_llv",
                     &api->get_buffer_llv, sizeof(api->get_buffer_llv));
   return 0;
}

#undef LOAD_REQ

static int parse_u32(const char *text, uint32_t min_val, uint32_t max_val,
                     uint32_t *out)
{
   char *end = NULL;
   unsigned long val;

   errno = 0;
   val = strtoul(text, &end, 0);
   if (errno != 0 || end == text || *end != '\0' || val < min_val ||
       val > max_val)
      return -1;
   *out = (uint32_t)val;
   return 0;
}

static void usage(const char *argv0)
{
   fprintf(stderr,
           "usage: %s [--width W] [--height H] [--buffers N] "
           "[--smmu-flags FLAGS] [--lib PATH] [--memwrite]\n",
           argv0);
}

static int run_memwrite_check(qfd_device_t *device, qfd_bo_t *screen_bo,
                              void *vaddr, uint32_t import_size)
{
   static const uint32_t guard = 0xfeedfaceu;
   static const uint32_t expected = 0x1234abcdu;
   qfd_pipe_t *pipe = NULL;
   qfd_bo_t *ib_bo = NULL;
   qfd_ib_t ib;
   volatile uint32_t *target = (volatile uint32_t *)vaddr;
   uint32_t *commands;
   uint32_t timestamp = 0;
   uint32_t readback0;
   uint32_t readback1;
   int status;
   int failed = 0;

   if (import_size < 8u)
   {
      fprintf(stderr, "qfd_screen_import: buffer too small for memwrite\n");
      return 1;
   }

   status = qfd_bo_new(device, 4096u, QFD_MEMFLAGS_FREEDRENO_DEFAULT, &ib_bo);
   printf("qfd_screen_memwrite_ib_alloc_status=%d\n", status);
   if (status != 0)
      return 1;

   commands = (uint32_t *)qfd_bo_map(ib_bo);
   if (commands == NULL)
   {
      puts("qfd_screen_memwrite_ib_map_status=-1");
      (void)qfd_bo_del(ib_bo);
      return 1;
   }

   target[0] = guard;
   target[1] = guard;
   status = qfd_bo_cache(screen_bo, 0, 8u, QFD_CACHE_CLEAN);
   printf("qfd_screen_memwrite_target_clean_status=%d\n", status);

   commands[0] = QFD_TYPE3_HEADER(QFD_A3XX_CP_MEM_WRITE, 2u);
   commands[1] = qfd_bo_gpuaddr(screen_bo);
   commands[2] = expected;

   status = qfd_bo_cache(ib_bo, 0, 12u, QFD_CACHE_CLEAN);
   printf("qfd_screen_memwrite_ib_clean_status=%d\n", status);
   if (status != 0)
   {
      failed = 1;
      goto out;
   }

   status = qfd_pipe_new(device, QFD_CONTEXT_TYPE_3D,
                         QFD_CONTEXT_FLAGS_FREEDRENO_DEFAULT, &pipe);
   printf("qfd_screen_memwrite_context_status=%d handle=%u\n", status,
          qfd_pipe_handle(pipe));
   if (status != 0)
   {
      failed = 1;
      goto out;
   }

   ib.bo = ib_bo;
   ib.offset_bytes = 0;
   ib.size_dwords = 3u;
   status = qfd_pipe_submit(pipe, &ib, 1u, 0, NULL, &timestamp);
   printf("qfd_screen_memwrite_submit_status=%d timestamp=%u\n", status,
          timestamp);
   if (status != 0)
   {
      failed = 1;
      goto out;
   }

   status = qfd_pipe_wait_timestamp(pipe, timestamp, 5000u);
   printf("qfd_screen_memwrite_wait_status=%d\n", status);
   failed |= status != 0;

   status = qfd_bo_cache(screen_bo, 0, 8u, QFD_CACHE_INVALIDATE);
   printf("qfd_screen_memwrite_target_invalidate_status=%d\n", status);

   readback0 = target[0];
   readback1 = target[1];
   printf("qfd_screen_memwrite_readback=0x%08x,0x%08x\n", readback0,
          readback1);
   failed |= (readback0 != expected) || (readback1 != guard);

out:
   if (pipe != NULL)
      failed |= qfd_pipe_del(pipe) != 0;
   if (ib_bo != NULL)
      failed |= qfd_bo_del(ib_bo) != 0;
   return failed;
}

int main(int argc, char **argv)
{
   uint32_t width = 480u;
   uint32_t height = 272u;
   uint32_t buffer_count = 2u;
   uint32_t smmu_flags = QFD_SMMU_FLAGS_EGLSUB_SCREEN;
   const char *library_path = NULL;
   int do_memwrite = 0;
   qfd_screen_api_t screen;
   qfd_screen_context_t ctx = NULL;
   qfd_screen_window_t win = NULL;
   qfd_screen_buffer_t *buffers = NULL;
   int actual_buffers = 0;
   int buf_wh[2] = {0, 0};
   int stride = 0;
   void *vaddr = NULL;
   long long paddr64 = 0;
   uint32_t aligned_h;
   uint64_t size64;
   uint32_t import_size;
   qfd_device_t *device = NULL;
   qfd_bo_t *screen_bo = NULL;
   int buffers_created = 0;
   int status;
   int failed = 0;
   int i;

   for (i = 1; i < argc; ++i)
   {
      if (strcmp(argv[i], "--width") == 0 && i + 1 < argc)
      {
         if (parse_u32(argv[++i], 16u, 4096u, &width) != 0)
            goto bad_arg;
      }
      else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc)
      {
         if (parse_u32(argv[++i], 16u, 4096u, &height) != 0)
            goto bad_arg;
      }
      else if (strcmp(argv[i], "--buffers") == 0 && i + 1 < argc)
      {
         if (parse_u32(argv[++i], 1u, 4u, &buffer_count) != 0)
            goto bad_arg;
      }
      else if (strcmp(argv[i], "--smmu-flags") == 0 && i + 1 < argc)
      {
         if (parse_u32(argv[++i], 0u, UINT32_MAX, &smmu_flags) != 0)
            goto bad_arg;
      }
      else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc)
      {
         library_path = argv[++i];
      }
      else if (strcmp(argv[i], "--memwrite") == 0)
      {
         do_memwrite = 1;
      }
      else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
      {
         usage(argv[0]);
         return 0;
      }
      else
      {
bad_arg:
         usage(argv[0]);
         return 2;
      }
   }

   printf("qfd_screen_import_probe_mode=%s\n",
          do_memwrite ? "smmu_import_memwrite" : "smmu_import_only");

   if (load_screen_api(&screen) != 0)
      return 1;

   if (screen.create_context(&ctx, 0) != 0 || ctx == NULL)
   {
      fprintf(stderr, "qfd_screen_import: screen_create_context failed "
              "errno=%d\n", errno);
      failed = 1;
      goto cleanup_screen;
   }
   if (screen.create_window(&win, ctx) != 0 || win == NULL)
   {
      fprintf(stderr, "qfd_screen_import: screen_create_window failed "
              "errno=%d\n", errno);
      failed = 1;
      goto cleanup_screen;
   }

   {
      const int fmt = QFD_SCREEN_FORMAT_RGBA8888;
      const int usage_flags = QFD_SCREEN_USAGE_READ | QFD_SCREEN_USAGE_WRITE |
                              QFD_SCREEN_USAGE_OPENGL_ES2;
      const int wh[2] = {(int)width, (int)height};

      if (screen.set_window_iv(win, QFD_SCREEN_PROPERTY_FORMAT, &fmt) != 0)
         fprintf(stderr, "qfd_screen_import: set FORMAT failed errno=%d\n",
                 errno);
      if (screen.set_window_iv(win, QFD_SCREEN_PROPERTY_USAGE,
                               &usage_flags) != 0)
         fprintf(stderr, "qfd_screen_import: set USAGE failed errno=%d\n",
                 errno);
      if (screen.set_window_iv(win, QFD_SCREEN_PROPERTY_SIZE, wh) != 0)
         fprintf(stderr, "qfd_screen_import: set SIZE failed errno=%d\n",
                 errno);
      if (screen.set_window_iv(win, QFD_SCREEN_PROPERTY_BUFFER_SIZE, wh) != 0)
         fprintf(stderr, "qfd_screen_import: set BUFFER_SIZE failed "
                 "errno=%d\n", errno);
   }

   if (screen.create_window_buffers(win, (int)buffer_count) != 0)
   {
      fprintf(stderr, "qfd_screen_import: screen_create_window_buffers(%u) "
              "failed errno=%d\n", buffer_count, errno);
      failed = 1;
      goto cleanup_screen;
   }
   buffers_created = 1;

   if (screen.get_window_iv(win, QFD_SCREEN_PROPERTY_RENDER_BUFFER_COUNT,
                            &actual_buffers) != 0 ||
       actual_buffers <= 0)
   {
      fprintf(stderr, "qfd_screen_import: RENDER_BUFFER_COUNT failed "
              "count=%d errno=%d\n", actual_buffers, errno);
      failed = 1;
      goto cleanup_screen;
   }

   buffers = (qfd_screen_buffer_t *)calloc((size_t)actual_buffers,
                                           sizeof(*buffers));
   if (buffers == NULL)
   {
      failed = 1;
      goto cleanup_screen;
   }
   if (screen.get_window_pv(win, QFD_SCREEN_PROPERTY_RENDER_BUFFERS,
                            (void **)buffers) != 0 ||
       buffers[0] == NULL)
   {
      fprintf(stderr, "qfd_screen_import: RENDER_BUFFERS failed errno=%d\n",
              errno);
      failed = 1;
      goto cleanup_screen;
   }

   if (screen.get_buffer_pv(buffers[0], QFD_SCREEN_PROPERTY_POINTER,
                            &vaddr) != 0 ||
       vaddr == NULL)
   {
      fprintf(stderr, "qfd_screen_import: POINTER query failed vaddr=%p "
              "errno=%d\n", vaddr, errno);
      failed = 1;
      goto cleanup_screen;
   }
   if (screen.get_buffer_iv(buffers[0], QFD_SCREEN_PROPERTY_STRIDE,
                            &stride) != 0 ||
       stride <= 0)
   {
      fprintf(stderr, "qfd_screen_import: STRIDE query failed stride=%d "
              "errno=%d\n", stride, errno);
      failed = 1;
      goto cleanup_screen;
   }
   if (screen.get_buffer_iv(buffers[0], QFD_SCREEN_PROPERTY_BUFFER_SIZE,
                            buf_wh) != 0 ||
       buf_wh[0] <= 0 || buf_wh[1] <= 0)
   {
      fprintf(stderr, "qfd_screen_import: BUFFER_SIZE query failed %dx%d "
              "errno=%d\n", buf_wh[0], buf_wh[1], errno);
      failed = 1;
      goto cleanup_screen;
   }

   if (screen.get_buffer_llv != NULL)
   {
      if (screen.get_buffer_llv(buffers[0],
                                QFD_SCREEN_PROPERTY_PHYSICAL_ADDRESS,
                                &paddr64) != 0)
      {
         fprintf(stderr, "qfd_screen_import: PHYSICAL_ADDRESS(llv) failed "
                 "errno=%d\n", errno);
         failed = 1;
         goto cleanup_screen;
      }
   }
   else
   {
      int paddr32 = 0;
      if (screen.get_buffer_iv(buffers[0],
                               QFD_SCREEN_PROPERTY_PHYSICAL_ADDRESS,
                               &paddr32) != 0)
      {
         fprintf(stderr, "qfd_screen_import: PHYSICAL_ADDRESS(iv) failed "
                 "errno=%d\n", errno);
         failed = 1;
         goto cleanup_screen;
      }
      paddr64 = (long long)(uint32_t)paddr32;
   }

   aligned_h = ((uint32_t)buf_wh[1] + 31u) & ~31u;
   size64 = (uint64_t)(uint32_t)stride * (uint64_t)aligned_h;
   if (size64 == 0 || size64 > UINT32_MAX)
   {
      fprintf(stderr, "qfd_screen_import: invalid computed size %" PRIu64 "\n",
              size64);
      failed = 1;
      goto cleanup_screen;
   }
   import_size = (uint32_t)size64;

   status = qfd_device_open(library_path, 0, 0, &device);
   printf("qfd_screen_device_open_status=%d\n", status);
   if (status != 0)
   {
      failed = 1;
      goto cleanup_screen;
   }

   status = qfd_bo_import_external(device, vaddr, (uint32_t)paddr64,
                                   import_size, smmu_flags, &screen_bo);
   printf("qfd_screen_smmu_map_status=%d\n", status);
   if (status != 0)
   {
      failed = 1;
      goto cleanup_gsl;
   }

   printf("vaddr=%p paddr=0x%016llx paddr_lo=0x%08x gpuaddr=0x%08x "
          "stride=%d width=%d height=%d aligned_h=%u size=%u flags=0x%08x\n",
          vaddr, (unsigned long long)paddr64, (uint32_t)paddr64,
          qfd_bo_gpuaddr(screen_bo), stride, buf_wh[0], buf_wh[1], aligned_h,
          qfd_bo_size(screen_bo), smmu_flags);

   if (do_memwrite)
      failed |= run_memwrite_check(device, screen_bo, vaddr, import_size);

cleanup_gsl:
   if (screen_bo != NULL)
   {
      status = qfd_bo_del(screen_bo);
      screen_bo = NULL;
      printf("qfd_screen_smmu_unmap_status=%d\n", status);
      failed |= status != 0;
   }
   if (device != NULL)
   {
      status = qfd_device_close(device);
      device = NULL;
      printf("qfd_screen_device_close_status=%d\n", status);
      failed |= status != 0;
   }

cleanup_screen:
   free(buffers);
   if (buffers_created && win != NULL)
      (void)screen.destroy_window_buffers(win);
   if (win != NULL)
      (void)screen.destroy_window(win);
   if (ctx != NULL)
      (void)screen.destroy_context(ctx);
   if (screen.lib != NULL)
      dlclose(screen.lib);

   printf("qfd_screen_import_probe: %s\n", failed ? "FAIL" : "PASS");
   return failed ? 1 : 0;
}
