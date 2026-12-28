# Adreno 320 (`a3xx` / Oxili) External Driver & Firmware RE and Optimization Opportunities

*Recorded 2026-12-09 against `audi-mib2q-retroarch` (`feat/qnx-freedreno-bringup`).*

This document consolidates reverse-engineering findings from three external reference stacks — **Android Adreno 320 `V@127.0`**, **BlackBerry Z30 (`10.3.3.3216`, QNX + MSM8960T / Adreno 320)**, and **Harman MHI2 MU1484 (Tegra 3)** — compared directly against Audi MHI2Q MU1329 stock drivers and our Mesa Freedreno `fd3` (`a3xx`) source tree. It also records the profiling findings from `build/profiles/wipeout_after_fence.prof` and `build/profiles/session_20261207/ppsspp_perf.log` so future optimization passes have a concrete, evidence-backed backlog.

---

## 1. Inspected External Reference Stacks

### 1.1 Android Adreno 320 Proprietary Driver (`V@127.0`, Oct 21 2015) — **Primary RE Reference**
- **Sources:** TheMuppets `proprietary_vendor_asus` (`flo`, Nexus 7 2013, `lineage-17.1`) and `proprietary_vendor_samsung` (`jf-common`, Galaxy S4, `lineage-18.1`). All 7 shared `.so`s are **byte-for-byte identical** across both devices.
- **Reference blobs:** `flo-lineage-17.1` (and `jf-common-lineage-18.1`), provided externally via `QFD_ANDROID_V127_DIR`.
- **Driver build tag:** `OpenGL ES 3.0 V@127.0 AU@ (GIT@I96aee987eb)`, built `Oct 21 2015` (GCC 4.9 Android 22 / Marshmallow — the final mature production Oxili/A3xx driver).
- **Why it is unusually valuable:** `libGLESv2_adreno.so` exports **3,547 named internal symbols** (`oxili_*`, `rb_*`, `core_gl*`), `libadreno_utils.so` exports all surface alignment/padding helpers, and `libgsl.so` contains `gsl_pm4cc_oxili.c` (PM4 consistency checker) + `get_panel_settings()`.

| Binary | Size | SHA-256 |
|---|---:|---|
| `libGLESv2_adreno.so` | 1.3 MB | `e5d612794559355fd6d85c11c4ba22e0d360b9b46d6e0bbed6ab18678bad20d6` |
| `libEGL_adreno.so` | 175 KB | `562d5a974c1049b67a261333ef5438f749948ee04dd2044b93912e1259742f41` |
| `eglsubAndroid.so` | 42 KB | `662b47ec9a479848858495f0d3f0ea0d23a5dc174df92293f04481a6311e5b65` |
| `libgsl.so` | 239 KB | `0f5fc158ebbb3864ae0123d92544b044dd24eadc2d381e5525bc3dae6f37ff18` |
| `libadreno_utils.so` | 22 KB | `db589544be9252948644990ebe418b02859a116dfcd3458bde1f6bb831a3c450` |
| `libc2d30-a3xx.so` | 692 KB | `4ea5f6528eb72ce4135fd0137572990ffa8cc0ae64980dd37fe1d19e74c73c86` |
| `libsc-a3xx.so` | 4.3 MB | `490b69fb4bc0518b5cf7a7908e54aee091b5bcf0f76da20999517ebb2c698695` |
| `libllvm-qcom.so` (`flo` only) | 19 MB | `6791692a11871fb8f554cafd6abdf69fd8db750c1ae81535840c9ea627543173` |

### 1.2 BlackBerry Z30 (`10.3.3.3216`, `STA100`, QNX + MSM8960T / Adreno 320)
- **Archive:** `Z30_10.3.3.3216_STA100.exe` (`sha256: d83b04dc9bb3e12b9b6a29b05d2aeb6350cabb6fca85866c231609ba575821e2`). Confirmed final official BB10 OS release.
- **Extracted stack:** `z30-10.3.3.3216/graphics-stack/` (278 files unpacked from QCFM v2 + RCFS LZO1X).
- **Verdict vs Audi MHI2Q MU1329 (`build/stock-drivers/`):**
  - **Audi MHI2Q is ~1–2 years newer** than Z30 (`2014/12`–`2015/01`): MHI2Q `OpenGLES20.so` supports up to `Adreno (TM) 530` (vs Z30 `430`), MHI2Q `libscreen.so.1` adds `screen_*_stream*` and `screen_acquire_buffer`/`screen_release_buffer`, and MHI2Q `libGSLUser.so` adds `gsl_syncobj_*` and `gsl_command_issueib_with_alloc_list`.
  - Binary size differences are primarily **Thumb-2 (`-mthumb`)** on Z30 vs **ARM32** on MHI2Q (Z30 `libGSLUser.so` is larger solely because `GSL_CFF_DUMP` register-name tables are compiled in).
  - **All QNX GSL/Screen swapchain invariants are identical:**
    - `GSLKernel-A320.so` (`kgsl_pers_allocpmem` @ `0x20c40`) has the **exact same dead-code WC (`0x200`) bug** (`if (flags & 0x08000000) 0x400; else if ((flags & 0x0c000000) == 0x0c000000) 0x200;`).
    - `eglsub-screen.so` (`0x2854`) uses the exact same `munlock()` + `msync(..., 0x2000002)` (`MS_CACHE_ONLY`) cache flush.
    - `eglsub-screen.so` (`0x5bca` / `0x694a`) uses the exact same `DEFER(4)` / `FLUSH(8)` `screen_updater_thread` swapchain architecture we already implemented in `qfd_winsys.c`.
  - **Conclusion:** No newer QNX `GSL`/`libscreen`/swapchain tricks exist in BB10 beyond what MHI2Q already ships.

