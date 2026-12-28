/*
 * Copyright © 2013 Rob Clark <robclark@freedesktop.org>
 * SPDX-License-Identifier: MIT
 *
 * A3xx (Adreno 320) fast-clear / resolve-pass helpers.  Extracted verbatim
 * from fd3_draw.c (clear path) and fd3_gmem.c (tile emit + resolve pass) so
 * those upstream files keep only their ctx->clear / ctx->emit_tile hooks.
 *
 * Behavior is identical to the inlined originals: the fast clear is gated at
 * runtime by QFD_FAST_CLEAR and is a no-op (returns false) whenever the
 * framebuffer, formats, samples, or layers cannot be handled by the A3xx
 * RB_COPY_CONTROL FASTCLEAR path.
 */

#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_pack_color.h"
#include "util/u_string.h"

#include "freedreno_draw.h"
#include "freedreno_resource.h"
#include "freedreno_state.h"

#include "fd3_context.h"
#include "fd3_emit.h"
#include "fd3_fast_clear.h"
#include "fd3_format.h"
#include "fd3_gmem.h"
#include "fd3_program.h"
#include "fd3_zsa.h"

static bool
fd3_fast_clear_enabled(void)
{
   static int fast_clear = -1;
   if (unlikely(fast_clear < 0)) {
      const char *env = getenv("QFD_FAST_CLEAR");
      fast_clear = (!env || strcmp(env, "0") != 0) ? 1 : 0;
   }
   return fast_clear != 0;
}

static bool
can_fast_clear_color_format(enum pipe_format pfmt)
{
   if (fd3_pipe2color(pfmt) == RB_NONE)
      return false;

   if (util_format_get_blocksize(pfmt) > 4)
      return false;

   if (util_format_is_pure_integer(pfmt) ||
       util_format_is_float(pfmt) ||
       util_format_is_snorm(pfmt))
      return false;

   /* Avoid single-channel alpha/luminance clear packing ambiguity. */
   if (pfmt == PIPE_FORMAT_A8_UNORM || pfmt == PIPE_FORMAT_L8_UNORM)
      return false;

   return true;
}

static bool
can_fast_clear_zs_format(enum pipe_format pfmt)
{
   switch (pfmt) {
   case PIPE_FORMAT_Z16_UNORM:
   case PIPE_FORMAT_Z24X8_UNORM:
   case PIPE_FORMAT_Z24_UNORM_S8_UINT:
      return true;
   default:
      return false;
   }
}

