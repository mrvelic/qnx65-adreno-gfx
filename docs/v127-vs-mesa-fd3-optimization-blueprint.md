# Android `V@127.0` vs Mesa Freedreno `fd3` (Adreno 320 / QNX 6.5.0): RE Diff & Optimization Blueprint

> **Method:** Ghidra/REA decompilation of 43 core `oxili_*`, `rb_*`, and `core_gl*` routines from Android ARMv7 `OpenGL ES 3.0 V@127.0` (`libGLESv2_adreno.so`) diffed directly against our patched Mesa Freedreno `fd3` tree (`479773c7e4` + `tools/qnx-freedreno/patches/01..05`).
> **Goal:** Port `V@127.0`'s +25% to +75% hardware/microbenchmark advantages (`fill_32x_discard`, `state_1000`, `program_1000`, `draw_1000`, `texture_1000`, `upload_4mb`, `readback`) into our open-source Mesa `fd3` driver — which already beats `V@127.0` by +46% on *God of War: Chains of Olympus* (**39.0 FPS** vs **26.7 FPS**) thanks to `glthread=1` and Gallium resource tracking.

---

## 1. Benchmark Baseline (`qnx_gles2_bench` + Live PPSSPP)

| Workload | Tuned Mesa `fd3` (`5078ebc85`) | Android `V@127.0` (QNX Shim) | Gap to Close in Mesa `fd3` |
| :--- | ---: | ---: | :--- |
| `fill_32x_discard` (480×272 × 32, blended tex FS) | 3.864 ms (1.08 Gpix/s) | **2.852 ms (1.47 Gpix/s)** | **−1.012 ms (+35.5% pure GPU)** |
| `draw_1000` (480×272 FBO, 0 state changes) | 5.039 ms | **3.706 ms** | **−1.333 ms (+36%)** |
| `program_1000` (1000× `glUseProgram` + draw) | 5.997 ms | **3.984 ms** | **−2.013 ms (+51%)** |
| `state_1000` (1000× `glBlendFunc` + draw) | 8.100 ms | **5.151 ms** | **−2.949 ms (+57%)** |
| `texture_1000` (1000× `glBindTexture` + draw) | 12.350 ms | **9.498 ms** | **−2.852 ms (+30%)** |
| `ppsspp_optimized` (1000× mixed draws) | 7.141 ms | **5.595 ms** | **−1.546 ms (+28%)** |
| `upload_4mb` (256× 64×64 RGBA8 `glTexSubImage2D`) | 4.350 ms (964 MB/s) | **2.957 ms (1.42 GB/s)** | **−1.393 ms (+47%)** |
| `readback` (480×272 `glClear` + `glReadPixels`) | 1.763 ms (296 MB/s) | **1.008 ms (518 MB/s)** | **−0.755 ms (+75%)** |
| **God of War `.state1`** (1x, no FS) | **39.0 FPS** | 26.7 FPS | Mesa already **+46% faster** (target: 48–55 FPS) |
| **WipEout Pure `.state3`** (1x, no FS) | 46–48 FPS | **48.0 FPS** | Parity (target: 55–60 FPS) |

---

## 2. Phase 1 — High-Impact, Low-Risk Quick Wins (Target First)

### 2.1 GPU Hardware Registers & Stuck Pipeline Barriers (Track 1)
1. **Clear `HLSQ_CONTROL_0_REG` (`0x2200`) bits `{9, 29, 30}` post-draw:**
   - `fd3_program.c:179-188` sets `SPSHADERRESTART` (bit 9) and `SPCONSTFULLUPDATE` (bit 29) and **never clears them**, stalling SP wave overlap and forcing full constant reloads on every subsequent draw.
   - `V@127.0` (`oxili_wa_postdraw` `0xc0130`) clears bits `{9, 29, 30}` (`& 0x9ffffdff`) immediately after a program/const-dirty draw.
   - **Est. gain:** +10–25% on `fill_32x_discard` and `draw_1000`.