### 1.3 Harman MHI2 MU1484 (`MHI2_US_AU37x_K5512_1_MU1484 (A3).7z`, Tegra 3)
- **Extracted:** `mu1484-extracted/` (`mifs-stage2.img` decompressed via `LZO1Z` + `imagefs.py`; `app.img` inspected read-only).
- **Conclusion:** Tegra MHI2 does **not** use QNX Screen (`libscreen.so.1`) at all — it uses Nvidia's `libnvwsi.so`, `libnvcwm.so`, `libKD.so`, `libWFD.so.1`, `libnvrm.so`. Not applicable to MHI2Q.

---

## 2. Android `V@127.0` (`libGLESv2_adreno.so` / `libadreno_utils.so` / `libgsl.so`) vs Mesa `fd3`

### 2.1 Per-Draw `HLSQ_FLUSH` (`CP_EVENT_WRITE(0x07)`) & A320 Hardware Workaround Table
- **Exact `CP_EVENT_WRITE` IDs (`adreno_pm4.xml`):**
  - `0x07` = **`HLSQ_FLUSH`** (`A3XX–A4XX`)
  - `0x18` = **`PERFCOUNTER_STOP`** (`A2XX–A4XX`)
- **Android (`oxili_detect_workarounds` @ `0xbee40`, `oxili_wa_predraw` @ `0xbffd2`, `oxili_wa_postdraw` @ `0xc0130`, `oxili_write_event_write` @ `0xaf6d8`, `oxili_gpuprogram_submit{constants,samplers}_indirect` @ `0xb60c8`/`0xb69e0`):**
  - **Qualcomm NEVER emits `HLSQ_FLUSH` (`0x07`) per draw on ANY Adreno 320 revision!** `CP_EVENT_WRITE(0x07)` + `CP_WAIT_FOR_IDLE` is ONLY emitted when transitioning HLSQ load mode from `SS_INDIRECT` (`4`) back to `SS_DIRECT` (`0`) (`oxili_gpuprogram_submitconstants_indirect` / `oxili_gpuprogram_submitsamplers_indirect`).
  - Meanwhile, `oxili_wa_predraw` emits `CP_EVENT_WRITE(0x18)` (**`PERFCOUNTER_STOP`**) only if `((*wa & 0x04400000) == 0x04000000) || (wa[1] & 0x0002)`.
  - Decoded per-revision workaround bitmasks for all Adreno 320 revisions:

| Chip ID | Rev | `wa[0]` | `wa[1]` | Per-draw `HLSQ_FLUSH` (`0x07`) | Pre-draw `PERFCOUNTER_STOP` (`0x18`) | SP double-write (`0x22c4/e0/d8/e6`, bit 19) | Pre-draw `0x2206` (`HLSQ_CONST_VSPRESV_RANGE_REG`, bit 20) | Post-draw `0x2200` (`HLSQ_CONTROL_0_REG`, bit 25) | `EVENT_WRITE` WFI wrap | `EVENT_WRITE` dummy draw (bit 26) |
|---|---|---|---|---|---|---|---|---|---|---|
| `0x03020000` | A320v1.0 | `0xfbffffff` | `0x007d` | **Never** | No | Yes | Yes | Yes | Yes | No |
| `0x03020001` | A320v1.1 | `0xffbfefff` | `0x007d` | **Never** | Yes | Yes | Yes | Yes | No | Yes |
| `0x03020002` | A320v2.0 | `0xf3b78307` | `0x00f9` | **Never** | No | No | Yes | Yes | No | No |
| `0x03020100` | A320v3.0 | `0xf7b78307` | `0x0079` | **Never** | Yes | No | Yes | Yes | No | Yes |
| `0x03020101` | A320v3.1 | `0xd3b78307` | `0x00f9` | **Never** | No | No | Yes | Yes | No | No |

  - Note: Check the exact live MHI2Q `chip_id` on the physical car (QEMU reports `0x03020000`; real APQ8064 / 602A is typically `0x03020002` or `0x03020100`).