bool
fd3_clear(struct fd_context *ctx, enum fd_buffer_mask buffers,
          const union pipe_color_union *color, double depth,
          unsigned stencil) assert_dt
{
   struct pipe_framebuffer_state *pfb = &ctx->batch->framebuffer;
   enum fd_buffer_mask actual_buffers = 0;

   if (!fd3_fast_clear_enabled())
      return false;

   /* Fast clear executes per tile in fd3_emit_tile(); sysmem bypasses it. */
   if (FD_DBG(SYSMEM))
      return false;

   if (!pfb->width || !pfb->height || pfb->samples > 1)
      return false;

   if ((pfb->nr_cbufs == 0) && !pfb->zsbuf.texture)
      return false;

   for (unsigned i = 0; i < pfb->nr_cbufs; i++) {
      struct pipe_surface *psurf = &pfb->cbufs[i];
      if (!psurf->texture)
         continue;
      if (psurf->first_layer < psurf->last_layer)
         return false;
      if (buffers & (PIPE_CLEAR_COLOR0 << i)) {
         if (!can_fast_clear_color_format(psurf->format))
            return false;
         actual_buffers |= PIPE_CLEAR_COLOR0 << i;
      }
   }

   if (pfb->zsbuf.texture) {
      if (pfb->zsbuf.first_layer < pfb->zsbuf.last_layer)
         return false;
      if (buffers & (FD_BUFFER_DEPTH | FD_BUFFER_STENCIL)) {
         const struct util_format_description *desc =
            util_format_description(pfb->zsbuf.format);
         if (!can_fast_clear_zs_format(pfb->zsbuf.format))
            return false;
         if ((buffers & FD_BUFFER_DEPTH) && util_format_has_depth(desc))
            actual_buffers |= FD_BUFFER_DEPTH;
         if ((buffers & FD_BUFFER_STENCIL) && util_format_has_stencil(desc))
            actual_buffers |= FD_BUFFER_STENCIL;
      }
   }

   if (!actual_buffers)
      return true;

   struct fd_batch_subpass *subpass = ctx->batch->subpass;
   if (subpass->num_draws > 0)
      subpass = fd_batch_create_subpass(ctx->batch);

   unsigned color_buffers = actual_buffers >> 2;
   u_foreach_bit (i, color_buffers)
      subpass->clear_color[i] = *color;

   if (actual_buffers & FD_BUFFER_DEPTH)
      subpass->clear_depth = depth;
   if (actual_buffers & FD_BUFFER_STENCIL)
      subpass->clear_stencil = stencil;

   subpass->fast_cleared |= actual_buffers;

   /* Hardware clear pass overwrites 3D pipeline state; ensure subsequent
    * draws in this subpass re-emit full state.
    */
   fd_context_all_dirty(ctx);
   fd3_context(ctx)->reg_cache[0].has_prim_vtx_cntl = false;
   fd3_context(ctx)->reg_cache[0].has_restart_index = false;

   return true;
}