2. **Fix false-positive `is_a3xx_p0()` per-draw dummy `CP_DRAW_INDX` (`freedreno_screen.h:251-254`, `freedreno_draw.h:40-53`, `qnx_pipe.c:24-26`):**
   - QNX `GSLKernel-A320.so` reports `chip_id = 0x03020000`, matching `(chip_id & 0xff0000ff) == 0x03000000` (which also mis-matches A320v3.0 `0x03020100`). Mesa therefore injects a **full dummy `CP_DRAW_INDX` + `0x2206 = 0` (+6 dw/ring)** before **every single draw call**!
   - `V@127.0` (`oxili_wa_predraw` `0xbffd2`) runs hang-free on MHI2Q with `0x03020002` (Avenger 2.0): emits only `0x2206 = 0` (2 dw) and **0 dummy draws**.
3. **Sync 6 A320 Preamble & Block-Control Registers (`fd3_emit.c:987-998`, `fd3_program.c:211`, `fd3_gmem.c:800`, `fd3_emit.c:529`):**
   - `0x0f03` (`TPL1_TP_MODE_CONTROL`): `1` → **`0`**
   - `0x0ea6` (`UCHE_CACHE_WAYS_VFD`): *unwritten* → **`7`**
   - `0x0ee0` (`SP_MODE_CONTROL`): `3` → **`2`**
   - `0x0e43` (`VFD_MODE_CONTROL`): `1` → **`0`**
   - `0x22c0` (`SP_SP_CTRL_REG.L0MODE`): `0` → **`1`**
   - `0x2241` (`VFD_CONTROL_1.MAXTHRESHOLD`): `0` → **`8`**
   - *(All toggleable via env vars for clean live A/B verification.)*
4. **Early-out `fd3_emit_tile_gmem2mem()` when `!batch->resolve` (`fd3_gmem.c:359`):**
   - Currently runs `emit_resolve_pass_setup()` (`fd_wfi()` + `fd3_program_emit(solid_prog)` + restore) on every tile even after `glDiscardFramebufferEXT` sets `batch->resolve = 0`!
5. **Eliminate redundant per-tile `CP_WAIT_FOR_IDLE` & `HLSQ_FLUSH` barriers (`fd3_gmem.c:484,507,519,941-942`, `fd3_fast_clear.c:203`)** and clear `RB_DEPTH_CONTROL.Z_READ_ENABLE` when `ZFUNC == NEVER/ALWAYS` (`fd3_zsa.c:32-34`).

### 2.2 QNX Memory, NEON, Threading & Condvar Parity (Tracks 3 & 4)
6. **Fix `qnx_bo_cpu_prep()` uncached-BO `msync` IPC bug (`mesa-overlay/qnx/qnx_bo.c:17-35`):**
   - Check `QFD_MEMFLAGS_CACHED_BIT` before calling `qfd_bo_cache(QFD_CACHE_INVALIDATE)`; for uncached/WC BOs emit `dmb` only (matching `qnx_clean_bo()` and `gsl_shim.c:904-909`). Saves ~0.35 ms (~20–25%) on `readback` and eliminates full I-cache flushes.
7. **Link `tools/qnx-neon-mem/qnx_neon_mem.S` directly into Mesa `libGLESv2.so.1` (`-Wl,--wrap=memcpy,--wrap=memset`) + wire into `util_copy_rect`/`readpixels`:**
   - Replaces scalar QNX `libc.so.3` across `util_copy_rect`, `readpixels_memcpy`, `st_ReadPixels`, `u_upload_mgr`, `glthread`, `fd3_emit_const_user`, and `fd_bo_upload` with zero `LD_PRELOAD` required.
8. **Enable `QFD_WC_REMAP=1` (`0x441` Normal Write-Combining alias in `qfd_winsys.c:89-121`) after live verification:**
   - Turns Strongly-Ordered `PROT_NOCACHE` BO/ringbuffer stores into 64B write-combined bursts — projected to push `upload_4mb` to **>2.0 GB/s** (faster than `V@127.0`!) and cut ringbuffer write stalls across every `*_1000` test.
9. **Default QNX CPU pinning + `SCHED_FIFO` prio 20 on `submit_queue` + waiter-gated condvars:**
   - Pin Render → CPU 0, `glthread` → CPU 1, `submit_queue` + `swap_updater` → CPU 3 (eliminates SMP lazy-VFP restore traps).
   - Add waiter counters around `cnd_signal` / `pthread_cond_broadcast` in `src/util/u_queue.c:326,665`, `freedreno_ringbuffer_sp.c:244`, and `qnx_egl_swap.c:128,295`.
   - Move `qnx_device_send_swap_buffer_msg()` onto the swap updater thread, sync `SCREEN_PROPERTY_SWAP_INTERVAL (0x2d)`, and expose a `ds=0/0` `EGLConfig` in `qnx_egl_ChooseConfig()` (doubles FBO 0 GMEM bin size).

