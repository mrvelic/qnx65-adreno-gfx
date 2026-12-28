/*
 * Copyright © 2026 Audi MHI2Q RetroArch Project
 * SPDX-License-Identifier: MIT
 *
 * Adreno 320 (a3xx) TILE_4X4 CPU swizzler / unswizzler with ARMv7 NEON
 * fast paths and pure-integer scalar fallback.
 *
 * Hardware layout (disassembly-verified on Adreno 320, cpp in {1, 2, 4}):
 *   padded_w = pitch_bytes / cpp  (multiple of 32 pixels)
 *   off(x, y) = (((y >> 2) * (padded_w >> 2) + (x >> 2)) * 16 +
 *                (y & 3) * 4 + (x & 3)) * cpp
 * Each 4-row microtile band spans 4 * pitch_bytes bytes; each 4x4 microtile
 * is 16 * cpp contiguous row-major bytes.
 */

#include "fd3_tile_neon.h"

#include <stddef.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define QFD_NOINLINE __attribute__((noinline))
#define QFD_LIKELY(x) __builtin_expect(!!(x), 1)
#else
#define QFD_NOINLINE
#define QFD_LIKELY(x) (x)
#endif

/*
 * Enable NEON intrinsics only inside outlined NOINLINE helpers so the scalar
 * entrypoints and small (< 16 tiles) paths never execute VFP/NEON instructions
 * and never trigger QNX 6.5 lazy-VFP #UND traps.
 */
#if (defined(__arm__) && !defined(__aarch64__)) || defined(__ARM_NEON)
#define QFD_USE_ARMV7_NEON 1
#endif

static inline uint32_t
min_u32(uint32_t a, uint32_t b)
{
   return a < b ? a : b;
}

static void
tile_4x4_row_upload(uint8_t *tiled_base, uint32_t band_bytes,
                    const uint8_t *src, uint32_t x, uint32_t w, uint32_t ty,
                    uint32_t cpp)
{
   const uint32_t tile_stride = 16u * cpp;
   uint8_t *band = tiled_base + (size_t)(ty >> 2) * band_bytes +
                   (size_t)(ty & 3u) * 4u * cpp;
   uint32_t tx = x;
   uint32_t rem = w;

   while (rem > 0u) {
      uint32_t lx = tx & 3u;
      uint32_t take = min_u32(rem, 4u - lx);
      uint8_t *dst = band + (size_t)(tx >> 2) * tile_stride + (size_t)lx * cpp;

      if (cpp == 4u) {
         for (uint32_t i = 0; i < take; i++) {
            uint32_t v;
            memcpy(&v, src + i * 4u, 4u);
            memcpy(dst + i * 4u, &v, 4u);
         }
      } else if (cpp == 2u) {
         for (uint32_t i = 0; i < take; i++) {
            uint16_t v;
            memcpy(&v, src + i * 2u, 2u);
            memcpy(dst + i * 2u, &v, 2u);
         }
      } else {
         for (uint32_t i = 0; i < take; i++)
            dst[i] = src[i];
      }

      src += (size_t)take * cpp;
      tx += take;
      rem -= take;
   }
}

static void
tile_4x4_row_download(uint8_t *dst, const uint8_t *tiled_base,
                      uint32_t band_bytes, uint32_t x, uint32_t w, uint32_t ty,
                      uint32_t cpp)
{
   const uint32_t tile_stride = 16u * cpp;
   const uint8_t *band = tiled_base + (size_t)(ty >> 2) * band_bytes +
                         (size_t)(ty & 3u) * 4u * cpp;
   uint32_t tx = x;
   uint32_t rem = w;

   while (rem > 0u) {
      uint32_t lx = tx & 3u;
      uint32_t take = min_u32(rem, 4u - lx);
      const uint8_t *src =
         band + (size_t)(tx >> 2) * tile_stride + (size_t)lx * cpp;

      if (cpp == 4u) {
         for (uint32_t i = 0; i < take; i++) {
            uint32_t v;
            memcpy(&v, src + i * 4u, 4u);
            memcpy(dst + i * 4u, &v, 4u);
         }
      } else if (cpp == 2u) {
         for (uint32_t i = 0; i < take; i++) {
            uint16_t v;
            memcpy(&v, src + i * 2u, 2u);
            memcpy(dst + i * 2u, &v, 2u);
         }
      } else {
         for (uint32_t i = 0; i < take; i++)
            dst[i] = src[i];
      }

      dst += (size_t)take * cpp;
      tx += take;
      rem -= take;
   }
}