- **Mesa (`a3xx/fd3_emit.c:735-748`):**
  - Emits `CP_EVENT_WRITE(HLSQ_FLUSH)` (`0x07`) unconditionally on **every single draw** in both draw and binning rings (~1,200/frame in WipEout Pure), with an upstream comment `/* TODO we should not need this or fd_wfi() before emit_constants() */`.
  - Our existing `QFD_SKIP_HLSQ_FLUSH=1` guard still emits `HLSQ_FLUSH` on every `FD_DIRTY_CONST` (almost every draw in PPSSPP).
- **Actionable Opportunity:** Since Mesa `fd3` emits direct constants (`SS_DIRECT`) rather than switching between `SS_INDIRECT` and `SS_DIRECT` (except when indirect UBOs/const buffers are mixed with direct constants), test dropping per-draw `HLSQ_FLUSH` completely on A320 (or emitting it only on `SS_INDIRECT -> SS_DIRECT` transitions, matching Qualcomm).

### 2.2 Unnecessary Per-Draw `fd_wfi()` on Texture & Viewport Updates
- **Android (`procedure_callers(oxili_cmdbuffer_insertwaitforidle)`):**
  - Callers of `oxili_cmdbuffer_insertwaitforidle` are strictly: `oxili_blt_2d_internal`, `oxili_blt_1d`, `oxili_write_event_write`, `oxili_write_event_write_ts`, `oxili_set_hw_gras_clipplane_regs`, `oxili_init_preamble`, `oxili_init_hw`, perfcounters, `oxili_loadexecutable` (only behind a debug flag), `oxili_config_binning_pass_cmd`, `FUN_000bcca4` (point-sprite WA only), `oxili_process_primitive_flags` (dirty bit `0x800` only), and draw end (debug flag only).
  - **`oxili_gpuprogram_submitsamplers_direct` / `_indirect` NEVER emit a WFI.**
  - **`oxili_sethwstate_viewport` / `oxili_set_hw_gras_cl_viewport_xy_scale_offset_reg` (`GRAS_CL_VPORT_XOFFSET` `0x2048..0x204d`) NEVER emit a WFI.**
- **Mesa (`a3xx/fd3_emit.c:688`, `a3xx/fd3_emit.c:820-821`):**
  - Calls `fd_wfi(ctx->batch, ring)` unconditionally on **every `FD_DIRTY_VIEWPORT`** and **every `FD_DIRTY_TEX`** — draining the entire GPU pipeline on every texture bind change.
- **Actionable Opportunity:** Remove (or gate behind an env var for A/B testing on car) `fd_wfi()` on `FD_DIRTY_TEX` and `FD_DIRTY_VIEWPORT`. High safety, direct GPU throughput win + lower cmdstream overhead.

### 2.3 Per-Draw CPU & Command-Stream Bloat (`fd3_draw.c` & `fd3_emit.c`)
- **Mip-address table over-emission (`emit_textures`):**
  - **Mesa (`a3xx/fd3_emit.c:196-231`):** Always emits all `BASETABLE_SZ = 14` mipmap base address dwords per texture (`OUT_RELOC` for active mips + `0` padding for the rest) via `CP_LOAD_STATE(SS_DIRECT)`. For PPSSPP's 1-mip textures, 13 of 14 dwords are wasted zeros on every texture switch.
  - **Android (`oxili_gpuprogram_submitsamplers_direct` @ `0xb6840`):** Only loads `cVar8 = (max_level & 0xf) + 1` dwords (`1` dword for non-mipmapped textures!). Furthermore, by default (`oxili_gpuprogram_submitsamplers_indirect` @ `0xb69e0`, `oxili_gpuprogram_submitconstants_indirect` @ `0xb60c8`), Qualcomm packs samplers/textures/constants into a reusable indirect GPU buffer (`CP_LOAD_STATE` with `SS_INDIRECT`), shrinking IB1/IB2 size substantially.
- **Redundant per-draw register writes (`fd3_draw.c:50-70`):**
  - **Mesa:** Unconditionally emits **every draw in BOTH draw & binning rings**:
    - `REG_A3XX_PC_VERTEX_REUSE_BLOCK_CNTL = 0x0000000b` (constant — already written once in `fd3_emit_restore`!)
    - `REG_A3XX_VFD_INDEX_MIN`, `VFD_INDEX_MAX`, `VFD_INSTANCEID_OFFSET`, `VFD_INDEX_OFFSET` (5 dwords)
    - `REG_A3XX_PC_RESTART_INDEX` (2 dwords)
    - `REG_A3XX_PC_PRIM_VTX_CNTL` (2 dwords in `fd3_emit.c:632-651`)
  - **Android (`FUN_000bcca4` @ `0xbcca4`):** Never rewrites `PC_VERTEX_REUSE_BLOCK_CNTL` per draw; only writes `VFD_INDEX_OFFSET` (`0x2245`) when `first != 0` and `VFD_INSTANCEID_OFFSET` (`0x2244`) when `instance_count > 1` (resetting to 0 after); only updates `PC_PRIM_VTX_CNTL` on dirty state changes.