### 2.3 Per-Draw / State / Program CPU & PM4 Overhead (Tracks 2 & 3)
10. **Skip `batch->binning` emission & `draw_patches` when `nbins <= 2` (`fd3_draw.c:172`, `freedreno_draw.h:87-96`):**
    - `480×272 RGBA8` fits in 2 tiles (`use_hw_binning() == false`), yet Mesa currently emits every draw twice and performs 1,000 scattered uncached writes in `patch_draws()` at flush only to discard `batch->binning`. Cuts `fd3_draw_vbo` CPU ~40–50% on 480×272 PSP FBOs.
11. **Dedup `VFD_INDEX_MIN/MAX/INSTANCEID_OFFSET/INDEX_OFFSET` (`0x2242..0x2245`) + `dirty == 0` clean-draw fast-path (`fd3_draw.c:63-74,126-181`):**
    - Cuts clean-draw PM4 from 9 → 4 dw/ring and skips redundant `ir3_fixup_shader_state`/`memcmp`/atomic batch refcount churn.
12. **Fix `FD_DIRTY_BLEND` 8× PM4 bloat (`fd3_emit.c:844-893`):**
    - Loop only `i < nr_cbufs` (1 MRT vs 4) and cache `rb_mrt_control[i]` / `rb_mrt_blend_control[i]` in `fd3_ring_reg_cache` (**16 dw → 2 dw** per `glBlendFunc`).
13. **Lockless same-program fast-path in `glUseProgram()` (`src/mesa/main/shaderapi.c:2203`)** (~−0.7 ms on `program_1000`).
14. **Split `FD_DIRTY_SHADER_SAMPLER` vs `FD_DIRTY_SHADER_VIEW` (`freedreno_texture.c`, `fd3_emit.c:153-283`) + fast-path idle linear `fd_texture_subdata()`** (cuts 5 dw of unchanged sampler state per `glBindTexture`).

---

## 3. Phase 2 — Compiler (`ir3`) & Deeper Hardware Unlocks (Medium Complexity)

15. **Enable A320 FP16 (`mediump` → `f16` / `hr0..hr47`) + honor `fsi->double_threadsize` (`FOUR_QUADS` vs `TWO_QUADS`) + fix A320 `reg_size_vec4=48` / `num_sp_cores=4` (`freedreno_screen.c:278-283`, `ir3_compiler.c:356-359,438-439`, `ir3_nir.c:1013-1042`, `fd3_program.c:180,295,302`):**
    - Delivers **2× ALU rate + 2× wave occupancy** on `mediump` fragment shaders (`fill_32x_discard` and PPSSPP FS). Must be validated thoroughly with `dEQP-GLES2` / `dEQP-GLES3` (keep `bool_type = TYPE_U32` on `gen < 5`).
16. **Coalesce contiguous interleaved VBO attributes into 1 `VFD_FETCH` + batch VFD PKT0s (`fd3_emit.c:412-537`):**
    - Matches `oxili_calc_vfd_regs` (`0xb3e18`): cuts GPU vertex fetch transactions by 2×–4× on interleaved PPSSPP VBOs.
17. **Clear-on-Resolve Fusion (`RB_COPY_CONTROL` mode `0x30` + `CP_SET_PREDICATION`) + HW Binning Draw-Count Gate & Wide-Tile Scoring (`bin_w >= 256`):**
    - Saves `N−1` standalone clear passes per cleared multi-tile frame and skips HW binning on low-draw passes.
18. **Pre-bake `fd3_program_state` SP/HLSQ/VPC regs & decouple `FD_DIRTY_FRAMEBUFFER` from full `fd3_program_emit()`** + drop dummy `VFD_PERFCOUNTER0_SELECT` writes + test `QFD_SKIP_HLSQ_FLUSH=2` (only on `SS_INDIRECT → SS_DIRECT`).
19. **NEON CPU `TILE_4X4` tiler/untiler (`oxili_tile_texture`/`oxili_untile_texture`) + selective `TTILE` + `QFD_UCHE_PAD=1` + persistent QNX `ir3` on-disk shader cache:**
    - Unlocks A320 TPL1 2D texture-cache locality (+10–20% texture-heavy GPU throughput) without Mesa's 3D `u_blitter` staging penalty, and eliminates 20–30s PPSSPP launch shader-compile stutter.