void
emit_resolve_pass_setup(struct fd_batch *batch) assert_dt
{
   struct fd_context *ctx = batch->ctx;
   struct fd_ringbuffer *ring = batch->gmem;
   struct pipe_framebuffer_state *pfb = &batch->framebuffer;
   struct fd3_emit emit = {.debug = &ctx->debug,
                           .vtx = &ctx->solid_vbuf_state,
                           .key = {
                              .vs = ctx->solid_prog.vs,
                              .fs = ctx->solid_prog.fs,
                           }};

   uint32_t msaa_s = MAX2(1u, pfb->samples);
   float fs = (float)msaa_s;
   enum a3xx_msaa_samples samples = fd_msaa_samples(pfb->samples);

   fd3_gmem_emit_set_prog(ctx, &emit, &ctx->solid_prog);

   OUT_PKT0(ring, REG_A3XX_RB_MSAA_CONTROL, 1);
   OUT_RING(ring, COND(samples == MSAA_ONE, A3XX_RB_MSAA_CONTROL_DISABLE) |
                     A3XX_RB_MSAA_CONTROL_SAMPLES(samples) |
                     A3XX_RB_MSAA_CONTROL_SAMPLE_MASK(0xffff));

   OUT_PKT0(ring, REG_A3XX_RB_DEPTH_CONTROL, 1);
   OUT_RING(ring, A3XX_RB_DEPTH_CONTROL_ZFUNC(FUNC_NEVER));

   OUT_PKT0(ring, REG_A3XX_RB_STENCIL_CONTROL, 1);
   OUT_RING(ring, A3XX_RB_STENCIL_CONTROL_FUNC(FUNC_NEVER) |
                     A3XX_RB_STENCIL_CONTROL_FAIL(STENCIL_KEEP) |
                     A3XX_RB_STENCIL_CONTROL_ZPASS(STENCIL_KEEP) |
                     A3XX_RB_STENCIL_CONTROL_ZFAIL(STENCIL_KEEP) |
                     A3XX_RB_STENCIL_CONTROL_FUNC_BF(FUNC_NEVER) |
                     A3XX_RB_STENCIL_CONTROL_FAIL_BF(STENCIL_KEEP) |
                     A3XX_RB_STENCIL_CONTROL_ZPASS_BF(STENCIL_KEEP) |
                     A3XX_RB_STENCIL_CONTROL_ZFAIL_BF(STENCIL_KEEP));

   OUT_PKT0(ring, REG_A3XX_RB_STENCILREFMASK, 2);
   OUT_RING(ring, 0xff000000 | A3XX_RB_STENCILREFMASK_STENCILREF(0) |
                     A3XX_RB_STENCILREFMASK_STENCILMASK(0) |
                     A3XX_RB_STENCILREFMASK_STENCILWRITEMASK(0xff));
   OUT_RING(ring, 0xff000000 | A3XX_RB_STENCILREFMASK_STENCILREF(0) |
                     A3XX_RB_STENCILREFMASK_STENCILMASK(0) |
                     A3XX_RB_STENCILREFMASK_STENCILWRITEMASK(0xff));

   OUT_PKT0(ring, REG_A3XX_GRAS_SU_MODE_CONTROL, 1);
   OUT_RING(ring, A3XX_GRAS_SU_MODE_CONTROL_LINEHALFWIDTH(0));

   OUT_PKT0(ring, REG_A3XX_GRAS_CL_CLIP_CNTL, 1);
   OUT_RING(ring, 0x00000000); /* GRAS_CL_CLIP_CNTL */

   static int skip_tile_wfi = -1;
   if (unlikely(skip_tile_wfi < 0)) {
      const char *env = getenv("QFD_SKIP_TILE_WFI");
      skip_tile_wfi = (!env || strcmp(env, "0") != 0) ? 1 : 0;
   }
   if (!skip_tile_wfi)
      fd_wfi(batch, ring);
   OUT_PKT0(ring, REG_A3XX_GRAS_CL_VPORT_XOFFSET, 6);
   OUT_RING(ring, A3XX_GRAS_CL_VPORT_XOFFSET((float)pfb->width * 0.5f * fs - 0.5f));
   OUT_RING(ring, A3XX_GRAS_CL_VPORT_XSCALE((float)pfb->width * 0.5f * fs));
   OUT_RING(ring, A3XX_GRAS_CL_VPORT_YOFFSET((float)pfb->height * 0.5f * fs - 0.5f));
   OUT_RING(ring, A3XX_GRAS_CL_VPORT_YSCALE(-(float)pfb->height * 0.5f * fs));
   OUT_RING(ring, A3XX_GRAS_CL_VPORT_ZOFFSET(0.0f));
   OUT_RING(ring, A3XX_GRAS_CL_VPORT_ZSCALE(1.0f));

   OUT_PKT0(ring, REG_A3XX_RB_MODE_CONTROL, 1);
   OUT_RING(ring, A3XX_RB_MODE_CONTROL_RENDER_MODE(RB_RESOLVE_PASS) |
                     A3XX_RB_MODE_CONTROL_MARB_CACHE_SPLIT_MODE |
                     A3XX_RB_MODE_CONTROL_MRT(0));

   OUT_PKT0(ring, REG_A3XX_RB_RENDER_CONTROL, 1);
   OUT_RING(ring,
            A3XX_RB_RENDER_CONTROL_DISABLE_COLOR_PIPE |
               A3XX_RB_RENDER_CONTROL_ENABLE_GMEM |
               A3XX_RB_RENDER_CONTROL_ALPHA_TEST_FUNC(FUNC_NEVER) |
               A3XX_RB_RENDER_CONTROL_BIN_WIDTH(batch->gmem_state->bin_w));

   OUT_PKT0(ring, REG_A3XX_GRAS_SC_CONTROL, 1);
   OUT_RING(ring, A3XX_GRAS_SC_CONTROL_RENDER_MODE(RB_RESOLVE_PASS) |
                     A3XX_GRAS_SC_CONTROL_MSAA_SAMPLES(samples) |
                     A3XX_GRAS_SC_CONTROL_RASTER_MODE(
                        samples == MSAA_ONE ? 1 : 0));

   OUT_PKT0(ring, REG_A3XX_PC_PRIM_VTX_CNTL, 1);
   OUT_RING(ring,
            A3XX_PC_PRIM_VTX_CNTL_STRIDE_IN_VPC(0) |
               A3XX_PC_PRIM_VTX_CNTL_POLYMODE_FRONT_PTYPE(PC_DRAW_TRIANGLES) |
               A3XX_PC_PRIM_VTX_CNTL_POLYMODE_BACK_PTYPE(PC_DRAW_TRIANGLES) |
               A3XX_PC_PRIM_VTX_CNTL_PROVOKING_VTX_LAST);

   OUT_PKT0(ring, REG_A3XX_GRAS_SC_WINDOW_SCISSOR_TL, 2);
   OUT_RING(ring, A3XX_GRAS_SC_WINDOW_SCISSOR_TL_X(0) |
                     A3XX_GRAS_SC_WINDOW_SCISSOR_TL_Y(0));
   OUT_RING(ring, A3XX_GRAS_SC_WINDOW_SCISSOR_BR_X(
                     MIN2(0x1fffu, pfb->width * msaa_s - 1u)) |
                     A3XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(
                        MIN2(0x1fffu, pfb->height * msaa_s - 1u)));

   OUT_PKT0(ring, REG_A3XX_VFD_INDEX_MIN, 4);
   OUT_RING(ring, 0); /* VFD_INDEX_MIN */
   OUT_RING(ring, 2); /* VFD_INDEX_MAX */
   OUT_RING(ring, 0); /* VFD_INSTANCEID_OFFSET */
   OUT_RING(ring, 0); /* VFD_INDEX_OFFSET */

   fd3_program_emit(ring, &emit, 0, NULL);
   fd3_emit_vertex_bufs(ring, &emit);
}