static void
tile_4x4_upload_1bpp_scalar(uint8_t *dst_band, uint32_t band_bytes,
                            const uint8_t *src_row, uint32_t src_stride,
                            uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      const uint8_t *s0 = src_row;
      const uint8_t *s1 = s0 + src_stride;
      const uint8_t *s2 = s1 + src_stride;
      const uint8_t *s3 = s2 + src_stride;
      uint8_t *d = dst_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         uint32_t w0, w1, w2, w3;
         memcpy(&w0, s0, 4u);
         memcpy(&w1, s1, 4u);
         memcpy(&w2, s2, 4u);
         memcpy(&w3, s3, 4u);
         memcpy(d + 0u, &w0, 4u);
         memcpy(d + 4u, &w1, 4u);
         memcpy(d + 8u, &w2, 4u);
         memcpy(d + 12u, &w3, 4u);
         s0 += 4u;
         s1 += 4u;
         s2 += 4u;
         s3 += 4u;
         d += 16u;
      }

      dst_band += band_bytes;
      src_row += (size_t)src_stride * 4u;
   }
}

static void
tile_4x4_download_1bpp_scalar(uint8_t *dst_row, uint32_t dst_stride,
                              const uint8_t *src_band, uint32_t band_bytes,
                              uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      uint8_t *d0 = dst_row;
      uint8_t *d1 = d0 + dst_stride;
      uint8_t *d2 = d1 + dst_stride;
      uint8_t *d3 = d2 + dst_stride;
      const uint8_t *s = src_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         uint32_t w0, w1, w2, w3;
         memcpy(&w0, s + 0u, 4u);
         memcpy(&w1, s + 4u, 4u);
         memcpy(&w2, s + 8u, 4u);
         memcpy(&w3, s + 12u, 4u);
         memcpy(d0, &w0, 4u);
         memcpy(d1, &w1, 4u);
         memcpy(d2, &w2, 4u);
         memcpy(d3, &w3, 4u);
         d0 += 4u;
         d1 += 4u;
         d2 += 4u;
         d3 += 4u;
         s += 16u;
      }

      src_band += band_bytes;
      dst_row += (size_t)dst_stride * 4u;
   }
}

static void
tile_4x4_upload_2bpp_scalar(uint8_t *dst_band, uint32_t band_bytes,
                            const uint8_t *src_row, uint32_t src_stride,
                            uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      const uint8_t *s0 = src_row;
      const uint8_t *s1 = s0 + src_stride;
      const uint8_t *s2 = s1 + src_stride;
      const uint8_t *s3 = s2 + src_stride;
      uint8_t *d = dst_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         uint32_t a0, a1, b0, b1, c0, c1, e0, e1;
         memcpy(&a0, s0 + 0u, 4u);
         memcpy(&a1, s0 + 4u, 4u);
         memcpy(&b0, s1 + 0u, 4u);
         memcpy(&b1, s1 + 4u, 4u);
         memcpy(&c0, s2 + 0u, 4u);
         memcpy(&c1, s2 + 4u, 4u);
         memcpy(&e0, s3 + 0u, 4u);
         memcpy(&e1, s3 + 4u, 4u);
         memcpy(d + 0u, &a0, 4u);
         memcpy(d + 4u, &a1, 4u);
         memcpy(d + 8u, &b0, 4u);
         memcpy(d + 12u, &b1, 4u);
         memcpy(d + 16u, &c0, 4u);
         memcpy(d + 20u, &c1, 4u);
         memcpy(d + 24u, &e0, 4u);
         memcpy(d + 28u, &e1, 4u);
         s0 += 8u;
         s1 += 8u;
         s2 += 8u;
         s3 += 8u;
         d += 32u;
      }

      dst_band += band_bytes;
      src_row += (size_t)src_stride * 4u;
   }
}