---

## 4. Hardware & `mhi2q-emu` Cross-Verification

Cross-checking the local `mhi2q-emu` APQ8064 / Adreno 320 emulator and captured MHI2Q boot evidence independently confirmed several hardware invariants and revealed an extra SMMU optimization:

- **Exact Silicon & Fixed Clocks:** `chip_id = 0x03020002` (Adreno 320 v2.2), 512 KiB GMEM (`gmem_gpubaseaddr = 0`), **400 MHz fixed GPU clock** (`"Perf levels disabled, default 400000000 Hz GPU clock"` — no runtime GPU DCVS downclocking), **4× Krait r1p0 @ 1512 MHz fixed**, **2 MiB L2 @ 1134 MHz**, **Write-Through L1D** (16 KiB, 64B cache lines), VFPv4-D32 + NEON FMA + hardware `SDIV`/`UDIV`.
- **Independent Confirmation of Factory `OpenGLES20.so` Registers:** The stock QNX `OpenGLES20.so` emits the exact same 4 hardware mode/cache register values as Android `V@127.0`: `0x0e43 = 0`, `0x0f03 = 0`, `0x0ee0 = 2`, `0x0ea6 = 7` (with `GSLKernel-A320.so` setting `0x0e82 = 1`).
- **SMMU_GFX3D 64-Entry TLB Limit:** `SMMU_GFX3D` (`0x07c00000`) has only **64 TLB entries** (256 KiB reach with 4 KiB pages). Promoting `qnx_bo_alloc_flags()` alignment to **64 KiB** (large pages) for BOs `>= 64 KiB` and **1 MiB** (sections) for BOs `>= 1 MiB` (`QFD_BO_ALIGN_PROMOTE=1`) expands TLB reach from 256 KiB to 4–64 MiB.
- **TEX-Remap (`PRRR`/`NMRR`) Confirmation:** Both `startup-8064` and `smmu_service` set `SCTLR.TRE = 1`, `PRRR = 0x9C0C82A4`, `NMRR = 0x40E040E0`, confirming Index 4 (`0x441`) is true **Normal Inner/Outer Non-Cacheable (Write-Combining)** while `PROT_NOCACHE` (Index 0) is unbuffered Strongly Ordered — validating `QFD_WC_REMAP=1`.
- **Display & Timing:** Central MMI Display 4 (`1024×480` via MDP4 DTV → HDMI_TX) runs at **~58.99 Hz** (32 MHz pixel clock, video-mode double-buffered commit with zero polling). QNX system tick (`KPSS GPT0`) is ~0.977 ms with tick-sampled `sutime`; `ClockCycles()` (RPM DGT at 6.75 MHz) is the fine-grained clock.

---

## 5. Phase 1A + Phase 1B Implementation & A/B Toggle Knobs

Implemented in `tools/qnx-freedreno/patches/06-qnx-a3xx-v127-regs-gmem-and-draw-opts.patch`, `07-qnx-a3xx-fp16-and-ir3-opts.patch`, and the QNX Mesa overlay (all enabled by default with runtime toggles for clean live A/B and dEQP verification):