void
emit_rendering_pass_restore(struct fd_batch *batch)
{
   struct fd_ringbuffer *ring = batch->gmem;
   struct pipe_framebuffer_state *pfb = &batch->framebuffer;

   OUT_PKT0(ring, REG_A3XX_RB_MODE_CONTROL, 1);
   OUT_RING(ring, A3XX_RB_MODE_CONTROL_RENDER_MODE(RB_RENDERING_PASS) |
                     A3XX_RB_MODE_CONTROL_MARB_CACHE_SPLIT_MODE |
                     A3XX_RB_MODE_CONTROL_MRT(MAX2(1, pfb->nr_cbufs) - 1));

   OUT_PKT0(ring, REG_A3XX_GRAS_SC_CONTROL, 1);
   OUT_RING(ring, A3XX_GRAS_SC_CONTROL_RENDER_MODE(RB_RENDERING_PASS) |
                     A3XX_GRAS_SC_CONTROL_MSAA_SAMPLES(
                        fd_msaa_samples(pfb->samples)) |
                     A3XX_GRAS_SC_CONTROL_RASTER_MODE(0));
}

static uint32_t
fd3_pack_clear_color(enum pipe_format pfmt, const union pipe_color_union *color)
{
   union util_color uc = {0};
   union pipe_color_union c = *color;

   switch (fd3_pipe2color(pfmt)) {
   case RB_R8_UNORM:
   case RB_R8G8_UNORM:
      util_pack_color_union(pfmt, &uc, &c);
      break;
   case RB_R5G6B5_UNORM:
   case RB_R5G5B5A1_UNORM:
   case RB_R4G4B4A4_UNORM:
      /* A3xx 16bpp packed color formats have swap=WXYZ and linear transfer;
       * swap R/B so RB_CLEAR_COLOR holds canonical RB channel order.
       */
      c.f[0] = color->f[2];
      c.f[2] = color->f[0];
      util_pack_color_union(pfmt, &uc, &c);
      break;
   case RB_R8G8B8A8_UNORM: {
      enum pipe_format canonical = util_format_is_srgb(pfmt)
                                      ? PIPE_FORMAT_R8G8B8A8_SRGB
                                      : PIPE_FORMAT_R8G8B8A8_UNORM;
      if (!util_format_has_alpha(pfmt))
         c.f[3] = 1.0f;
      util_pack_color_union(canonical, &uc, &c);
      break;
   }
   case RB_R10G10B10A2_UNORM:
      if (!util_format_has_alpha(pfmt))
         c.f[3] = 1.0f;
      util_pack_color_union(PIPE_FORMAT_R10G10B10A2_UNORM, &uc, &c);
      break;
   default:
      util_pack_color_union(pfmt, &uc, &c);
      break;
   }

   return uc.ui[0];
}