static void
tile_4x4_download_2bpp_scalar(uint8_t *dst_row, uint32_t dst_stride,
                              const uint8_t *src_band, uint32_t band_bytes,
                              uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      uint8_t *d0 = dst_row;
      uint8_t *d1 = d0 + dst_stride;
      uint8_t *d2 = d1 + dst_stride;
      uint8_t *d3 = d2 + dst_stride;
      const uint8_t *s = src_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         uint32_t a0, a1, b0, b1, c0, c1, e0, e1;
         memcpy(&a0, s + 0u, 4u);
         memcpy(&a1, s + 4u, 4u);
         memcpy(&b0, s + 8u, 4u);
         memcpy(&b1, s + 12u, 4u);
         memcpy(&c0, s + 16u, 4u);
         memcpy(&c1, s + 20u, 4u);
         memcpy(&e0, s + 24u, 4u);
         memcpy(&e1, s + 28u, 4u);
         memcpy(d0 + 0u, &a0, 4u);
         memcpy(d0 + 4u, &a1, 4u);
         memcpy(d1 + 0u, &b0, 4u);
         memcpy(d1 + 4u, &b1, 4u);
         memcpy(d2 + 0u, &c0, 4u);
         memcpy(d2 + 4u, &c1, 4u);
         memcpy(d3 + 0u, &e0, 4u);
         memcpy(d3 + 4u, &e1, 4u);
         d0 += 8u;
         d1 += 8u;
         d2 += 8u;
         d3 += 8u;
         s += 32u;
      }

      src_band += band_bytes;
      dst_row += (size_t)dst_stride * 4u;
   }
}

static void
tile_4x4_upload_4bpp_scalar(uint8_t *dst_band, uint32_t band_bytes,
                            const uint8_t *src_row, uint32_t src_stride,
                            uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      const uint8_t *s0 = src_row;
      const uint8_t *s1 = s0 + src_stride;
      const uint8_t *s2 = s1 + src_stride;
      const uint8_t *s3 = s2 + src_stride;
      uint8_t *d = dst_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s0 + k * 4u, 4u);
            memcpy(d + k * 4u, &v, 4u);
         }
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s1 + k * 4u, 4u);
            memcpy(d + 16u + k * 4u, &v, 4u);
         }
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s2 + k * 4u, 4u);
            memcpy(d + 32u + k * 4u, &v, 4u);
         }
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s3 + k * 4u, 4u);
            memcpy(d + 48u + k * 4u, &v, 4u);
         }
         s0 += 16u;
         s1 += 16u;
         s2 += 16u;
         s3 += 16u;
         d += 64u;
      }

      dst_band += band_bytes;
      src_row += (size_t)src_stride * 4u;
   }
}

static void
tile_4x4_download_4bpp_scalar(uint8_t *dst_row, uint32_t dst_stride,
                              const uint8_t *src_band, uint32_t band_bytes,
                              uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      uint8_t *d0 = dst_row;
      uint8_t *d1 = d0 + dst_stride;
      uint8_t *d2 = d1 + dst_stride;
      uint8_t *d3 = d2 + dst_stride;
      const uint8_t *s = src_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s + k * 4u, 4u);
            memcpy(d0 + k * 4u, &v, 4u);
         }
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s + 16u + k * 4u, 4u);
            memcpy(d1 + k * 4u, &v, 4u);
         }
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s + 32u + k * 4u, 4u);
            memcpy(d2 + k * 4u, &v, 4u);
         }
         for (uint32_t k = 0; k < 4u; k++) {
            uint32_t v;
            memcpy(&v, s + 48u + k * 4u, 4u);
            memcpy(d3 + k * 4u, &v, 4u);
         }
         d0 += 16u;
         d1 += 16u;
         d2 += 16u;
         d3 += 16u;
         s += 64u;
      }

      src_band += band_bytes;
      dst_row += (size_t)dst_stride * 4u;
   }
}

