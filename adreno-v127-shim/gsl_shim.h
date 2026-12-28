#ifndef QNX_GSL_SHIM_H
#define QNX_GSL_SHIM_H

#include <stdint.h>

/* Android V@127.0 40-byte gsl_memdesc_t (verified via REA on libgsl.so) */
typedef struct android_gsl_memdesc {
   void    *hostptr;    /* +0x00 */
   uint32_t pad04;      /* +0x04 */
   uint64_t gpuaddr;    /* +0x08 */
   uint32_t size;       /* +0x10 */
   uint32_t pad14;      /* +0x14 */
   uint32_t flags;      /* +0x18 */
   uint32_t priv_id;    /* +0x1c */
   uint32_t mmapsize;   /* +0x20 */
   uint32_t pad24;      /* +0x24 */
} android_gsl_memdesc_t;

/* Android V@127.0 24-byte gsl_ibdesc_t (verified via REA on libgsl.so) */
typedef struct android_gsl_ibdesc {
   uint32_t gpuaddr_lo; /* +0x00 */
   uint32_t gpuaddr_hi; /* +0x04 */
   uint32_t hostptr;    /* +0x08 */
   uint32_t sizedwords; /* +0x0c */
   uint32_t ctrl;       /* +0x10 */
   uint32_t pad14;      /* +0x14 */
} android_gsl_ibdesc_t;

/* Initialize QNX libGSLUser.so dynamic bindings and panelSettings_t defaults.
 * Returns 0 on success, -1 if libGSLUser.so could not be loaded. */
int gsl_shim_init(void);

/* Resolve Android libgsl.so / os_* / panelSettings symbols. */
void *gsl_shim_resolve(const char *name);

/* Optional hook for os_lib_map / os_lib_getaddr interception (used for
 * egl/eglsubAndroid.so and egl/libGLESv2_adreno.so). */
typedef void *(*gsl_lib_map_hook_fn)(const char *name);
typedef void *(*gsl_lib_getaddr_hook_fn)(void *handle, const char *sym);
typedef int   (*gsl_lib_unmap_hook_fn)(void *handle);

void gsl_shim_set_lib_hooks(gsl_lib_map_hook_fn map_fn,
                            gsl_lib_getaddr_hook_fn getaddr_fn,
                            gsl_lib_unmap_hook_fn unmap_fn);

/* QNX libGSLUser.so SMMU map/unmap & DCVS swap hint for QNX Screen buffers. */
int gsl_shim_smmu_map(void *vaddr, uint32_t size, uint32_t *gpuaddr_out, uint32_t flags);
int gsl_shim_smmu_unmap(uint32_t gpuaddr, uint32_t size, uint32_t flags);
int gsl_shim_send_swap_buffer_msg(int swap_interval);

#endif /* QNX_GSL_SHIM_H */