- **Redundant `ir3_cache_lookup()` on every draw (`fd3_draw.c:115-116`):**
  - **Mesa:** Calls `ir3_cache_lookup(ctx->shader_cache, &emit.key, &ctx->debug)` on **every draw** even when `FD_DIRTY_PROG | FD_DIRTY_RASTERIZER | FD_DIRTY_UCP` are all clean. Caching the last `struct fd3_program_stateobj *` on `fd3_context` and invalidating only when those bits (or key fields) change removes a hash lookup per draw.
- **Unconditional double emission (draw + binning rings) (`fd3_draw.c:136-146`):**
  - **Mesa:** Always executes `draw_impl()` twice per draw (once into `batch->draw`, once into `batch->binning`), doubling CPU emission work even for single-bin or sysmem/bypass passes.
  - **Android (`oxili_primitive_drawarrays` @ `0xbe710`, `oxili_primitive_drawelements` @ `0xbe994`):** Checks `(ctx->flags & 4)` (HW binning active) and **skips emitting the binning stream completely** when the current FBO is in direct/sysmem or single-bin mode.
- **Client-side immediate indices (`oxili_primitive_drawelements` @ `0xbe994`):**
  - For non-VBO client index pointers, Qualcomm emits `CP_DRAW_INDX` with `DI_SRC_SEL_IMMEDIATE` (`0xc0003600`) directly inline into the command buffer, avoiding VBO/staging upload overhead.

### 2.4 A320 Micro-Tiling (`TILE_4X4` / `TILE_4X2`) & UCHE 2048-Byte Stride-Aliasing Padding
- **No Macrotiling on A320 (`libadreno_utils.so`: `isMacroTilingSupportedByGpu` @ `0x11e68`):**
  - Returns `0` for all A3xx GPUs (`0x4000500+` A4xx/A5xx only). A320 supports linear and 4×2/4×4 micro-tiling only.
- **Texture & Surface Tiling (`oxili_init_tile_info` @ `0xbbc1c` vs Mesa `fd3_screen.c:103`, `fd3_resource.c:24-28`):**
  - **Android:** Enables micro-tiling **by default** on **all depth textures** and on **all color textures** with `width >= 8 && height >= 8 && (padded_width * bpp * 32) <= 0x200000` (2 MB) unless disallowed by usage flags (`param_7 & 0xa`). Aligns tiled height to `align(h, 4)`.
  - **Mesa:** Disables tiling by default (`if (FD_DBG(TTILE)) screen->tile_mode = fd3_tile_mode;`), leaving all textures and offscreen FBOs **linear**. When `FD_MESA_DEBUG=ttile` is enabled, `fd3_resource.c:27` also unnecessarily rounds tiled 2D height to `util_next_power_of_two(height)`, inflating memory usage.
  - **Actionable Opportunity:** Benchmark `FD_MESA_DEBUG=ttile` on MHI2Q (checking both visuals and FPS/VRAM); if clean and faster, fix the power-of-2 height bloat and enable tiling selectively (`w >= 8 && h >= 8`, non-scanout/non-staging).