#ifdef QFD_USE_ARMV7_NEON
#pragma GCC push_options
#pragma GCC target("fpu=neon-vfpv4")
#include <arm_neon.h>

static QFD_NOINLINE void
tile_4x4_upload_4bpp_neon(uint8_t *dst_band, uint32_t band_bytes,
                          const uint8_t *src_row, uint32_t src_stride,
                          uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      const uint8_t *s0 = src_row;
      const uint8_t *s1 = s0 + src_stride;
      const uint8_t *s2 = s1 + src_stride;
      const uint8_t *s3 = s2 + src_stride;
      uint8_t *d = dst_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         if (QFD_LIKELY(t + 2u < ntiles)) {
            __builtin_prefetch(s0 + 64u, 0, 0);
            __builtin_prefetch(s1 + 64u, 0, 0);
            __builtin_prefetch(s2 + 64u, 0, 0);
            __builtin_prefetch(s3 + 64u, 0, 0);
         }
         uint8x16_t r0 = vld1q_u8(s0);
         uint8x16_t r1 = vld1q_u8(s1);
         uint8x16_t r2 = vld1q_u8(s2);
         uint8x16_t r3 = vld1q_u8(s3);
         vst1q_u8(d + 0u, r0);
         vst1q_u8(d + 16u, r1);
         vst1q_u8(d + 32u, r2);
         vst1q_u8(d + 48u, r3);
         s0 += 16u;
         s1 += 16u;
         s2 += 16u;
         s3 += 16u;
         d += 64u;
      }

      dst_band += band_bytes;
      src_row += (size_t)src_stride * 4u;
   }
}

static QFD_NOINLINE void
tile_4x4_download_4bpp_neon(uint8_t *dst_row, uint32_t dst_stride,
                            const uint8_t *src_band, uint32_t band_bytes,
                            uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      uint8_t *d0 = dst_row;
      uint8_t *d1 = d0 + dst_stride;
      uint8_t *d2 = d1 + dst_stride;
      uint8_t *d3 = d2 + dst_stride;
      const uint8_t *s = src_band;

      for (uint32_t t = 0; t < ntiles; t++) {
         uint8x16_t r0 = vld1q_u8(s + 0u);
         uint8x16_t r1 = vld1q_u8(s + 16u);
         uint8x16_t r2 = vld1q_u8(s + 32u);
         uint8x16_t r3 = vld1q_u8(s + 48u);
         vst1q_u8(d0, r0);
         vst1q_u8(d1, r1);
         vst1q_u8(d2, r2);
         vst1q_u8(d3, r3);
         d0 += 16u;
         d1 += 16u;
         d2 += 16u;
         d3 += 16u;
         s += 64u;
      }

      src_band += band_bytes;
      dst_row += (size_t)dst_stride * 4u;
   }
}

