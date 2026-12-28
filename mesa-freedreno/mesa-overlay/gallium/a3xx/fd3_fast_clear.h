/*
 * Copyright © 2013 Rob Clark <robclark@freedesktop.org>
 * SPDX-License-Identifier: MIT
 *
 * A3xx (Adreno 320) fast-clear / resolve-pass helpers extracted from
 * fd3_draw.c and fd3_gmem.c.  Kept as a separate translation unit so the
 * upstream draw/gmem files only carry the minimal ctx->clear / ctx->emit_tile
 * hooks.
 */

#ifndef FD3_FAST_CLEAR_H_
#define FD3_FAST_CLEAR_H_

#include "pipe/p_state.h"

#include "freedreno_context.h"
#include "freedreno_util.h"

struct fd_batch;
struct fd_resource;
struct fd_tile;

bool fd3_clear(struct fd_context *ctx, enum fd_buffer_mask buffers,
               const union pipe_color_union *color, double depth,
               unsigned stencil) assert_dt;

void fd3_emit_tile(struct fd_batch *batch, const struct fd_tile *tile) assert_dt;

void emit_resolve_pass_setup(struct fd_batch *batch) assert_dt;

void emit_rendering_pass_restore(struct fd_batch *batch);

void fd3_buffer_upload(struct fd_context *ctx, struct fd_resource *rsc,
                       unsigned offset, const void *data,
                       unsigned size) assert_dt;

#endif /* FD3_FAST_CLEAR_H_ */
