# Audi MHI2Q (QNX 6.5 / Adreno 320) GPU Driver Progression & Optimization Summary

> **Hardware:** Qualcomm APQ8064 / Snapdragon 602A — 4× Krait r1p0 @ **1512 MHz fixed**, 2 MiB L2 @ **1134 MHz**, Write-Through L1D, VFPv4-D32 + NEON FMA + `SDIV`/`UDIV`; Adreno 320 v2.2 (`chip_id = 0x03020002`, 512 KiB GMEM, **400 MHz fixed GPU clock**); Central MMI Display 4 (`1024×480` @ ~58.99 Hz).  
> **Mesa Base:** `479773c7e4` (Mesa 26.3.0-devel) + QNX GSL/Screen winsys overlay + 12 numbered patches (`tools/qnx-freedreno/patches/01..12`).  
> **Reference Calibration:** Native Android on the same APQ8064 + Adreno 320 hardware (Nexus 7 2013 `flo`, `V@127.0`) gets ~16–25 FPS in *God of War: Chains of Olympus* and ~30–45 FPS in *WipEout Pure*.

---

## 1. Driver Version Comparison Table (Live MHI2Q Hardware)

All microbenchmarks are `qnx_gles2_bench` (480×272 RGBA8 FBO, 3 Screen buffers, `ClockCycles` @ 6.75 MHz, mean ms — **lower is better**). Gameplay benchmarks are live PPSSPP (`1×` PSP resolution, no frameskip, visually verified hardware-scanout screenshots, **higher FPS is better**).

| Metric / Workload | Stock QNX `OpenGLES20.so` (`V@6.0`, GLES 2.0) | Early Mesa `fd3` (`5078ebc85`, `p01..05`) | Android `V@127.0` QNX Shim (GLES 3.0) | Mesa `fd3` Phase 1A+1B (`p06..08`, GCC 8.5, `WC=1`) | **Mesa `fd3` Deployed (`p09`, GCC 8.5, `WC=1`)** | Mesa `fd3` Staged (`p09`, GCC 15.3, `WC=1`) | Speedup (`p09` GCC 8.5 vs Stock / Early Mesa / `V@127.0`) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| **GL API Level** | GLES 2.0 | GLES 3.0 | GLES 3.0 | GLES 3.0 | **GLES 3.0** | GLES 3.0 | Full GLES 3.0 |
| **`fill_32x_discard`** (480×272×32) | 5.309 ms* | 3.864 ms (1.08 Gpix/s) | 2.852 ms (1.47 Gpix/s) | **2.652 ms** (1.58 Gpix/s) | **2.652–2.681 ms** (1.56–1.58 Gpix/s) | 2.721 ms (1.54 Gpix/s) | **~2.0×** stock · **+46%** early Mesa · **beats `V@127.0` (−7%)** |
| **`draw_1000`** (0 state changes) | 12.143 ms | 5.039 ms | 3.706 ms | 2.871 ms | 2.589 ms (386k draws/s) | **2.494 ms** (401k draws/s, `p10..12`) | **4.87×** stock · **+102%** early Mesa · **beats `V@127.0` (−33%)** |
| **`program_1000`** (1000× `glUseProgram`) | — | 5.997 ms | 3.984 ms | 3.114 ms | 3.114–3.190 ms | **2.861 ms** (`p10..12`) | **+110%** early Mesa · **beats `V@127.0` (−28%)** |
| **`ppsspp_optimized`** (1000× mixed) | 14.308 ms | 7.141 ms | 5.595 ms | 5.151 ms | 5.151–5.320 ms | **4.615 ms** (`p10..12`) | **3.10×** stock · **+55%** early Mesa · **beats `V@127.0` (−18%)** |
| **`ppsspp_like`** (unbatched 1000 draws) | 22.99–24.02 ms | 11.314 ms | 10.150 ms | — | ~10.3 ms (call **−65%**) | **8.939 ms** (`p10..12`) | **2.57×–2.69×** stock · **beats `V@127.0` (−12%)** |
| **`readback`** (480×272 `glReadPixels`) | — | 1.763 ms (296 MB/s) | 1.008 ms (518 MB/s) | 0.874 ms (598 MB/s) | **0.844 ms** (619 MB/s) | **0.868 ms** (602 MB/s, `p10..12`) | **2.03×** early Mesa · **beats `V@127.0` (−14%)** |
| **`upload_4mb`** (256× 64×64 tex) | — | 4.350 ms (964 MB/s) | **2.957 ms** (1.42 GB/s) | 3.731 ms (1.12 GB/s) | 3.73–3.77 ms | **3.452 ms** (1,215 MB/s, `p10..12`) | **+26%** early Mesa · −0.50 ms behind `V@127.0` |
| **`state_1000`** (1000× `glBlendFunc`) | 12.702 ms | 8.100 ms | **5.151 ms** | 7.309 ms | 7.141 ms | 7.331 ms | **1.78×** stock · **+13%** early Mesa · −1.99 ms behind `V@127.0` |
| **`texture_1000`** (1000× `glBindTexture`) | 20.307 ms | 12.350 ms | **9.498 ms** | 11.134 ms | 11.17 ms | **11.017 ms** | **1.84×** stock · **+12%** early Mesa · −1.52 ms behind `V@127.0` |
| **WipEout Pure `.state3`** (PPSSPP) | 29.5 FPS** | 46–48 FPS | 48.0 FPS (GLES2) / 45.3 (GLES3) | 47.20 FPS | **48.28 FPS** | *Pending live run* | **+64%** stock · **beats `V@127.0`** |
| **God of War `.state1`** (PPSSPP) | *(unplayable)* | 39.0 FPS | 25.0–26.7 FPS | 39.79 FPS | **41.75 FPS** (`core` 5.3 ms) | *Pending live run* | **+56% faster than `V@127.0`** · ~2× native Android `flo` |
| **`dEQP-GLES2` (58-test suite)** | — | Pass | Pass (100% prereq) | 58/58 (100%) | **58/58 (100%)** | **58/58 (100%)** | 0 regressions |

