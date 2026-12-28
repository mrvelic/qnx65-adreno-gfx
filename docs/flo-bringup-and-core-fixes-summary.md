# `flo-wifi` Bring-Up, Profiling, Mesa/PPSSPP Optimizations & Multi-Core Fixes

Comprehensive record of engineering work, live hardware measurements, bug fixes, and tooling completed on branch `feat/qnx-freedreno-bringup` (tested on the desk-side Nexus 7 2013 `flo-wifi` running ported MHI2Q QNX 6.5.0 on identical APQ8064 / 4× Krait + Adreno 320 v2.2 hardware).

> **Chronological Debugging Run Log:** [debugging-run-log-2026-12.md](debugging-run-log-2026-12.md) (hypotheses, failed/reverted experiments, hard-locks, and root causes across Phases 1–6).

---

## 1. True-PC Profiler & Core Performance Optimizations

### Why `ra_sigprof` Was Built (`17c21abda`)
- QNX 6.5's `DCMD_PROC_TIDSTATUS` returns a stale `thp->reg.ip` (last kernel entry / `#UND` lazy-VFP trap or syscall) for `STATE_RUNNING` SMP threads, heavily biasing `ra_prof` toward first-VFP instructions.
- Built [ra_sigprof.c](../../tools/qnx-profiler/ra_sigprof.c) (`LD_PRELOAD` `libra_sigprof.so`), which signals only `STATE_RUNNING`/`STATE_READY` threads with `SIGPROF`, records true live `ucontext_t` PC + caller `LR` in `ra_prof_report.py` format, and keeps `SIGPROF` unblocked across `pthread_sigmask`.

### Targeted Hotspots Eliminated (All Verified in QEMU + Live on `flo-wifi`)
1. **Small-op lazy-VFP elimination (`b3f5fb13b`, `3c55dbc0f`, `20010c7da`):**
   - Pure-integer 4-byte-aligned fast paths in `tools/qnx-neon-mem/qnx_neon_mem.S` for `<256B` `memcpy`/`memmove` and `<512B` `memset` (verified across 59,375 Unicorn + 95,712 live `test_neon_mem` tests).
   - Built Mesa with `-mfpu=vfpv4` and routed `qfd_fast_memcpy()` through `__wrap_memcpy`.
   - Unlocked mutexes before `notify_one()` across all 9 sites in PPSSPP `GLRenderManager.cpp` and `sceSas.cpp` to avoid sibling-core wakeup mutex contention.
2. **NEON `cc_i16_upsample` audio resampler (`48a33c865`):**
   - Vectorized `src/audio/drivers_resampler/cc_resampler_int16.c` with ARMv7 NEON `float32x4` (verified `<= 1 LSB` across 2,227 frames vs scalar reference in QEMU). Eliminated `cc_i16_upsample` from top hotspots (previously 24.8% of `RenderThread` in God of War and 6.3% in WipEout Pure).
3. **Mesa `fd3` word-aligned `memcmp`, `ir3_cache` MRU & program precompute (`cb1c44fd0`):**
   - Added pure-integer 4-byte-aligned `__wrap_memcmp` in `qnx_mesa_mem.S` (19,600 QEMU tests, `UND_MEM=0`).
   - Added 4-entry MRU front-cache in `ir3_cache_lookup()` (invalidated in `ir3_cache_invalidate()`).
   - Precomputed invariant shader `regid`s, `ir3_link_shaders()` `SP_VS_OUT_REG`/`SP_VS_VPC_DST_REG`, base `vinterp`/`flatshade`, and `gras_cl_clip_cntl` FP bits in `fd3_program_create()`.