static QFD_NOINLINE void
tile_4x4_upload_2bpp_neon(uint8_t *dst_band, uint32_t band_bytes,
                          const uint8_t *src_row, uint32_t src_stride,
                          uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      const uint8_t *s0 = src_row;
      const uint8_t *s1 = s0 + src_stride;
      const uint8_t *s2 = s1 + src_stride;
      const uint8_t *s3 = s2 + src_stride;
      uint8_t *d = dst_band;
      uint32_t t = 0;

      for (; t + 2u <= ntiles; t += 2u) {
         if (QFD_LIKELY(t + 4u <= ntiles)) {
            __builtin_prefetch(s0 + 64u, 0, 0);
            __builtin_prefetch(s1 + 64u, 0, 0);
            __builtin_prefetch(s2 + 64u, 0, 0);
            __builtin_prefetch(s3 + 64u, 0, 0);
         }
         uint8x16_t r0 = vld1q_u8(s0);
         uint8x16_t r1 = vld1q_u8(s1);
         uint8x16_t r2 = vld1q_u8(s2);
         uint8x16_t r3 = vld1q_u8(s3);
         vst1q_u8(d + 0u, vcombine_u8(vget_low_u8(r0), vget_low_u8(r1)));
         vst1q_u8(d + 16u, vcombine_u8(vget_low_u8(r2), vget_low_u8(r3)));
         vst1q_u8(d + 32u, vcombine_u8(vget_high_u8(r0), vget_high_u8(r1)));
         vst1q_u8(d + 48u, vcombine_u8(vget_high_u8(r2), vget_high_u8(r3)));
         s0 += 16u;
         s1 += 16u;
         s2 += 16u;
         s3 += 16u;
         d += 64u;
      }

      if (t < ntiles) {
         uint8x8_t r0 = vld1_u8(s0);
         uint8x8_t r1 = vld1_u8(s1);
         uint8x8_t r2 = vld1_u8(s2);
         uint8x8_t r3 = vld1_u8(s3);
         vst1q_u8(d + 0u, vcombine_u8(r0, r1));
         vst1q_u8(d + 16u, vcombine_u8(r2, r3));
      }

      dst_band += band_bytes;
      src_row += (size_t)src_stride * 4u;
   }
}

static QFD_NOINLINE void
tile_4x4_download_2bpp_neon(uint8_t *dst_row, uint32_t dst_stride,
                            const uint8_t *src_band, uint32_t band_bytes,
                            uint32_t ntiles, uint32_t nbands)
{
   for (uint32_t b = 0; b < nbands; b++) {
      uint8_t *d0 = dst_row;
      uint8_t *d1 = d0 + dst_stride;
      uint8_t *d2 = d1 + dst_stride;
      uint8_t *d3 = d2 + dst_stride;
      const uint8_t *s = src_band;
      uint32_t t = 0;

      for (; t + 2u <= ntiles; t += 2u) {
         uint8x16_t t0 = vld1q_u8(s + 0u);
         uint8x16_t t1 = vld1q_u8(s + 16u);
         uint8x16_t t2 = vld1q_u8(s + 32u);
         uint8x16_t t3 = vld1q_u8(s + 48u);
         vst1q_u8(d0, vcombine_u8(vget_low_u8(t0), vget_low_u8(t2)));
         vst1q_u8(d1, vcombine_u8(vget_high_u8(t0), vget_high_u8(t2)));
         vst1q_u8(d2, vcombine_u8(vget_low_u8(t1), vget_low_u8(t3)));
         vst1q_u8(d3, vcombine_u8(vget_high_u8(t1), vget_high_u8(t3)));
         d0 += 16u;
         d1 += 16u;
         d2 += 16u;
         d3 += 16u;
         s += 64u;
      }

      if (t < ntiles) {
         uint8x16_t t0 = vld1q_u8(s + 0u);
         uint8x16_t t1 = vld1q_u8(s + 16u);
         vst1_u8(d0, vget_low_u8(t0));
         vst1_u8(d1, vget_high_u8(t0));
         vst1_u8(d2, vget_low_u8(t1));
         vst1_u8(d3, vget_high_u8(t1));
      }

      src_band += band_bytes;
      dst_row += (size_t)dst_stride * 4u;
   }
}

#pragma GCC pop_options
#endif /* QFD_USE_ARMV7_NEON */