static void
emit_subpass_clears(struct fd_batch *batch,
                    struct fd_batch_subpass *subpass) assert_dt
{
   const struct fd_gmem_stateobj *gmem = batch->gmem_state;
   struct pipe_framebuffer_state *pfb = &batch->framebuffer;
   struct fd_ringbuffer *ring = batch->gmem;
   uint32_t buffers = subpass->fast_cleared;
   bool has_zs =
      pfb->zsbuf.texture && (buffers & (FD_BUFFER_DEPTH | FD_BUFFER_STENCIL));
   bool zs_is_z16 = false;
   bool zs_full = false;
   bool zs_done = false;
   uint32_t zs_fastclear_mask = 0;
   uint32_t zs_clear_depth = 0;
   uint32_t zs_clear_stencil = 0;

   if (!buffers)
      return;

   emit_resolve_pass_setup(batch);

   if (has_zs) {
      enum pipe_format zfmt = pfb->zsbuf.format;
      zs_is_z16 = (zfmt == PIPE_FORMAT_Z16_UNORM);

      if (buffers & FD_BUFFER_DEPTH)
         zs_clear_depth = util_pack_z(zfmt, subpass->clear_depth);
      if (buffers & FD_BUFFER_STENCIL)
         zs_clear_stencil = subpass->clear_stencil & 0xff;

      if (zs_is_z16) {
         zs_fastclear_mask = 0xf;
         zs_full = true;
      } else if (zfmt == PIPE_FORMAT_Z24X8_UNORM) {
         zs_fastclear_mask = 0x7;
         zs_full = true;
      } else {
         if (buffers & FD_BUFFER_DEPTH)
            zs_fastclear_mask |= 0x7;
         if (buffers & FD_BUFFER_STENCIL)
            zs_fastclear_mask |= 0x8;
         zs_full = (zs_fastclear_mask == 0xf);
      }
   }

   OUT_PKT0(ring, REG_A3XX_RB_DEPTH_CLEAR, 1);
   OUT_RING(ring, zs_clear_depth);

   OUT_PKT0(ring, REG_A3XX_RB_STENCIL_CLEAR, 1);
   OUT_RING(ring, zs_clear_stencil);

   if (buffers & FD_BUFFER_COLOR) {
      for (unsigned i = 0; i < pfb->nr_cbufs; i++) {
         if (!pfb->cbufs[i].texture)
            continue;
         if (!(buffers & (PIPE_CLEAR_COLOR0 << i)))
            continue;

         enum pipe_format pfmt = pfb->cbufs[i].format;
         enum a3xx_color_swap swap = fd3_pipe2swap(pfmt);
         uint32_t packed = fd3_pack_clear_color(pfmt, &subpass->clear_color[i]);
         uint32_t copy_cntl =
            A3XX_RB_COPY_CONTROL_MSAA_RESOLVE(MSAA_ONE) |
            A3XX_RB_COPY_CONTROL_MODE(RB_COPY_CLEAR) |
            A3XX_RB_COPY_CONTROL_FASTCLEAR(0xf) |
            A3XX_RB_COPY_CONTROL_GMEM_BASE(gmem->cbuf_base[i]);

         /* Piggyback full depth/stencil clear onto Color RT0 when safe. */
         if (has_zs && !zs_done && zs_full) {
            copy_cntl |= A3XX_RB_COPY_CONTROL_DEPTHCLEAR;
            zs_done = true;
         }

         OUT_PKT0(ring, REG_A3XX_RB_CLEAR_COLOR_DW0, 4);
         OUT_RING(ring, packed);
         OUT_RING(ring, packed);
         OUT_RING(ring, packed);
         OUT_RING(ring, packed);

         OUT_PKT0(ring, REG_A3XX_RB_COPY_CONTROL, 1);
         OUT_RING(ring, copy_cntl);

         OUT_PKT0(ring, REG_A3XX_RB_COPY_DEST_INFO, 1);
         OUT_RING(ring,
                  A3XX_RB_COPY_DEST_INFO_TILE(LINEAR) |
                     A3XX_RB_COPY_DEST_INFO_FORMAT(fd3_pipe2color(pfmt)) |
                     A3XX_RB_COPY_DEST_INFO_SWAP(swap) |
                     A3XX_RB_COPY_DEST_INFO_DITHER_MODE(DITHER_DISABLE));

         fd_draw(batch, ring, DI_PT_RECTLIST, IGNORE_VISIBILITY,
                 DI_SRC_SEL_AUTO_INDEX, 2, 0, INDEX_SIZE_IGN, 0, 0, NULL);
      }
   }