4. **PPSSPP push-buffer strategy, GPU NEON restore & `DoBlockTransfer` hoist (`9c08a79a3`):**
   - Defaulted QNX GLES3 push buffers in `GLRenderManager.cpp` to `GLBufferStrategy::FLUSH_INVALIDATE_UNMAP`, eliminating `u_default_buffer_subdata → __qfd_neon_memcpy` (28% of `RenderThread`).
   - Reverted `-mfpu=vfpv4` override on `GPU/` & `GPU/Common/` that had unintentionally disabled `__ARM_NEON` for PPSSPP's hand-written NEON (`QuickTexHashNEON`, `IndexGenerator`, `Math3D`, `TextureDecoder`, `DrawEngineCommon`, `VertexDecoder`).
   - Hoisted `Memory::GetPointer`/`GetPointerWrite` out of `GPUCommon::DoBlockTransfer`'s per-row loop.
   - **Measured `flo-wifi` gains (at throttled 941 MHz):**
     - WipEout Pure `.state3` (`frameskip=off`): `24.16 → 25.25 VPS` (+4.5%, peak `26.9`); with `frameskip=1`: **39.4–43.9 VPS** (65–73%, scales to ~full 60 VPS at the car's fixed 1512 MHz).
     - God of War `.state4` (`frameskip=1`): `20.90 → 24.30 VPS` (+16.3%, peak `26.6`).
     - `qnx_gles2_bench --scenario all`: 23/23 scenarios PASS (`gl_errors=0`), `uniform_1000` `11.72 → 11.18 ms`, `ppsspp_like` `13.23 → 12.14 ms`.

---

## 2. Mesa Freedreno `fd3` Correctness Fixes

1. **`SS_INDIRECT` → `SS_DIRECT` `HLSQ_FLUSH` tracking (`8e1732f30`):**
   - Added `tools/qnx-freedreno/patches/18-qnx-fd3-hlsq-indirect-const-flush.patch`.
   - Tracks `SS_INDIRECT` UBO const loads (`fd3_emit_const_bo()`) per ring/cache so `QFD_SKIP_HLSQ_FLUSH=1` emits `CP_EVENT_WRITE(HLSQ_FLUSH)` on both within-draw and cross-draw `SS_INDIRECT → SS_DIRECT` transitions (matching stock Adreno `V@127.0`), with zero extra flushes on pure `SS_DIRECT` GLES2/PPSSPP workloads.
2. **`UCHE_CACHE_INVALIDATE1_REG_ADDR` end-address & 28-bit range check (`fd3_fast_clear.c`):**
   - Fixed `fd3_buffer_upload()` (`tools/qnx-freedreno/mesa-overlay/gallium/a3xx/fd3_fast_clear.c`), which previously wrote a byte count (`inv_size`) into `REG_A3XX_UCHE_CACHE_INVALIDATE1_REG` (`0x0ea1`) instead of an end address (`start + size - 1`) with `OPCODE(INVALIDATE)`.
   - Now emits `OUT_RELOC(ring, rsc->bo, inv_end, A3XX_UCHE_CACHE_INVALIDATE1_REG_OPCODE(INVALIDATE), 0)` clamped to `fd_bo_size - 1`, and falls back to full `fd3_emit_cache_flush()` if either address exceeds the 28-bit (`256 MiB`) register field.
   - Verified: `UND_MEM=0`, `util_copy_rect` calls `__wrap_memcpy`, `qnx-check-so` OK, QEMU QNX 6.5 `dlopen(RTLD_NOW)` OK, live `qnx_gles2_bench --scenario all` 23/23 PASS (`gl_errors=0`).

---

## 3. Multi-Core Verification Sweep & 5 Core Fixes

All 11 native/source-port + PPSSPP cores were tested live on `flo-wifi` with live hardware screenshots visually inspected:

| Core | Renderer | Initial State | Fix Applied | Live Verified Result (`flo-wifi`, `vsync=false` @ ~941 MHz) |
| :--- | :--- | :--- | :--- | :--- |
| **PPSSPP (`ppsspp`)** | GLES3 | Running | Push-buffer map, NEON restore, `DoBlockTransfer` hoist (`9c08a79a3`) | WipEout `.state3`: `25.3 VPS` (`fs=0`), `39.4–43.9 VPS` (`fs=1`); GoW `.state4`: `24.3 VPS` (`fs=1`) |
| **WipEout (`wipeout`)** | GLES2/3 | Running | — | **174–220 FPS** uncapped, `QSA conceal=0` |
| **Zelda ALttP (`zelda3`)** | SW → GL2 | Capped 39.6 FPS by `flo` vsync | Diagnosed `flo` 40–52 Hz `screen_wait_vsync` | **60.0 FPS** audio-synced, `QSA conceal=0` |
| **OutRun (`cannonball`)** | SW → GL2 | Running (1 missing ROM warning) | — | **39.8 FPS** (vsync ON); title verified |
| **Super Mario 64 (`sm64ex`)** | GLES2 | Running | — | **38–44 FPS** @ 941 MHz; crisp 1024×480 |
| **Quake 1 (`tyrquake`)** | Software | Running (upstream SW-only) | — | **33.2 FPS** live demo |
| **Quake 2 (`vitaquake2`)** | Software | Running (`ref_gl` is GL 1.x fixed-function, `HAVE_OPENGL=0` under `GLES=1`) | Documented (requires GLES2 renderer/shim for HW) | **37.2 FPS** |
| **Quake III (`vitaquake3`)** | GLES2/3 + `SET_HW_SHARED_CONTEXT` | `SIGSEGV` `strlen(NULL)` at startup | **`032cb680d`** — `qnx_ctx.c`: lazily create shared `hw_ctx` on `bind_hw_render(true)` instead of unbinding to `EGL_NO_CONTEXT` | **PASS** — **30–34 FPS**, crisp 3D logo/menu, clean exit (`flo_fix_quake3.png`) |
| **GTA III (`re3`)** | librw GLES3 | `u_alphaRef` GLSL ES 3.00 precision link crash | **`b4aa6a4c3`** — `#ifdef GL_ES` `highp` on `u_alphaRef`, `u_fogData`, `u_fogColor` in `header.{vert,frag}` + `header_{vs,fs}.inc` | **PASS** — **38–43 FPS**, 0 shader errors, clean exit (`flo_fix_gta3.png`) |
| **GTA Vice City (`revc`)** | librw GLES3 | Identical `u_alphaRef` precision link crash | **`b4aa6a4c3`** — matching fix in `revc` `librw` shaders | **PASS** — **42–48 FPS**, 0 shader errors, 0 audio underruns, clean exit (`flo_fix_gtavc.png`) |
| **Half-Life (`xash3d`)** | GLES3 compat | `Host_ErrorInit: missing essential exports` | **`c3bba4374`** — exported `HUD_DrawNormalTriangles` & `HUD_DrawTransparentTriangles` in `mod_client_bridge.cpp` | **PASS** — **32.6 FPS**, clean Xash3D menu (`flo_fix_halflife.png`); open follow-up: `strcasecmp` `ref=1` on unload |
| **Doom 3 (`boom3`)** | GLES2 + native S3TC | 1) `strlen(NULL)` (`hw_ctx`)<br>2) 2× over-read in `__qfd_neon_memcpy` (DXT1 relabeled as ETC2)<br>3) Hard-lock in GLES3 path | 1) `qnx_ctx.c` lazy `hw_ctx`<br>2) `Image_load.cpp`: native `GL_COMPRESSED_*_S3TC_DXT*_EXT` + bounds check<br>3) `VertexCache.cpp`: trimmed QNX VBO budget `56+ → ~14 MiB`<br>4) `build.sh`: default `QNX_GLES_VER=2` | **PASS (GLES2)** — clean intro engine sequence (`flo_boom3_gles2_menu.png`), **58.99 FPS** Mars globe (`flo_boom3_gles2_3d.png`) and `mars_city1` loader (`flo_boom3_gles2_mars.png`), clean exit with `QFD_GLTHREAD=1`. *(Note: `QNX_GLES_VER=3` still hard-locks Adreno 320 even with `QFD_GLTHREAD=0` and `UCHE_CACHE_INVALIDATE1` fixed — isolated to GLES3 UBO/`BaseVertex`.)* |

