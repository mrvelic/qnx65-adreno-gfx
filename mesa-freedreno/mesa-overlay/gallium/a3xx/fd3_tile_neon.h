/*
 * Copyright © 2026 Audi MHI2Q RetroArch Project
 * SPDX-License-Identifier: MIT
 */

#ifndef FD3_TILE_NEON_H_
#define FD3_TILE_NEON_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void fd3_tile_4x4_upload(void *dst_tiled, uint32_t dst_pitch_bytes,
                         const void *src_linear, uint32_t src_stride_bytes,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         uint32_t cpp);

void fd3_tile_4x4_download(void *dst_linear, uint32_t dst_stride_bytes,
                           const void *src_tiled, uint32_t src_pitch_bytes,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t cpp);

#ifdef __cplusplus
}
#endif

#endif /* FD3_TILE_NEON_H_ */
