/*
 * Standalone QEMU QNX 6.5 unit test for fd3_tile_4x4_upload / fd3_tile_4x4_download.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mesa-overlay/gallium/a3xx/fd3_tile_neon.h"

static inline size_t
ref_off(uint32_t x, uint32_t y, uint32_t padded_w, uint32_t cpp)
{
   return ((((size_t)(y >> 2) * (padded_w >> 2) + (x >> 2)) * 16u +
            (size_t)(y & 3u) * 4u + (x & 3u)) *
           cpp);
}

static inline uint32_t
pix_val(uint32_t x, uint32_t y, uint32_t seed)
{
   uint32_t h = x * 0x9e3779b1u ^ y * 0x85ebca6bu ^ seed * 0xc2b2ae35u;
   h ^= h >> 16;
   h *= 0x7feb352du;
   h ^= h >> 15;
   return h;
}

static int g_cases = 0;

static void
run_rect_case(uint32_t tex_w, uint32_t tex_h, uint32_t cpp,
              uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh,
              uint32_t lin_stride_pad, uint32_t ptr_misalign,
              uint8_t *tiled_buf, uint8_t *tiled_ref,
              uint8_t *lin_src_raw, uint8_t *lin_dst_raw)
{
   const uint32_t padded_w = (tex_w + 31u) & ~31u;
   const uint32_t padded_h = (tex_h + 3u) & ~3u;
   const uint32_t pitch_bytes = padded_w * cpp;
   const size_t tiled_sz = (size_t)pitch_bytes * padded_h;
   const uint32_t lin_stride = rw * cpp + lin_stride_pad;

   uint8_t *lin_src = lin_src_raw + ptr_misalign;
   uint8_t *lin_dst = lin_dst_raw + ptr_misalign;

   memset(tiled_buf, 0xA5, tiled_sz);
   memset(tiled_ref, 0xA5, tiled_sz);
   memset(lin_dst_raw, 0x5A, (size_t)lin_stride * rh + 16u);

   const uint32_t seed = (uint32_t)(g_cases + 1);
   for (uint32_t ly = 0; ly < rh; ly++) {
      uint8_t *row = lin_src + (size_t)ly * lin_stride;
      for (uint32_t lx = 0; lx < rw; lx++) {
         uint32_t v = pix_val(rx + lx, ry + ly, seed);
         if (cpp == 4u) {
            memcpy(row + lx * 4u, &v, 4u);
         } else if (cpp == 2u) {
            uint16_t v16 = (uint16_t)(v & 0xffffu);
            memcpy(row + lx * 2u, &v16, 2u);
         } else {
            row[lx] = (uint8_t)(v & 0xffu);
         }
         size_t off = ref_off(rx + lx, ry + ly, padded_w, cpp);
         memcpy(tiled_ref + off, row + lx * cpp, cpp);
      }
   }

   fd3_tile_4x4_upload(tiled_buf, pitch_bytes, lin_src, lin_stride,
                       rx, ry, rw, rh, cpp);

   if (memcmp(tiled_buf, tiled_ref, tiled_sz) != 0) {
      for (size_t i = 0; i < tiled_sz; i++) {
         if (tiled_buf[i] != tiled_ref[i]) {
            fprintf(stderr,
                    "FAIL upload tex=%ux%u cpp=%u rect=(%u,%u,%u,%u) "
                    "stride_pad=%u misalign=%u byte=%zu got=0x%02x exp=0x%02x\n",
                    tex_w, tex_h, cpp, rx, ry, rw, rh, lin_stride_pad,
                    ptr_misalign, i, tiled_buf[i], tiled_ref[i]);
            exit(1);
         }
      }
   }

   fd3_tile_4x4_download(lin_dst, lin_stride, tiled_buf, pitch_bytes,
                         rx, ry, rw, rh, cpp);

   for (uint32_t ly = 0; ly < rh; ly++) {
      const uint8_t *exp_row = lin_src + (size_t)ly * lin_stride;
      const uint8_t *got_row = lin_dst + (size_t)ly * lin_stride;
      if (memcmp(got_row, exp_row, (size_t)rw * cpp) != 0) {
         fprintf(stderr,
                 "FAIL download tex=%ux%u cpp=%u rect=(%u,%u,%u,%u) "
                 "stride_pad=%u misalign=%u row=%u\n",
                 tex_w, tex_h, cpp, rx, ry, rw, rh, lin_stride_pad,
                 ptr_misalign, ly);
         exit(1);
      }
   }

   g_cases++;
}

int
main(void)
{
   static const uint32_t cpps[] = {1u, 2u, 4u};
   static const uint32_t widths[] = {8u, 32u, 33u, 480u, 512u, 1024u};
   static const uint32_t heights[] = {8u, 9u, 272u, 480u, 512u};

   const size_t max_tiled = 1024u * 512u * 4u;
   const size_t max_lin = (1024u * 4u + 64u) * 512u + 64u;
   uint8_t *tiled_buf = malloc(max_tiled);
   uint8_t *tiled_ref = malloc(max_tiled);
   uint8_t *lin_src_raw = malloc(max_lin);
   uint8_t *lin_dst_raw = malloc(max_lin);

   if (!tiled_buf || !tiled_ref || !lin_src_raw || !lin_dst_raw) {
      fprintf(stderr, "oom\n");
      return 1;
   }

   /* 1. Full matrix across cpp={1,2,4}, widths, heights */
   for (size_t ci = 0; ci < sizeof(cpps) / sizeof(cpps[0]); ci++) {
      uint32_t cpp = cpps[ci];
      for (size_t wi = 0; wi < sizeof(widths) / sizeof(widths[0]); wi++) {
         uint32_t tw = widths[wi];
         for (size_t hi = 0; hi < sizeof(heights) / sizeof(heights[0]); hi++) {
            uint32_t th = heights[hi];
            run_rect_case(tw, th, cpp, 0u, 0u, tw, th, 0u, 0u,
                          tiled_buf, tiled_ref, lin_src_raw, lin_dst_raw);
            run_rect_case(tw, th, cpp, 0u, 0u, tw, th, 7u, 1u,
                          tiled_buf, tiled_ref, lin_src_raw, lin_dst_raw);

            /* Sub-rects exercising edges & NEON (>=16 tiles) + scalar (<16) */
            for (uint32_t off = 0; off < 4u; off++) {
               uint32_t rx = off;
               uint32_t ry = (off * 3u) & 7u;
               if (rx < tw && ry < th) {
                  uint32_t rw = tw - rx;
                  uint32_t rh = th - ry;
                  if (rw > 70u)
                     rw = 70u;
                  if (rh > 35u)
                     rh = 35u;
                  run_rect_case(tw, th, cpp, rx, ry, rw, rh, 3u, off,
                                tiled_buf, tiled_ref, lin_src_raw, lin_dst_raw);
               }
            }
         }
      }
   }

   /* 2. Unaligned sub-rects: x=0..7, y=0..7, all w=1..70, all h=1..35 */
   for (size_t ci = 0; ci < sizeof(cpps) / sizeof(cpps[0]); ci++) {
      uint32_t cpp = cpps[ci];
      for (uint32_t rx = 0; rx < 8u; rx++) {
         for (uint32_t ry = 0; ry < 8u; ry++) {
            for (uint32_t rw = 1u; rw <= 70u; rw++) {
               uint32_t rh = 1u + ((rx * 7u + ry * 3u + rw) % 35u);
               run_rect_case(96u, 48u, cpp, rx, ry, rw, rh,
                             (rx + rw) & 3u, (ry + rw) & 3u,
                             tiled_buf, tiled_ref, lin_src_raw, lin_dst_raw);
            }
            for (uint32_t rh = 1u; rh <= 35u; rh++) {
               uint32_t rw = 1u + ((rx * 5u + ry * 11u + rh) % 70u);
               run_rect_case(96u, 48u, cpp, rx, ry, rw, rh,
                             (ry + rh) & 3u, (rx + rh) & 3u,
                             tiled_buf, tiled_ref, lin_src_raw, lin_dst_raw);
            }
         }
      }
   }

   /* 3. Cartesian tile-boundary matrix across x,y,w,h (scalar + NEON) */
   static const uint32_t b_xy[] = {0u, 1u, 3u, 5u};
   static const uint32_t b_ws[] = {1u, 2u, 3u, 4u, 5u, 7u, 8u, 16u, 17u, 32u, 64u, 70u};
   static const uint32_t b_hs[] = {1u, 2u, 3u, 4u, 5u, 8u, 16u, 17u, 32u, 35u};
   for (size_t ci = 0; ci < sizeof(cpps) / sizeof(cpps[0]); ci++) {
      uint32_t cpp = cpps[ci];
      for (size_t xi = 0; xi < sizeof(b_xy) / sizeof(b_xy[0]); xi++) {
         for (size_t yi = 0; yi < sizeof(b_xy) / sizeof(b_xy[0]); yi++) {
            for (size_t wi = 0; wi < sizeof(b_ws) / sizeof(b_ws[0]); wi++) {
               for (size_t hi = 0; hi < sizeof(b_hs) / sizeof(b_hs[0]); hi++) {
                  run_rect_case(96u, 48u, cpp, b_xy[xi], b_xy[yi],
                                b_ws[wi], b_hs[hi], (wi + hi) & 3u,
                                (xi + yi) & 3u,
                                tiled_buf, tiled_ref, lin_src_raw, lin_dst_raw);
               }
            }
         }
      }
   }

   printf("test_tile4x4: PASS (%d cases, 0 mismatches)\n", g_cases);
   free(tiled_buf);
   free(tiled_ref);
   free(lin_src_raw);
   free(lin_dst_raw);
   return 0;
}
