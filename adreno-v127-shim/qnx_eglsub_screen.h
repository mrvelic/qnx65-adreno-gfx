#ifndef QNX_EGLSUB_SCREEN_H
#define QNX_EGLSUB_SCREEN_H

#include <stdint.h>

/* Native QNX libscreen.so.1 implementation of Qualcomm's eglSubDriverMain
 * (replaces Android's eglsubAndroid.so for libEGL_adreno.so).
 * Provides zero-copy gsl_smmu_map'd QNX Screen buffers with B8G8R8A8 pixel
 * offsets and our proven async DEFER(4)+FLUSH(8) fence-then-post updater. */
int qnx_screen_eglSubDriverMain(uint32_t *drv);

#endif /* QNX_EGLSUB_SCREEN_H */