- **UCHE 2048-Byte (`0x800`) Stride-Aliasing Padding (`libadreno_utils.so`: `compute_aligned_width_and_height` @ `0x11b08`, `oxili_compute_surface_padding` @ `0x1218c`, `a4x_get_padded_width` @ `0x12074`):**
  - On Adreno 320, power-of-2 row strides (e.g., 256 / 512 / 1024 px at 16bpp or 32bpp — hit constantly by PSP's 512-stride framebuffers and power-of-2 textures) alias every scanline onto the **same 2048-byte (`0x800`) UCHE cache set / DRAM bank**.
  - Qualcomm computes a lookup table (`oxili_generate_padding_lookuptable`) via `a4x_get_padded_width()` that steps pitch in **128-byte (`0x80 / bpp` px) increments** to break 2048-byte aliasing (for linear 4bpp surfaces `width >= 448` outside `[641..927]`, and for all tiled/2bpp power-of-2 widths).
  - **Mesa (`fd3_resource.c:18`):** Only aligns pitch to 32 pixels (`fdl_cpp_shift + 5`) with **zero UCHE stride-aliasing padding**.
  - **Actionable Opportunity:** Port `oxili_compute_surface_padding()` logic for non-external/non-scanout A320 textures & FBOs (especially 256/512/1024px wide 16/32bpp surfaces) and measure GPU frame time.

### 2.5 FlexRender (Per-FBO GMEM Binning vs Direct/Sysmem Rendering)
- **Android (`oxili_binning_determine_mode` @ `0xb9df8`, `get_panel_settings` @ `0x37328`):**
  - Tracks per-FBO draw count, vertex/pixel count, and attachment count across frames, comparing against default panel thresholds:
    - `DAT_0004c54c = 100` (draws threshold)
    - `DAT_0004c550 = 10000` (vertex/pixel workload threshold)
    - `DAT_0004c554 = 50`, `DAT_0004c558 = 75`
  - Switches small, single-bin, or low-overdraw FBOs (like PPSSPP's offscreen CLUT/postprocess/HUD passes) directly to **Direct/Sysmem mode**, bypassing the binning pass and GMEM restore/resolve completely.
- **Mesa (`freedreno_autotune.c:138-166`):**
  - `fd_autotune_use_bypass()` requires `screen->gmem_reason_mask != 0`, which is **never set on A3xx**.
  - As a result, A320 always falls into `fallback_use_bypass()`: **any clear (`batch->cleared`), any blend (`FD_GMEM_BLEND_ENABLED`), or `> 5` draws** forces full GMEM tiling + a binning pass!
- **Actionable Opportunity:** Either relax `fallback_use_bypass()` heuristics for small/low-overdraw A320 offscreen FBOs (or wire up `gmem_reason_mask` / sample-passed autotune on A320) and skip binning-ring emission for single-bin / known-bypass passes.

### 2.6 Partial Range UCHE Cache Invalidation & Dynamic VBO Handling
- **Range-based UCHE invalidate (`oxili_cmdbuffer_insert_partial_cache_invalidate` @ `0xaf1a0`):**
  - Instead of full-cache invalidation (`REG_A3XX_UCHE_CACHE_INVALIDATE1_REG = 0x90000000`), Qualcomm writes:
    - `0x0ea0` (`UCHE_CACHE_INVALIDATE0_REG`) = `start_gpuaddr`
    - `0x0ea1` (`UCHE_CACHE_INVALIDATE1_REG`) = `size | 0x10000000`
  - Useful after `CP_MEM_WRITE` / CPU VBO updates to avoid evicting unrelated texture lines from UCHE.
- **Dynamic VBO upload (`rb_vbo_cache_buffer` @ `0x963ec` + `oxili_blt_1d` @ `0xaee74`):**
  - Qualcomm uses a 3-tier path for busy VBOs: (1) rename/orphan for `size <= 4096 B` or high coverage, copying untouched prefix/suffix with `oxili_blt_1d` (1D GPU blit choosing 16B/8B/4B/2B/1B aligned formats), (2) temporary staging VBO + `oxili_blt_1d`, (3) fallback resolve/stall.
  - **Comparison with our `71a18d29f` fix:** Our whole-buffer `invalidate_resource()` + `fd3_buffer_upload()` (`CP_MEM_WRITE` nondraw batch) is actually **lighter** than Qualcomm's 1D 3D-blit for small/medium dynamic VBO updates because it stays purely inside CP without touching the 3D shader/RB pipeline.

---

## 3. OpenGL ES 3.0 vs 2.0 Performance Analysis (PPSSPP × Mesa `fd3`)

### 3.1 What PPSSPP Does NOT Use in GLES 3.0 on Freedreno
- **Buffer streaming:** `GLRenderManager::ThreadStart()` (`Common/GPU/OpenGL/GLRenderManager.cpp:68-98`) hard-forces `GLBufferStrategy::SUBDATA` (`glBufferSubData`) on all non-NVIDIA GPUs — **`glMapBufferRange` is never called** on Freedreno. Thus our `71a18d29f` `CP_MEM_WRITE` fix speeds up GLES 2.0 and GLES 3.0 equally.
- **VAOs, UBOs, PBOs, `glTexStorage2D`, `glDrawRangeElements`, `glInvalidateFramebuffer`:** All unused in PPSSPP's GLES backend (`glInvalidateFramebuffer` is loaded in `gl3stub.c:130` but never called).

### 3.2 Why Stock GLES 3.0 Trails GLES 2.0 on Adreno 320
1. **VS + FS Ubershaders auto-enable (`GPU_USE_LIGHT_UBERSHADER`, `GPU_USE_FRAGMENT_UBERSHADER`):**
   - `VertexShaderGenerator.cpp:441-470, 873-946` declares 29 light uniforms (~448 B) uploaded inline via `CP_LOAD_STATE(SS_DIRECT)` on every dirty VS const + 4 unrolled dynamically branched lights.
   - `FragmentShaderGenerator.cpp:322-324, 775-823` adds `u_texNoAlphaMul` uniform updates, triggering extra `FD_DIRTY_SHADER_CONST` → `ring_wfi()` + `HLSQ_FLUSH` + per-pixel ALU.
2. **`GPU_USE_TEXTURE_LOD_CONTROL` auto-enables (`GPU_GLES.cpp:143-144`):**
   - `TextureCacheGLES::ApplySamplingParams()` (`TextureCacheGLES.cpp:97-102`) pushes an extra `GLRRenderCommand::TEXTURELOD` queue entry on **every `BindTexture()`**, uploads extra PSP mip levels, and dirties `FD_DIRTY_TEX` → full `fd_wfi()` + 14-dword mipaddr re-emit (`fd3_emit.c:196-231, 820`).
3. **`glBlitFramebuffer` auto-enables (`thin3d_gl.cpp:588-590`):**
   - A320 has `ctx->blit == NULL` (no 2D blitter), so `glBlitFramebuffer` runs `fd_blitter_blit()` (`u_blitter`) saving/restoring ~20 Gallium states per blit.
4. **Missing `"freedreno"` vendor quirk + `DONT_CARE` GMEM restore regression:**
   - PPSSPP maps `GL_VENDOR = "freedreno"` to `GPU_VENDOR_UNKNOWN`, missing its Adreno `< 600` int-precision quirk (`GLFeatures.cpp:519-523`), enabling Shader Depal and shader `colorWriteMask`/`replaceLogicOp` FBO copies.
   - `FramebufferManagerGLES::UpdateDownloadTempBuffer` (`FramebufferManagerGLES.cpp:37-42`) switches `CLEAR` → `DONT_CARE` in GLES 3.0 *without* calling `glInvalidateFramebuffer`, forcing a redundant GMEM restore from DRAM.

### 3.3 How GLES 3.0 Can Beat GLES 2.0 on A320
- **Zero-code A/B test:** Run GLES 3.0 with `UberShaderVertex=False` and `UberShaderFragment=False` in `ppsspp.ini` to isolate the ubershader penalty while keeping GLES 3.0's real wins:
  - **Bitwise alpha/color test (`bitwiseOps = true`):** Disables `GPU_USE_FRAGMENT_TEST_CACHE`, removing `TEX_SLOT_ALPHATEST` (`testtex` LUT) binds on alpha/color-tested draws.
  - **Dual-source blending (`GL_EXT_blend_func_extended`):** Avoids full FBO copies for stencil-to-alpha draws.
- **High-ROI fixes:**
  1. Wire `glInvalidateFramebuffer()` (and `glDiscardFramebufferEXT()` on GLES 2.0) to `GLRRenderPassAction::DONT_CARE` in `GLQueueRunner.cpp` — Mesa already hooks this directly to `fd_invalidate_resource()` (`freedreno_resource.c:1642-1670`) to skip GMEM depth/stencil resolves.
  2. **Mesa win for both GLES 2.0 & 3.0:** In `tools/qnx-freedreno/mesa-overlay/gallium/qnx_egl_swap.c:220`, invalidate `surf->depth_rsc` via `pipe->invalidate_resource()` before `st_context_flush()` to prevent accidental 1024×480 default-FB depth/stencil resolves on swap.
  3. Cache `minLod`/`maxLod`/`lodBias` in `TextureCacheGLES::ApplySamplingParams()` (and recognize `"freedreno"` in `GLFeatures.cpp`).
  4. *(Caution on `glMapBufferRange`)*: Do not blindly switch `GLPushBuffer` to `FLUSH_INVALIDATE_UNMAP` on QNX without benchmarking — QNX GSL BOs are uncached (`0x000c0000`), so direct scattered CPU writes can be slower than cached `localMemory` + sequential `glBufferSubData`.

---

## 4. Baseline CPU Profile Findings (Dec 6–7 WipEout Pure Traces)

From `build/profiles/wipeout_after_fence.prof` and `build/profiles/session_20261207/ppsspp_perf.log`:

- **Scaling bottleneck in heavy race scenes:**
  - `swap` stays flat at **1.1–1.3 ms** even at **32,000–33,500 draws/s** (~600 draws/frame).
  - Adding `+243 draws/frame` adds `+5.0 ms` of `core` CPU time (**~20.6 µs/draw**), dropping FPS from `62–64` to `51–56`.
  - Audio (`qsa_perf.log`) is clean with `0` underruns.
- **On-CPU time split (`wipeout_after_fence.prof`):**
  - `ppsspp_libretro.so`: **32.7%** (symbols aligned on Dec 6 trace):
    - **`ShaderManagerGLES::ApplyFragmentShader()`** (`cores-src/ppsspp/GPU/GLES/ShaderManagerGLES.cpp:869`): performs an **O(N) linear scan over `linkedShaderCache_`** on every shader switch! Replacing with a hash map (`(vs, fs)` -> `LinkedShader*`) is a zero-risk CPU win.
    - `LinkedShader::UpdateUniforms()` + `SetColorUniform3()` (39 samples).
    - `TextureCacheGLES::ApplySamplingParams()` (29 samples).
    - `GLQueueRunner::PerformRenderPass()` (25 samples on `tid 1`).
  - `libGLESv2.so.1`: **27.4%** (had a build-ID/PT_LOAD mismatch against Dec 8 build; unstripped `libGLESv2.so.1.debug` is now preserved by `tools/qnx-freedreno/build-mesa-qnx.sh` so a fresh capture on the car will give exact function-level attribution).
  - `libc.so.3`: **25.6%** (`282/1100` RUNNING samples). Symbolizing against the unstripped shipped MHI2Q `libc.so.3` (`BuildID: cc5d5af494623f643f644fc10150bb9f`, `sha256: 326ea29c1e0ee511fad22c323d321d2fd19e93210d0e9efd64299fc794e83a39`, accounting for `/proc/boot/libc.so.3`'s XIP IFS map offset `0xb3000`) reveals the true breakdown:
    - **`SyncCondvarSignal_r` (`0x3e488`, 202 samples / 18.4% total — `181` on `tid 1`, `20` on `tid 11`):** **Profiler artifact (`DCMD_PROC_TIDSTATUS` stale-PC shadow)!** `DCMD_PROC_TIDSTATUS` reads a running thread's last saved kernel-entry PC; once `simple_mtx` and `freedreno_fence` eliminated per-draw syscalls, `tid 1`'s saved PC remained at `0x3e488` (the return instruction after `SyncCondvarSignal_r`'s `svc 0x51`) across syscall-free userspace work until the next timer IRQ refreshed it. The real userspace CPU share of `libGLESv2.so.1` + `ppsspp_libretro.so` is correspondingly higher.
    - **`memcpy` (26 samples / 2.4% total — `23` on `tid 1`):** `19` of the `23` `tid 1` samples land on the single store instruction **`0x6806c: stmia r0!, {r4..fp}`**, directly reflecting CPU write stalls into Strongly-Ordered uncached GSL memory.
    - **`SyncMutexUnlock_r` (`1.6%`), `SyncMutexLock_r` (`0.9%`), `MsgSendnc` (`0.5%`), `memcmp` (`0.5%`), `SyncCondvarWait_r` (`0.4%`)**: ~4.8% actual syscall/sync overhead.
  - `retroarch`: **4.5%**.

---

## 4.5 QNX 6.5 / ARMv7 Krait Memory, `libc.so.3` & Synchronization Findings

Verified against the shipped MHI2Q `libc.so.3` disassembly (`BuildID: cc5d5af494623f643f644fc10150bb9f`), public QNX 6.5 ARMv7 ABI (`<arm/mmu.h>`, `<sys/mman.h>`, `<sys/neutrino.h>`), and `wipeout_after_fence.prof`:

1. **ARMv7 PTE Attributes (`PROT_NOCACHE` vs True Write-Combining `0x441`):**
   - `PROT_NOCACHE` clears the startup `mask_nc` (`TEX/C/B`) bits, producing **Strongly-Ordered** memory (`TEX=000, C=0, B=0`) — every CPU write stalls waiting for bus acknowledgement, explaining why 19/23 `tid 1` `memcpy` samples pile up on `0x6806c: stmia r0!`.
   - `SHMCTL_LAZYWRITE` (`0x0080`) sets only `ARM_PTE_B` (`TEX=000, C=0, B=1` = **Shared Device**), which faults on unaligned accesses and does not provide Normal write-combining.
   - `shm_ctl_special()` is one-shot per shm object (and `mprotect()` cannot override `SHMCTL_HAS_SPECIAL` PTE bits `0x5CD` = `S | TEX | C | B | XN`).
   - **Root userspace Write-Combining path (`euid == 0`):** For physically contiguous BOs (ringbuffers, dynamic VBOs, staging buffers), userspace can query `mem_offset64(va, NOFD, len, &paddr, &contig_len)` and create a **Normal Non-Cacheable / Write-Combining** (`TEX=001, C=0, B=0`, Shareable + XN = **`0x441`**) alias via `shm_open(SHM_ANON, O_RDWR, 0)` + `shm_ctl_special(fd, SHMCTL_PHYS, paddr, contig_len, 0x441)` + `mmap()` — requiring only a single userspace `dmb` before IB submit (zero `msync()` calls; never mix cached and WC aliases on the same physical pages).
   - Verify the live APQ8064 startup PTE template (`SYSPAGE_CPU_ENTRY(arm, cpu)->upte_rw` / `mask_nc`) on the unit before enabling.
2. **Shipped MHI2Q `libc.so.3` `memcpy` / `memset` Disassembly:**
   - **`memcpy` (`0x67ea0`, 1608 B):** Pure scalar `ldm`/`stmia` (32 B/iter with `pld [r1, #64/128/192]`), **zero NEON (`vld1`/`vst1`)**, and `< 16` bytes uses an unrolled byte-by-byte `ldrb`/`strb` jump table even for word-aligned copies.
   - **`memset` (`0x688c4`, 148 B):** Pure scalar 16 B/iter `stmia r3!, {r4, r5, r6, ip}`, zero NEON, zero `pld`, byte-by-byte `< 8` bytes.
   - **Opportunity:** NEON `vld1`/`vst1` 64-byte copies paired with WC (`0x441`) BOs maximize Krait's write-combining burst efficiency on dynamic VBO/ringbuffer/texture uploads.
3. **`msync(MS_CACHE_ONLY)` (`0x02000000`) & Sync/Timer Costs:**
   - `msync(MS_CACHE_ONLY)` flushes L1 + L2 via `syspage.cacheattr`, **but** takes an exclusive process address-space write lock, rounds to 4 KB pages, splits/coalesces map entries, and traps to kernel ring 0 — and passing `MS_INVALIDATE` (`0x4`) also flushes **I-cache** (`MS_SYNC` `0x2` alone touches D-cache only). Keep `msync` strictly out of per-draw paths; prefer WC (`0x441`) + `dmb` for CPU→GPU uploads.
   - `ClockCycles()` (`0x3e890`) executes `mov ip, #0xfe000000; svc 0x51` (kernel trap + MMIO timer read + shared global `last_cycles` cacheline write across cores) — avoid calling it in hot per-draw loops.
   - `_mux_smp_cmpxchg` (`0x34920`) & `_smp_xchg` (`0x34a34`) in MHI2Q `libc.so.3` use `ldrex`/`strex` (not legacy `swp`), but every uncontended `pthread_mutex_lock`/`unlock` still incurs a PLT call, GOT load of `__cpu_flags`, and CP15 `dmb` (`mcr 15, 0, r0, cr7, cr10, {5}` — 1× lock, 2× unlock), while contended mutexes serialize on the kernel lock.
   - `mem_barrier()` / `__cpu_membarrier()` on QNX ARM is a compiler-only `nop` — always emit explicit `dmb ish`/`dmb` for CPU/GPU and SMP ordering.
   - `ThreadCtl(_NTO_TCTL_RUNMASK)` is **not inherited** by child threads — use `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT` if pinning threads across Krait's 4 cores.

---

## 5. Prioritized Optimization Backlog (Next Passes)

1. **Deploy & Baseline (`71a18d29f`):** Deploy `build/qnx-freedreno/mesa-static/libGLESv2.so.1`, verify zero black flashing in WipEout Pure, record exact live MHI2Q `chip_id`, capture a fresh symbolized `ra_prof` trace on the heavy 32–33k draws/s scene, and run a 3-way GLES 2.0 vs GLES 3.0 (stock) vs GLES 3.0 (`UberShader*=False`) A/B test.
2. **PPSSPP CPU & Tiled-GPU Wins:**
   - Replace O(N) linear scan in `ShaderManagerGLES::ApplyFragmentShader()` with an O(1) hash map.
   - Wire `glInvalidateFramebuffer()` / `glDiscardFramebufferEXT()` for `DONT_CARE` attachments in `GLQueueRunner.cpp`.
   - Default ubershaders OFF on Freedreno A320 (`GLFeatures.cpp` `"freedreno"` detection) and cache `minLod`/`maxLod`/`lodBias` in `TextureCacheGLES::ApplySamplingParams()`.
3. **Mesa `fd3` Per-Draw CPU + GPU Wins (Guided by Android `V@127.0` RE):**
   - Invalidate `surf->depth_rsc` before `st_context_flush()` in `qnx_egl_swap.c:220` (both GLES 2.0 & 3.0).
   - Drop `fd_wfi()` on `FD_DIRTY_TEX` and `FD_DIRTY_VIEWPORT` (`fd3_emit.c`).
   - Drop per-draw `HLSQ_FLUSH` (`0x07`) — emit only on `SS_INDIRECT -> SS_DIRECT` transitions (matching Qualcomm).
   - Cache `ir3_cache_lookup()` result on `fd3_context` across draws with clean prog/rasterizer/UCP state (`fd3_draw.c`).
   - Emit only `max_level + 1` mip base addresses in `emit_textures()` instead of always padding to 14 (`fd3_emit.c`).
   - Stop rewriting constant `PC_VERTEX_REUSE_BLOCK_CNTL` per draw, and elide `VFD_INDEX_OFFSET` / `VFD_INSTANCEID_OFFSET` / `PC_RESTART_INDEX` / `PC_PRIM_VTX_CNTL` when unchanged (`fd3_draw.c`, `fd3_emit.c`).
   - Use range-based `UCHE_CACHE_INVALIDATE0/1` (`0x0ea0`/`0x0ea1`) after `fd3_buffer_upload()`.
4. **A320 Memory & Binning Architecture Wins (A/B Test on Car):**
   - Test `FD_MESA_DEBUG=ttile` (and fix `fd3_resource.c` `util_next_power_of_two(height)` bloat -> `align(h, 4)`).
   - Port `oxili_compute_surface_padding()` 2048-byte UCHE stride-aliasing padding for A320 textures & FBOs.
   - Wire FlexRender / bypass heuristics on A320 and skip binning-ring emission for known single-bin / bypass passes.