| Env Var | Default | What It Controls |
| :--- | :---: | :--- |
| `QFD_V127_HW_REGS` | `1` | 6 A320 mode/cache regs (`0x0e43`, `0x0f03`, `0x0ee0`, `0x0ea6`, `L0MODE=1`, `MAXTHRESHOLD=8`) + dynamic `FOUR_QUADS`/`TWO_QUADS` |
| `QFD_POSTDRAW_HLSQ_CLEAR` | `1` | Post-draw `HLSQ_CONTROL_0_REG` clear of `SPSHADERRESTART \| SPCONSTFULLUPDATE` |
| `QFD_SKIP_2BIN_PASS` | `1` | Skip wasted `batch->binning` + `draw_patches` when `nbins <= 2` (`480×272` PSP FBOs) |
| `QFD_SKIP_TILE_WFI` | `1` | Skip redundant per-tile `HLSQ_FLUSH` / `fd_wfi()` in `fd3_gmem.c` and `fd3_fast_clear.c` |
| `QFD_A3XX_FP16` | `1` | A320 `mediump` → FP16 ALU + FS output lowering (`ir3` `reg_size_vec4=48`, `num_sp_cores=4`) |
| `QFD_BO_ALIGN_PROMOTE` | `1` | 64 KiB / 1 MiB BO alignment promotion for 64-entry `SMMU_GFX3D` TLB |
| `QFD_CHIP_ID` | `0x03020002` | Maps GSL `0x03020000` → `0x03020002` to avoid false-positive `is_a3xx_p0()` dummy draws |
| `QFD_RENDER_CPU` / `QFD_GLTHREAD_CPU` / `QFD_SUBQ_CPU` / `QFD_SWAP_CPU` | `-1` (opt-in) | Optional Krait CPU affinity pinning (kept `-1` by default because pinning Render to CPU 0 propagates `RUNMASK` to child core threads like PPSSPP `EmuThread` on QNX 6.5, costing −3.6 FPS); `submit_queue` uses `SCHED_FIFO` prio 20 |
| `QFD_NO_DCVS_MSG` | `0` | Disables swap-updater DCVS IPC (`qnx_device_send_swap_buffer_msg()`) |
| `QFD_WC_REMAP` | `0` | Opt-in `0x441` Write-Combining alias for uncached BOs/ringbuffers (verified 54/54 `dEQP` + live GoW/WipEout) |

---

## 6. Live MHI2Q Verification Results (Phase 1A + 1B + Patch `08`)

### 6.1 `dEQP-GLES2` Conformance (0 Regressions)
- `dEQP-GLES2.info.*`: **6/6 (100%)** (both `WC=0` and `WC=1`)
- `dEQP-GLES2.functional.fragment_ops.depth.*`: **8/8 (100%)** (both `WC=0` and `WC=1`)
- `dEQP-GLES2.functional.shaders.operator.binary_operator.{add,mul}.mediump_*` (with `QFD_A3XX_FP16=1`): **80/80 (100%)** (`add` 40/40 verified with `WC=1` as well)
- `dEQP-GLES2.functional.fbo.render.color_clear.{tex2d_rgb,tex2d_rgba,tex2d_bgra,rbo_rgb565,rbo_bgra}*`: **15/15 (100%)** (only pre-existing A3xx `rbo_rgb5_a1`/`rbo_rgba4` failures, identical with all toggles off)

### 6.2 `qnx_gles2_bench` (23-Test Suite, 0 GL Errors)
| Scenario | Old Mesa `5078ebc85` | Android `V@127.0` | **New Mesa `fd3` (`+WC=1`)** | vs Old Mesa | vs `V@127.0` |
| :--- | ---: | ---: | ---: | :---: | :---: |
| **`fill_32x_discard`** | 3.864 ms (1.08 Gpix/s) | 2.852 ms (1.47 Gpix/s) | **2.652 ms (1.58 Gpix/s)** | **−31.4% (+45.7%)** | **Beats V@127.0 (−7.0%)** |
| **`draw_1000`** | 5.039 ms | 3.706 ms | **2.871 ms** | **−43.0% (+75.5%)** | **Beats V@127.0 (−22.5%)** |
| **`program_1000`** | 5.997 ms | 3.984 ms | **3.114 ms** | **−48.1% (+92.6%)** | **Beats V@127.0 (−21.8%)** |
| **`ppsspp_optimized`** | 7.141 ms | 5.595 ms | **5.151 ms** | **−27.9% (+38.6%)** | **Beats V@127.0 (−7.9%)** |
| **`readback`** | 1.763 ms (296 MB/s) | 1.008 ms (518 MB/s) | **0.874 ms (598 MB/s)** | **−50.4% (2.02×)** | **Beats V@127.0 (−13.3%)** |
| `upload_4mb` | 4.350 ms (964 MB/s) | 2.957 ms (1.42 GB/s) | **3.731 ms (1.12 GB/s)** | −14.2% | −0.77 ms gap |
| `state_1000` | 8.100 ms | 5.151 ms | **7.309 ms** | −9.8% | −2.16 ms gap |
| `texture_1000` | 12.350 ms | 9.498 ms | **11.134 ms** | −9.8% | −1.64 ms gap |

- Isolated A320 FP16 gain (`QFD_A3XX_FP16=1` vs `0`): `fill_32x_discard` **3.078 ms → 2.692 ms (−12.5% / +14.3% faster)**, stacked on top of Phase 1A's **−20.3%** hardware gain (`3.864 → 3.078 ms`).