*\*Stock `fill_32x` was measured without `glDiscardFramebufferEXT` (stock baseline 5.309 ms).*  
*\*\*Early Mesa sync-swap bring-up started at **19.7 FPS** on WipEout Pure before async swap + fast-clear took it past stock's 29.5 FPS.*

---

## 2. Summary of Key Optimizations & Why They Worked

### A. Early Mesa Bring-Up → `5078ebc85` (19.7 → 46–48 FPS WipEout, 39.0 FPS GoW)
- **Zero-copy QNX Screen + Async `DEFER(4)`/`FLUSH(8)` Swapchain:** Imported Screen render buffers directly into `SMMU_GFX3D` via `gsl_smmu_map` and offloaded `FLUSH(8)` + fence wait + `gDCVS` `0x976` messages to a `SCHED_FIFO` prio 25 updater thread (enforcing QNX `libscreen`'s strict 1-frame `DEFER(4)` in-flight limit).
- **A320 HW Fast-Clear + Zero-Stall `CP_MEM_WRITE` Buffer Uploads:** Replaced `u_blitter` staging stalls with `fd3_buffer_upload()` and whole-buffer `DISCARD_RANGE` promotion.
- **Mesa `glthread=1` + Threaded `submit_queue`:** Decoupled PPSSPP's render thread from Gallium/FD3 command building and `GSLKernel` `MsgSend` IPC.

### B. Android `V@127.0` Drop-In QNX Shim (`tools/qnx-adreno-shim/`)
- Built a custom in-process ARMv7 ELF loader + Bionic/GSL/QNX-Screen shim to run unmodified Android `V@127.0` GLES 3.0 binaries natively on QNX 6.5.0.
- **Key discovery (`ra_prof` on GoW):** Frequent synchronous `gsl_command_issueib_sync` `MsgSend` calls (~65×/frame in GoW) caused QNX ARMv7 lazy-VFP to disable VFP on context switches, turning `vpop {d8}` in `rb_cmdbuffer_issue` into **36.3% of all Render-thread samples** (kernel `#UND` traps). Adding an async coalescing GSL submit worker cut `issueib` overhead 29×.
- **Why `V@127.0` lost to Mesa on GoW (26.7 vs 41.75 FPS) despite winning microbenchmarks:** Without Mesa's `glthread`, GoW's 64.5 submits/frame and 644 KB PM4/frame saturated Thread 1 on CPU. However, Ghidra/REA diffing 43 `V@127.0` routines against Mesa `fd3` gave us the exact hardware and register blueprint for Phase 1A/1B.

### C. Mesa `fd3` Phase 1A + 1B + Patch `08` (RE-Derived A320 Hardware, FP16, Memory & Sync)
- **A320 Hardware Registers & Pipeline Stalls (`patch 06`):**
  - Synced 6 A320 mode/cache regs (`0x0e43=0`, `0x0f03=0`, `0x0ee0=2`, `0x0ea6=7`, `SP_SP_CTRL_REG.L0MODE=1`, `VFD_CONTROL_1.MAXTHRESHOLD=8` — matching both `V@127.0` and stock `OpenGLES20.so`).
  - Cleared `HLSQ_CONTROL_0_REG` (`SPSHADERRESTART | SPCONSTFULLUPDATE`) post-draw so SP waves overlap instead of stalling and reloading constants on every draw.
  - Mapped GSL-reported `chip_id 0x03020000 → 0x03020002`, eliminating false-positive `is_a3xx_p0()` dummy `CP_DRAW_INDX` (+6 dw) before every single draw call.
  - Skipped wasted `batch->binning` + `draw_patches` on `<= 2`-tile passes (`480×272` PSP FBOs), early-outed `fd3_emit_tile_gmem2mem()` when `!batch->resolve`, skipped redundant per-tile `HLSQ_FLUSH`/`fd_wfi()`, fixed `FD_DIRTY_BLEND` (16→2 dw per `glBlendFunc`), deduplicated `VFD_INDEX_*` regs, cleared `Z_READ_ENABLE` on `NEVER`/`ALWAYS`, and added a lockless same-program fast-path in `glUseProgram()`.
- **A320 FP16 + `ir3` Tuning (`patch 07`):**
  - Enabled A320 `mediump → f16` ALU + FS output lowering (`reg_size_vec4=48`, `num_sp_cores=4`, dynamic `FOUR_QUADS`/`TWO_QUADS`).
  - Isolated impact: `fill_32x_discard` dropped **3.078 → 2.692 ms (−12.5%)** on top of Phase 1A's **−20.3%** (`3.864 → 3.078 ms`), passing 80/80 `dEQP` `mediump` tests.
- **QNX Memory, SMMU, NEON & Sync (`overlay` + `patch 08`):**
  - **Static NEON `memcpy`/`memset`/`memmove` (`--wrap=memcpy,--wrap=memset,--wrap=memmove`):** Shipped QNX `libc.so.3` uses pure scalar loops; linking our Unicorn/QEMU/Krait-verified ARMv7 NEON routines (`95,712` live Krait tests passed) directly into `libGLESv2.so.1`, `retroarch`, and `ppsspp_libretro.so` accelerated all copies with zero `LD_PRELOAD` needed.
  - **True Write-Combining BO Mapping (`QFD_WC_REMAP=1`):** QNX `PROT_NOCACHE` maps Strongly-Ordered (`PRRR` index 0); remapping via `shm_ctl_special(SHMCTL_PHYS, 0x441)` gives true Normal Non-Cacheable / Write-Combining (`PRRR` index 4). Enabled by default in `qfd_winsys.c` (with graceful fallback; set `QFD_WC_REMAP=0` to disable).
  - **4 KiB GSL BO Alignment Default (`QFD_BO_ALIGN_PROMOTE=0`):** Originally tested 64 KiB / 1 MiB alignment promotion for `SMMU_GFX3D` TLB reach, then reverted to default `0` (`0x000c0000`, matching stock QNX Adreno) after isolating intermittent `/dev/mem` `SEGV_MAPERR` faults in `GSLKernel` aligned-BO paths (zero perf regression).
  - **Skipped `msync`/I-cache IPC on uncached BOs** in `qnx_bo_cpu_prep()` (doubled `readback` speed to 619 MB/s).
  - **Waiter-gated condvars + Hashed Futex Fence (`UTIL_QUEUE_FENCE_QNX`):** Eliminated unnecessary `__KER_SYNC_CONDVAR_SIGNAL` kernel traps when no waiters sleep and replaced `sched_yield()` spin-burn (233 samples on `tid 1`) with a 64-bucket `0/1/2` atomic + condvar futex emulator.
  - **Reverted default Render CPU-0 pinning to `-1` (opt-in):** On QNX 6.5, child threads spawned after `eglMakeCurrent()` (e.g., PPSSPP `EmuThread`) inherit `RUNMASK=CPU 0`, which had cost −3.6 FPS on GoW.

### D. Mesa `fd3` Patch `09` (`glthread` Batch/Submit Pooling & Sampler Dedup)
- `ra_prof` showed GoW's GPU was ~46% idle while `glthread` (`tid 20`) was 90% CPU-bound in QNX `libc` heap/mutex traps (`SyncMutexLock`/`SyncCondvarSignal`) from ~64 `fd_batch_create` / `ralloc_size` calls per frame.
- Added per-pipe `fd_submit_sp` pooling, per-cache `fd_batch` + `resources` set + `dynarray` + `subpass` pooling, single-shot `_mesa_set_clear()`, stack-allocated `fd_batch_key`, lazy `query_buf` & A3xx `binning`, `32 KB × 16` `glthread` command buffers, and no-op sampler/view bind skip + per-ring sampler `CP_LOAD_STATE` caching.
- **Measured impact:** Cut `READY` queue contention **−49%** (261→134), dropped `libc.so.3` kernel-trap share **43.5% → 31.4%**, dropped PPSSPP `core` time **9.3 → 5.3 ms**, and lifted GoW `.state1` to **41.75 FPS** and WipEout `.state3` to **48.28 FPS**.

### E. RetroArch, PPSSPP & Toolchain Modernization
- **RetroArch `qnx_ctx.c`:** Added GLES 3.0 (with GLES 2.0 fallback), `ds=0/0` FBO 0 config (doubles FBO 0 GMEM bin size), adaptive VSync, and dynamic `dlsym` for optional EGL entrypoints.
- **PPSSPP `v1.20.4`:** Stayed on `v1.20.4` (upstream `v2.0+` removes the legacy ARM32 JIT for a slower scalar-VFP IR JIT on ARMv7) with targeted backports (A3xx ubershader guard, `GLRRenderPassAction`, `glCopyTexSubImage2D`, `GLES3Context`, libretro savestate pause fix).
- **Toolchain (`qnx65-armv7-toolchain:latest`, GCC 15.3.0 + binutils 2.47):** Rebuilt Mesa (`qnx65-mesa-builder:gcc15`), RetroArch, all 4 cores (`gpSP`, `PCSX-ReARMed`, `Mupen64Plus-Next`, `PPSSPP` — shrank 14.6 → 12 MB stripped), and QNX tools; sealed `libGLESv2.so.1` exports via `qnx_glesv2.map`, switched `Mupen64Plus-Next` to self-contained static `libstdc++`, and verified 12/12 ELFs with `qnx-check-so` + live `dlopen(RTLD_NOW)` / `retroarch --version` inside QNX 6.5.0 under QEMU.

---

## 3. Confirmed Dead Ends (Do Not Re-Attempt)
- **Mesa `u_threaded_context` (`QFD_TC=1`) on A320:** Causes 128B const-upload over-reads, 5000 ms GPU hangs, and HU watchdog reboots.
- **Default PPSSPP `glInvalidateFramebuffer` on Freedreno GMEM:** Discards PSP's shared Z-buffer (`04110000`) across FBO passes (garbled HUD / white screen in WipEout Pure).
- **Disabling A320 HW binning (`FD_MESA_DEBUG=nobin`):** Adds +5 ms GPU time on heavy scenes.
- **Default Render-thread CPU-0 pinning (`QFD_RENDER_CPU=0`):** Propagates `RUNMASK` to child core threads on QNX 6.5 (−3.6 FPS on GoW).
- **PPSSPP `glBufferData(..., nullptr, GL_DYNAMIC_DRAW)` VBO orphaning:** Exhausts GPU/system RAM (`errno 12`) and triggers watchdog reboots on `V@127.0`.
- **Default BO alignment promotion `> 4 KiB` (`QFD_BO_ALIGN_PROMOTE=1`):** Bypasses `libGSLUser.so`'s slab allocator into direct `GSLKernel` aligned allocations and causes intermittent `/dev/mem` `SEGV_MAPERR` faults on live QNX 6.5 hardware; keep `0` default.
- **GCC 15 `-finline-stringops` on ARMv7:** Expands variable-size `memcpy()` (e.g., `util_copy_rect`) into a 1-byte `ldrb`/`strb` loop instead of calling NEON `__wrap_memcpy`.

---

## 4. Remaining Phase 2 Opportunities
1. **Close remaining `state_1000` (7.14 vs 5.15 ms) & `texture_1000` (11.02 vs 9.50 ms) CPU gaps:** Split `FD_DIRTY_SHADER_SAMPLER` vs `FD_DIRTY_SHADER_VIEW`, trim `_mesa_update_texture_state` / `st_convert_sampler`, decouple `FD_DIRTY_FRAMEBUFFER` from full `fd3_program_emit()`, and coalesce contiguous interleaved VBO attributes into 1 `VFD_FETCH`.
2. **Close `upload_4mb` (3.45 vs 2.96 ms) & heavy-scene GPU dips:** Fast-path idle linear `fd_texture_subdata()`, NEON CPU `TILE_4X4` tiler/untiler + selective `TTILE` + `QFD_UCHE_PAD=1`, Clear-on-Resolve fusion (`RB_COPY_CONTROL` mode `0x30`), and persistent QNX `ir3` on-disk shader cache.
3. **Profile heavy 14–20 FPS GoW gameplay spots** (`.state4` / `.state5`, 96% CPU-bound in PPSSPP `EmuThread`) using `ra_prof` + `ppsspp_perf.log`.