   if (has_zs && !zs_done) {
      enum pipe_format zfmt = pfb->zsbuf.format;

      if (zs_is_z16) {
         OUT_PKT0(ring, REG_A3XX_RB_CLEAR_COLOR_DW0, 4);
         OUT_RING(ring, 0x00000000);
         OUT_RING(ring, 0x00000000);
         OUT_RING(ring, 0x00000000);
         OUT_RING(ring, 0x00000000);

         OUT_PKT0(ring, REG_A3XX_RB_COPY_CONTROL, 1);
         OUT_RING(ring, A3XX_RB_COPY_CONTROL_MSAA_RESOLVE(MSAA_ONE) |
                           A3XX_RB_COPY_CONTROL_DEPTHCLEAR);

         OUT_PKT0(ring, REG_A3XX_RB_COPY_DEST_INFO, 1);
         OUT_RING(ring, 0x00000000);
      } else {
         uint32_t packed = util_pack_z_stencil(
            zfmt,
            (buffers & FD_BUFFER_DEPTH) ? subpass->clear_depth : 0.0,
            (buffers & FD_BUFFER_STENCIL) ? (subpass->clear_stencil & 0xff) : 0);

         OUT_PKT0(ring, REG_A3XX_RB_CLEAR_COLOR_DW0, 4);
         OUT_RING(ring, packed);
         OUT_RING(ring, packed);
         OUT_RING(ring, packed);
         OUT_RING(ring, packed);

         OUT_PKT0(ring, REG_A3XX_RB_COPY_CONTROL, 1);
         OUT_RING(ring, A3XX_RB_COPY_CONTROL_MSAA_RESOLVE(MSAA_ONE) |
                           A3XX_RB_COPY_CONTROL_MODE(RB_COPY_CLEAR) |
                           A3XX_RB_COPY_CONTROL_FASTCLEAR(zs_fastclear_mask) |
                           A3XX_RB_COPY_CONTROL_GMEM_BASE(gmem->zsbuf_base[0]));

         OUT_PKT0(ring, REG_A3XX_RB_COPY_DEST_INFO, 1);
         OUT_RING(ring,
                  A3XX_RB_COPY_DEST_INFO_TILE(LINEAR) |
                     A3XX_RB_COPY_DEST_INFO_FORMAT(fd3_pipe2color(zfmt)) |
                     A3XX_RB_COPY_DEST_INFO_SWAP(fd3_pipe2swap(zfmt)) |
                     A3XX_RB_COPY_DEST_INFO_DITHER_MODE(DITHER_DISABLE));
      }

      fd_draw(batch, ring, DI_PT_RECTLIST, IGNORE_VISIBILITY,
              DI_SRC_SEL_AUTO_INDEX, 2, 0, INDEX_SIZE_IGN, 0, 0, NULL);
   }