void
fd3_tile_4x4_upload(void *dst_tiled, uint32_t dst_pitch_bytes,
                    const void *src_linear, uint32_t src_stride_bytes,
                    uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    uint32_t cpp)
{
   if (w == 0u || h == 0u || (cpp != 1u && cpp != 2u && cpp != 4u))
      return;

   uint8_t *tiled_base = (uint8_t *)dst_tiled;
   const uint8_t *src = (const uint8_t *)src_linear;
   const uint32_t band_bytes = 4u * dst_pitch_bytes;

   uint32_t top_h = (4u - (y & 3u)) & 3u;
   if (top_h > h)
      top_h = h;
   uint32_t aligned_y = y + top_h;
   uint32_t rem_y = h - top_h;
   uint32_t nbands = rem_y >> 2;
   uint32_t bot_h = rem_y & 3u;
   uint32_t bot_y = aligned_y + (nbands << 2);

   for (uint32_t ly = 0; ly < top_h; ly++) {
      tile_4x4_row_upload(tiled_base, band_bytes, src, x, w, y + ly, cpp);
      src += src_stride_bytes;
   }

   if (nbands > 0u) {
      uint32_t left_w = (4u - (x & 3u)) & 3u;
      if (left_w > w)
         left_w = w;
      uint32_t aligned_x = x + left_w;
      uint32_t rem_x = w - left_w;
      uint32_t ntiles = rem_x >> 2;
      uint32_t right_w = rem_x & 3u;
      uint32_t right_x = aligned_x + (ntiles << 2);

      if (left_w > 0u) {
         const uint8_t *lsrc = src;
         for (uint32_t b = 0; b < nbands; b++) {
            uint32_t ty = aligned_y + (b << 2);
            for (uint32_t r = 0; r < 4u; r++) {
               tile_4x4_row_upload(tiled_base, band_bytes, lsrc, x, left_w,
                                   ty + r, cpp);
               lsrc += src_stride_bytes;
            }
         }
      }

      if (ntiles > 0u) {
         uint8_t *dst_band = tiled_base +
                             (size_t)(aligned_y >> 2) * band_bytes +
                             (size_t)(aligned_x >> 2) * (16u * cpp);
         const uint8_t *mid_src = src + (size_t)left_w * cpp;

         if (cpp == 1u) {
            tile_4x4_upload_1bpp_scalar(dst_band, band_bytes, mid_src,
                                        src_stride_bytes, ntiles, nbands);
         } else if (cpp == 2u) {
#ifdef QFD_USE_ARMV7_NEON
            if ((uint64_t)ntiles * nbands >= 16u) {
               tile_4x4_upload_2bpp_neon(dst_band, band_bytes, mid_src,
                                         src_stride_bytes, ntiles, nbands);
            } else
#endif
            {
               tile_4x4_upload_2bpp_scalar(dst_band, band_bytes, mid_src,
                                           src_stride_bytes, ntiles, nbands);
            }
         } else {
#ifdef QFD_USE_ARMV7_NEON
            if ((uint64_t)ntiles * nbands >= 16u) {
               tile_4x4_upload_4bpp_neon(dst_band, band_bytes, mid_src,
                                         src_stride_bytes, ntiles, nbands);
            } else
#endif
            {
               tile_4x4_upload_4bpp_scalar(dst_band, band_bytes, mid_src,
                                           src_stride_bytes, ntiles, nbands);
            }
         }
      }

      if (right_w > 0u) {
         const uint8_t *rsrc = src + (size_t)(left_w + (ntiles << 2)) * cpp;
         for (uint32_t b = 0; b < nbands; b++) {
            uint32_t ty = aligned_y + (b << 2);
            for (uint32_t r = 0; r < 4u; r++) {
               tile_4x4_row_upload(tiled_base, band_bytes, rsrc, right_x,
                                   right_w, ty + r, cpp);
               rsrc += src_stride_bytes;
            }
         }
      }

      src += (size_t)src_stride_bytes * (nbands << 2);
   }

   for (uint32_t ly = 0; ly < bot_h; ly++) {
      tile_4x4_row_upload(tiled_base, band_bytes, src, x, w, bot_y + ly, cpp);
      src += src_stride_bytes;
   }
}