---

## 4. `flo-wifi` Display/Swapchain Investigation & `qnx_swap_bench`

### Findings on `flo-wifi`
- **CPU clock throttling:** Measured rock-steady `941.1 MHz` (~62% of the car's fixed 1512 MHz) via `mhz_probe.c` after warmup.
- **Display vsync bottleneck:** `flo_dsi_mirror` / `libhaldisplay_asic_AF.so` ticks `screen_wait_vsync()` on `dpy-4` every **~18–19 ms** cold (~52 Hz) and **~20–24 ms** thermally throttled (~40–42 Hz), starving 60 Hz QSA audio whenever `video_vsync = "true"`. Uncapped `novsync` causes **~31 ms** `screen_post_window` stalls and drags `flo_dsi_mirror` down to **26.7 Hz**.

### Standalone Tooling Delivered (`838d19456`, `8501599c3`)
- Built and deployed [qnx_swap_bench.c](../../tools/qnx-swap-bench/qnx_swap_bench.c) (`/mnt/app/root/retroarch/qnx_swap_bench`, 32 KB stripped) and turnkey launcher [run-swap-bench.sh](../../tools/qnx-swap-bench/run-swap-bench.sh) (`/mnt/app/root/retroarch/run-swap-bench.sh`).
- Features dual sweeping bars (frame-step + constant 512 px/s reference), 64 px grid, 4-corner parity flashers, built-in 5×7 GLES2 HUD, 8 swapchain modes (`novsync`, `screen-vsync`, `egl-vsync`, `adaptive`, `paced-60`, `low-30`, `low-30-vsync`, `low-20`, `sweep`), sub-µs QNX `ClockCycles()` percentiles, optional CSV output, and structured `/dev/shmem/flo_fps` correlation.
- Self-contained handover written for the `flo_dsi_mirror` owner at [FLO_MIRROR_HANDOVER.md](../../tools/qnx-swap-bench/FLO_MIRROR_HANDOVER.md).

### Post-Fix Verification (`mhi2q-nexus7` commit `2d0ac1c` — 60 Hz `libflo_vsync_shim.so` + Zero-Copy `flo_dsi_mirror`)
After flashing the `flo_dsi_mirror` / `libflo_vsync_shim.so` fix (`screen-vsync` 59.87 FPS, `adaptive` 59.94 FPS, `novsync` 60.0 FPS 100% mirror capture), re-verified real RetroArch cores with default **`video_vsync = "true"`** on `flo-wifi`:

| Core (`video_vsync="true"`) | GL FPS / `total` | `swap_ms` | QSA `conceal` / `reserve` | `/dev/shmem/flo_fps` |
| :--- | :--- | :--- | :--- | :--- |
| **`zelda3`** (ALttP) | **58.0–60.3 FPS** (`16.59–17.25 ms`) | `16.48–17.12 ms` | **`conceal=0`**, `9/16` | **59.8 FPS** (`to=0`) |
| **Native `wipeout`** | **61.4–62.1 FPS** (`16.10–16.28 ms`) | `15.66–16.00 ms` | **`conceal=0`**, `9/16→14/16` | **57.0 FPS** (`to=0`) |
| **`tyrquake`** (Quake 1) | `4.94–10.00 ms` (120f avg) | `4.65–10.32 ms` | **`conceal=0`**, `9/16` | **53.9 FPS** (`to=0`) |
| **`boom3`** (Doom 3 GLES2, `map game/mars_city1`) | **23.55 FPS** live 3D in-engine cutscene (`flo_boom3_mars_3d.png`) | `16.40–19.69 ms` | `0/16` (GPU/CPU bound) | 12–15 FPS (`to=0`, clean exit) |

Also updated `tools/qnx-swap-bench/run-swap-bench.sh` to send `pcm-ready` after `enter-nolaunch` so `--seconds 10` sweeps do not hit `RaControlServer`'s ~10 s timeout.

---

## 5. Adreno 320 `TILE_4X4`, `QFD_UCHE_PAD` & NEON CPU Swizzler (`fd3e3ea6f`, `30ed0f54f`)

- **Exact Adreno 320 `TILE_4X4` hardware register contract (`tools/qnx-freedreno/patches/19-qnx-fd3-a3xx-tile4x4-and-neon-swizzle.patch`):**
  - Fixed `TPL1` (`fd3_texture.c`, `fd3_emit.c` `fd3_emit_gmem_restore_tex`), `RB_MRT` (`fd3_gmem.c` `emit_mrt`), and `RB_COPY_DEST` (`fd3_gmem.c` `emit_gmem2mem_surf`) to emit `4 * pitch_bytes` (microtile-band stride) and `PITCHALIGN + 2` whenever `tile_mode == TILE_4X4`.
  - Enforced A320 tile eligibility in `fd3_resource.c` (`fd3_tile_mode()`): `PIPE_TEXTURE_{2D,2D_ARRAY,CUBE,RECT}` only, `w,h >= 8`, `cpp` in `{1, 2, 4}`, non-compressed, non-scanout/linear, and `align(w, 32) * cpp * 32 <= 2 MiB` band limit, with tight `align(h, 4)` height (`QFD_TTILE_TIGHT_H=1` default, avoiding PoT VRAM bloat).
  - Removed `tile_mode ? WZYX` overrides in `fd3_gmem.c` (`emit_mrt`, `emit_gmem2mem_surf`) and `tools/qnx-freedreno/mesa-overlay/gallium/a3xx/fd3_fast_clear.c` (`emit_subpass_clears`) so tiled `WXYZ` formats (`B5G6R5`, `B5G5R5A1`, `B8G8R8A8`) consistently use `fd3_pipe2swap()`, matching `TPL1` and CPU uploads/downloads and fixing all 7 `dEQP-GLES2` regressions (`basic_texsubimage2d.{rgb565,rgba5551}_{2d,cube}` and `fbo.render.color_clear.tex2d_bgra*`).
- **UCHE 2048B stride-aliasing padding (`QFD_UCHE_PAD`) & defaults:**
  - `setup_slices()` in `fd3_resource.c` pads non-shared 2D texture strides in 128-byte increments (`fd3_uche_padded_width()`) to break 2048-byte (`0x800`) UCHE cache-set and DRAM-bank conflicts on power-of-2 widths.
  - Both `QFD_TTILE=1` and `QFD_UCHE_PAD=1` (along with `QFD_TTILE_TIGHT_H=1`) are defaulted ON in Mesa Freedreno with `=0` runtime opt-outs.
- **Pure row-major 4×4 NEON 64B WC burst CPU swizzler (`fd3_tile_neon.{c,h}`):**
  - Wired into `fd_texture_subdata()` and `resource_transfer_map()`/`unmap()` (`freedreno_resource.c`), eliminating 11× slower 3D `u_blitter` staging blits.
  - Uses pure-integer scalar loops for `< 16` tiles, `1 bpp`, and unaligned edges (preventing QNX 6.5 lazy-VFP `#UND` traps) and `QFD_NOINLINE` ARMv7 NEON 64B write-combined burst loops for `4 bpp` and `2 bpp`.
- **Verified QEMU + live `flo-wifi` results:**
  - `tools/qnx-freedreno/test_tile4x4.c`: **26,460 / 26,460 PASS** under QEMU QNX 6.5 (0 mismatches).
  - `dEQP-GLES2`: **112 / 112 PASS (0 Fail)** under `QFD_TTILE=1 QFD_UCHE_PAD=1`.
  - `qnx_gles2_bench`: `upload_4mb` **`37.4 -> 3.55 ms` (`1182 MB/s`)**, `ppsspp_like` `12.04 -> 11.47 ms`, 0 GL errors.
  - `qnx_swap_bench --mode stress`: **`11.12 -> 25.83 FPS` (`QFD_TTILE=1`) -> `31.22 FPS` (`QFD_TTILE=1 QFD_UCHE_PAD=1`, +181% / 2.81×)**, matching Android `V@127.0` (`31.53 FPS`) and beating stock QNX Adreno (`25.77 FPS`).
  - Live 6-game matrix visually clean with 0 KGSL/GPU errors: God of War `.state4` **`24.3 -> 26.9 VPS`**, GTA III `60.00 FPS`, GTA VC `58.90 FPS`, Quake III `46.55 FPS`, SM64 `44.63 FPS`, and Doom 3 clean.

---

## 6. Android Adreno `V@127.0` Shim Fixes & `RA_GL_LIB_DIR` (`d5c733d66`, `3cbb1a6a5`, `be78e228c`)

- **Exact 32-byte QNX `qnx_gsl_memdesc32_t` preservation (`tools/qnx-adreno-shim/gsl_shim.c`):**
  - QNX `libGSLUser.so` / `GSLKernel-A320.so` pack 6 wire words into the 32-byte `qnx_gsl_memdesc32_t`: `+0x00` `hostptr` (`uva`), `+0x08` `gpuaddr`, `+0x10` `size_lo`, **`+0x14` `priv` (`size_hi`)**, **`+0x18` `kva` (`flags_lo`)**, **`+0x1c` `qflags` (`flags_hi`)**.
  - Reconstructing `q->flags = 0x040c0000` into `+0x18` overwrote `kva`, causing every `gsl_memory_free_pure` and `gsl_command_freememontimestamp` to fail `smmu_unmap_pt` (`status=95`) and `kgsl_pers_freepmem` (`cannot find va 40c0000`), leaking 100% of churned PMEM (`~240 MB` in 45 s).
  - Cached every allocated 32-byte `qnx_gsl_memdesc32_t` verbatim in a mutex-guarded 4096-bucket hash table (keyed by `gpuaddr` with `hostptr` fallback, plus double-free protection and an ASan+UBSan regression test in `test_host_logic.c`) and passed it unmodified to `free_pure`, `freememontimestamp_pure`, and `cacheoperation`.
  - Verified on `flo-wifi` 45 s 64 MB / 24-pass fast-churn stress: KGSL/SMMU errors **`345 -> 0`**, free RAM **`1206 MB` before -> `1206 MB` after (`0 MB` leak)**.
- **`wrap_eglGetProcAddress` ELF lookup fallback (`tools/qnx-adreno-shim/adreno_wrapper.c`):**
  - Android `V@127.0` `libEGL_adreno.so` lacks `EGL_KHR_get_all_proc_addresses` and returns `NULL` for core GLES2/3 and EGL 1.4 entrypoints. Added fallback to `android_elf_dlsym(g_dso_gles2 / g_dso_egl)`, unblocking `revc`, `re3`, `vitaquake3`, and other cores resolving core GL functions via `eglGetProcAddress()`.
- **`pkg/ra.sh` `RA_GL_LIB_DIR` override (`be78e228c`):**
  - Added optional `RA_GL_LIB_DIR` prefix ahead of `$RA_DIR/lib` in `LD_LIBRARY_PATH` (configured via `$RA_MEDIA/config/ra_env.sh` or `/tmp/ra_env.sh`) to select alternate GLES/EGL driver directories (e.g., `/mnt/app/root/retroarch/lib/adreno_v127` or `/ramdisk/adreno_v127`) without overwriting Mesa.

---

## 7. Doom 3 (`boom3`) QNX GLES2 Perf & Single-Context Unbind Fix (`04a52ea0d`)

- **Single-context unbind & state reset (`cores-src/boom3/neo/sys/libretro/libretro.cpp`):**
  - Skipped `RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT` on `__QNX__`, eliminating 2×/frame `eglMakeCurrent` + `_mesa_glthread_finish` stalls and dropping QNX GL2 `front` time from **`6.38–8.07 ms` to `0.000–0.008 ms`**.
  - Explicitly reset `GL_SCISSOR_TEST`, `GL_DEPTH_TEST`, `GL_STENCIL_TEST`, `GL_CULL_FACE`, and `glColorMask(GL_TRUE, ...)` after `glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL)` so the frontend's `1024×480` presentation quad is never clipped to internal resolution.
- **GLES2 NPOT, Blinn-Phong & texture upload fixes (`RenderSystem_init.cpp`, `Image_init.cpp`, `Common.cpp`, `Image_load.cpp`):**
  - Detected `GL_OES_texture_npot` on GLES2 instead of hardcoding `false` (avoids `1024×512` POT padding on `_currentRender`), and defaulted `r_usePhong=0` (avoiding per-fragment `pow()`/`normalize()` on A320's quarter-rate SFU) and `image_filter` to `GL_LINEAR_MIPMAP_NEAREST` (halving 5-sampler texture bandwidth).
  - Removed per-mip `qglGetIntegerv(GL_UNPACK_ALIGNMENT)` sync stalls on `__QNX__` (cutting `mars_city1` load from **`~170 s` to `109 s`**) and added `GL_RGBA`/`GL_RGB`/`GL_ALPHA`/`GL_LUMINANCE`/`GL_LUMINANCE_ALPHA` cases to `BitsForInternalFormat()`.
- **Open platform notes & GPU bottleneck proof:**
  - **32-bit `-DHAVE_MMAP` VA collision caution:** `cores-src/boom3/neo/Makefile` enables `-DHAVE_MMAP`; mapping `1.55 GB` of `.pk4` archives on 32-bit QNX 6.5 competes with the `0x28000000+` `/dev/mem` GSL/PMEM VA arena.
  - **`QFD_PERF` profiling:** Live `QFD_PERF` counters confirmed `mars_city1` is **91% Adreno 320 GPU-bound** (`wait=911 ms/s`).

---

## 8. `qnx_swap_bench` Stress Mode & 3-Way Driver Matrix (`f8596ea56`)

- **Tooling additions (`tools/qnx-swap-bench/qnx_swap_bench.c`, `run-swap-bench.sh`):**
  - Added `--mode stress` (offscreen `1024×480` `GL_DEPTH24_STENCIL8_OES` FBO, rotating `--stress-mb` 512×512 RGBA texture + VBO working set, `--stress-churn-every` slot delete/recreate churn, 12 dual-texture ALU passes, `glGetError()` + `/dev/shmem/flo_fps` reporting) and `--driver mesa|adreno|stock` in `run-swap-bench.sh`.
- **3-way live `flo-wifi` `--mode stress` comparison:**

| Driver (`--driver`) | Stress FPS | Notes |
| :--- | ---: | :--- |
| **Mesa `fd3` (`QFD_TTILE=1 QFD_UCHE_PAD=1`)** | **31.22 FPS** | Up from `11.12 FPS` linear (`25.83 FPS` `TTILE`-only); 0 KGSL/GL errors |
| **Android `V@127.0` shim** | **31.53 FPS** | 0 KGSL/SMMU errors and `0 MB` leak after verbatim `qnx_gsl_memdesc32_t` fix |
| **Stock QNX Adreno (`OpenGLES20.so`)** | **25.77 FPS** | Reproduces backwards/forwards frame jitter and **~55%** `flo_dsi_mirror` capture |

- **Screenshot diagnostic caution on `flo-wifi`:** Do not invoke `screen-debug.so@win_stat_ext` screenshots on `flo-wifi` (triggers a crash); use `/mnt/app/armle/usr/bin/screenshot` or `QFD_DUMP_BMP`.