   emit_rendering_pass_restore(batch);
}

void
fd3_emit_tile(struct fd_batch *batch, const struct fd_tile *tile) assert_dt
{
   foreach_subpass (subpass, batch) {
      if (subpass->fast_cleared)
         emit_subpass_clears(batch, subpass);

      fd3_emit_ib(batch->gmem, subpass->draw);
   }
}

void
fd3_buffer_upload(struct fd_context *ctx, struct fd_resource *rsc,
                  unsigned offset, const void *data, unsigned size) assert_dt
{
   struct fd_batch *batch = fd_context_batch_nondraw(ctx);
   struct fd_ringbuffer *ring = batch->draw;
   const uint32_t *src = (const uint32_t *)data;
   unsigned remaining = size >> 2;
   unsigned cur_off = offset;

   fd_batch_resource_write(batch, rsc);

   /* Wait for any prior 3D draw reading rsc->bo to finish before CP
    * overwrites the buffer in-place. */
   fd_reset_wfi(batch);
   fd_wfi(batch, ring);

   while (remaining > 0) {
      unsigned chunk = remaining > 256 ? 256 : remaining;
      OUT_PKT3(ring, CP_MEM_WRITE, 1 + chunk);
      OUT_RELOC(ring, rsc->bo, cur_off, 0, 0);
#ifdef __QNXNTO__
      qfd_fast_memcpy(ring->cur, src, (size_t)chunk << 2);
#else
      memcpy(ring->cur, src, (size_t)chunk << 2);
#endif
      ring->cur += chunk;
      src += chunk;
      cur_off += chunk << 2;
      remaining -= chunk;
   }

   /* Ensure subsequent VFD/UCHE reads see the newly written dwords.
    * Android V@127.0 (oxili_cmdbuffer_insert_partial_cache_invalidate, 0xaf1a0)
    * uses range-based UCHE_CACHE_INVALIDATE0/1 (0x0ea0/0x0ea1) with start GPU
    * address in REG0[27:0] and (end GPU address | OPCODE(INVALIDATE)) in
    * REG1[29:0] (ENTIRE_CACHE=0) instead of flushing the entire UCHE.
    * Fall back to full UCHE invalidation if either address exceeds 28 bits. */
   static int partial_uche_inv = -1;
   if (unlikely(partial_uche_inv < 0)) {
      const char *env = getenv("QFD_PARTIAL_UCHE_INV");
      partial_uche_inv = (!env || strcmp(env, "0") != 0) ? 1 : 0;
   }
   fd_reset_wfi(batch);
   if (partial_uche_inv) {
      uint32_t inv_off = offset & ~63u;
      uint32_t inv_size = align((offset - inv_off) + size, 64u);
      uint32_t inv_end = inv_size ? (inv_off + inv_size - 1u) : inv_off;
      uint32_t bo_sz = fd_bo_size(rsc->bo);
      if (bo_sz > 0 && inv_end >= bo_sz)
         inv_end = bo_sz - 1u;
      uint64_t start_iova = fd_bo_get_iova(rsc->bo) + inv_off;
      uint64_t end_iova = fd_bo_get_iova(rsc->bo) + inv_end;
      if (((start_iova | end_iova) & ~0x0fffffffull) == 0) {
         fd_wfi(batch, ring);
         OUT_PKT0(ring, REG_A3XX_UCHE_CACHE_INVALIDATE0_REG, 2);
         OUT_RELOC(ring, rsc->bo, inv_off, 0, 0);
         OUT_RELOC(ring, rsc->bo, inv_end,
                   A3XX_UCHE_CACHE_INVALIDATE1_REG_OPCODE(INVALIDATE), 0);
      } else {
         fd3_emit_cache_flush(batch, ring);
      }
   } else {
      fd3_emit_cache_flush(batch, ring);
   }

   fd_batch_needs_flush(batch);
   fd_batch_reference(&batch, NULL);
}