void
fd3_tile_4x4_download(void *dst_linear, uint32_t dst_stride_bytes,
                      const void *src_tiled, uint32_t src_pitch_bytes,
                      uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      uint32_t cpp)
{
   if (w == 0u || h == 0u || (cpp != 1u && cpp != 2u && cpp != 4u))
      return;

   uint8_t *dst = (uint8_t *)dst_linear;
   const uint8_t *tiled_base = (const uint8_t *)src_tiled;
   const uint32_t band_bytes = 4u * src_pitch_bytes;

   uint32_t top_h = (4u - (y & 3u)) & 3u;
   if (top_h > h)
      top_h = h;
   uint32_t aligned_y = y + top_h;
   uint32_t rem_y = h - top_h;
   uint32_t nbands = rem_y >> 2;
   uint32_t bot_h = rem_y & 3u;
   uint32_t bot_y = aligned_y + (nbands << 2);

   for (uint32_t ly = 0; ly < top_h; ly++) {
      tile_4x4_row_download(dst, tiled_base, band_bytes, x, w, y + ly, cpp);
      dst += dst_stride_bytes;
   }

   if (nbands > 0u) {
      uint32_t left_w = (4u - (x & 3u)) & 3u;
      if (left_w > w)
         left_w = w;
      uint32_t aligned_x = x + left_w;
      uint32_t rem_x = w - left_w;
      uint32_t ntiles = rem_x >> 2;
      uint32_t right_w = rem_x & 3u;
      uint32_t right_x = aligned_x + (ntiles << 2);

      if (left_w > 0u) {
         uint8_t *ldst = dst;
         for (uint32_t b = 0; b < nbands; b++) {
            uint32_t ty = aligned_y + (b << 2);
            for (uint32_t r = 0; r < 4u; r++) {
               tile_4x4_row_download(ldst, tiled_base, band_bytes, x, left_w,
                                     ty + r, cpp);
               ldst += dst_stride_bytes;
            }
         }
      }

      if (ntiles > 0u) {
         const uint8_t *src_band = tiled_base +
                                   (size_t)(aligned_y >> 2) * band_bytes +
                                   (size_t)(aligned_x >> 2) * (16u * cpp);
         uint8_t *mid_dst = dst + (size_t)left_w * cpp;

         if (cpp == 1u) {
            tile_4x4_download_1bpp_scalar(mid_dst, dst_stride_bytes, src_band,
                                          band_bytes, ntiles, nbands);
         } else if (cpp == 2u) {
#ifdef QFD_USE_ARMV7_NEON
            if ((uint64_t)ntiles * nbands >= 16u) {
               tile_4x4_download_2bpp_neon(mid_dst, dst_stride_bytes, src_band,
                                           band_bytes, ntiles, nbands);
            } else
#endif
            {
               tile_4x4_download_2bpp_scalar(mid_dst, dst_stride_bytes,
                                             src_band, band_bytes, ntiles,
                                             nbands);
            }
         } else {
#ifdef QFD_USE_ARMV7_NEON
            if ((uint64_t)ntiles * nbands >= 16u) {
               tile_4x4_download_4bpp_neon(mid_dst, dst_stride_bytes, src_band,
                                           band_bytes, ntiles, nbands);
            } else
#endif
            {
               tile_4x4_download_4bpp_scalar(mid_dst, dst_stride_bytes,
                                             src_band, band_bytes, ntiles,
                                             nbands);
            }
         }
      }

      if (right_w > 0u) {
         uint8_t *rdst = dst + (size_t)(left_w + (ntiles << 2)) * cpp;
         for (uint32_t b = 0; b < nbands; b++) {
            uint32_t ty = aligned_y + (b << 2);
            for (uint32_t r = 0; r < 4u; r++) {
               tile_4x4_row_download(rdst, tiled_base, band_bytes, right_x,
                                     right_w, ty + r, cpp);
               rdst += dst_stride_bytes;
            }
         }
      }

      dst += (size_t)dst_stride_bytes * (nbands << 2);
   }

   for (uint32_t ly = 0; ly < bot_h; ly++) {
      tile_4x4_row_download(dst, tiled_base, band_bytes, x, w, bot_y + ly, cpp);
      dst += dst_stride_bytes;
   }
}