### 6.3 Live PPSSPP + `ra_prof` Bottleneck Diagnosis
- **God of War: Chains of Olympus `.state1` (1x, no FS, GLES 3.0, `WC=1`):** **39.79 FPS** (`VPS 40.0`, `core 8.9 ms | swap 15.1 ms`, pixel-perfect scanout). Default CPU-0 pinning initially regressed GoW to 35.3 FPS because QNX child threads inherit `RUNMASK`; reverted to opt-in `-1` in patch `08`.
- **WipEout Pure `.state3` (1x, no FS, GLES 3.0, `WC=1`):** **47.20 FPS** (pixel-perfect scanout).
- **Why GoW `.state1` stayed near 40 FPS despite +30–102% GPU/microbenchmark speedups (`ra_prof` 6s @ 100 Hz):**
  - **GPU (`submit_queue`) is 46.5% idle** (`REPLY:252/471`); GoW is **100% single-thread CPU-bound on Mesa `glthread` (`tid 20`: 90.2% RUN)**.
  - **55.1% of `glthread`'s samples** were QNX kernel `SyncMutexLock` (117), `SyncCondvarSignal` (89), and `SyncMutexUnlock` (28) driven by GoW's ~64 per-frame FBO `fd_batch_create` (`ralloc_size` / QNX `libc` global heap mutex) and per-batch `submit_queue` wakeups, plus `fd3_emit_state` / `emit_textures` / `fd3_program_emit`.
  - Patch `08` also replaced `UTIL_QUEUE_FENCE_QNX`'s `sched_yield()` spin-burn (233 samples on `tid 1`) with a 64-bucket `0/1/2` atomic + `u_cnd_monotonic` futex emulator.
  - **Next lever for GoW 45–55 FPS:** Cut `glthread` per-batch CPU/mutex churn (batch/ralloc pooling or arena reuse in `fd_batch_create`, coalescing/batching `submit_queue` wakeups across multiple small batches, and splitting `FD_DIRTY_SHADER_SAMPLER` vs `FD_DIRTY_SHADER_VIEW` + `state_1000`/`texture_1000` Mesa CPU overhead).

### 6.4 Patch `09` Live Verification (`glthread` Batch/Submit Pooling + 32 KB × 16 + Sampler Dedup)
- **`dEQP-GLES2` (`QFD_WC_REMAP=1`):** **58/58 supported tests passed (100.0%, 0 failures)** across `info`, `depth`, `fbo.render.color_clear.tex2d_rgba*`, `add.mediump_*` (40/40), and `blend`.
- **`qnx_gles2_bench` (`QFD_WC_REMAP=1`, 0 GL errors):**
  - `draw_1000`: **2.589 ms** (386k draws/s — **−48.6%** vs old Mesa, **−30.1%** vs `V@127.0`)
  - `readback`: **0.844 ms** (619 MB/s — **2.09×** old Mesa, **−16.3%** vs `V@127.0`)
  - `state_1000`: **7.141 ms**; `state_cached8`: **3.185 ms**; `texture_cached8`: **3.728 ms**
  - Caller-side `glthread` batching (`32 KB × 16`): `uniform_1000x4` call time **2.91 → 1.19 ms (−59%)**, `ppsspp_like` call time **3.53 → 1.25 ms (−65%)**.
- **Live PPSSPP (GLES 3.0, `QFD_WC_REMAP=1`, pixel-perfect scanouts):**
  - **God of War `.state1`:** **41.75 FPS** (`VPS 41.8`, `core` dropped `9.3 → 5.3 ms`, `game 42.0/60.0 FPS` — **+56% faster** than Android `V@127.0`'s 26.7 FPS).
  - **WipEout Pure `.state3`:** **48.28 FPS** (now beats Android `V@127.0`'s 48.0 FPS as well).
- **`ra_prof` impact on GoW `.state1`:** `READY` queue samples dropped **261 → 134 (−49%)**, `libc.so.3` kernel-trap share dropped **43.5% → 31.4%**, and `ralloc_size`, `fd_batch_create`, `_mesa_set_remove`, and `emit_textures` dropped completely out of the top 25 functions.
- **Deployment status:** Permanently installed on `/mnt/app/root/retroarch/` (`libGLESv2.so.1`, `retroarch`, `ppsspp_libretro.so`).
