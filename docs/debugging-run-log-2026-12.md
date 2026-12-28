# Engineering Debugging Run Log — December 2026 (`flo-wifi` & Mesa/Core/Shim Bring-Up)

Chronological, clean-room engineering run log covering profiling, CPU/audio/Mesa/PPSSPP optimizations, `flo-wifi` (Nexus 7 2013 running ported MHI2Q QNX 6.5.0 on APQ8064 / 4× Krait + Adreno 320 v2.2) bring-up, multi-core fixes, the `flo_dsi_mirror` swapchain investigation, the Android `V@127.0` shim & 3-way stress matrix, Adreno 320 `TILE_4X4` + `QFD_UCHE_PAD` completion, the full 108-commit branch audit, in-game performance optimization (`wipeout`, `sm64ex`, `re3`/`revc`, `boom3`), and the black-squares forensic root cause on branch `feat/qnx-freedreno-bringup`.

Every experiment records what was hypothesized, what was tried, the outcome (`WORKED`, `FAILED`, `REGRESSED`, `LOCKED UP`, or `PARTIAL`), and the root cause or lesson learned.

> **Companion summary:** [flo-bringup-and-core-fixes-summary.md](flo-bringup-and-core-fixes-summary.md) | **Mirror handover:** [FLO_MIRROR_HANDOVER.md](../../tools/qnx-swap-bench/FLO_MIRROR_HANDOVER.md)

---

## Phase 1 — True-PC Profiling (`ra_sigprof`) & Hot-Path CPU / Audio / Mesa / PPSSPP Optimizations

### 1.1 `ra_prof` (`DCMD_PROC_TIDSTATUS`) PC Skew → `libra_sigprof.so` (`17c21abda`)
- **Step / Hypothesis:** Live `ra_prof` CPU samples on `flo-wifi` heavily blamed first-VFP instructions even in mostly integer code. We hypothesized that QNX 6.5's `DCMD_PROC_TIDSTATUS` reports a stale kernel-entry PC (`thp->reg.ip`) for running SMP threads rather than their live userspace PC.
- **What We Tried:** Built an `LD_PRELOAD` sampler, [ra_sigprof.c](../../tools/qnx-profiler/ra_sigprof.c) (`tools/qnx-profiler/libra_sigprof.so`), that queries thread state, sends `SIGPROF` via `SignalKill()` only to `STATE_RUNNING`/`STATE_READY` threads, captures live `ucontext_t` PC + `LR` in `ra_prof_report.py` format, and keeps `SIGPROF` unblocked across worker `pthread_sigmask` calls.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`17c21abda`, 2026-12-24):** On QNX 6.5 SMP, `DCMD_PROC_TIDSTATUS` for `STATE_RUNNING` threads returns the saved `reg.ip` from the thread's last kernel entry—commonly the `#UND` lazy-VFP trap or a syscall—so profiles systematically over-counted lazy-VFP entry sites and hid real CPU hotspots (such as `cc_i16_upsample` and `glBufferSubData` `memcpy`). Delivering `SIGPROF` to active threads exposed true userspace hotspots immediately.

### 1.2 Small-Op Pure-Integer Fast Paths, Mesa `-mfpu=vfpv4`, and Mutex-Unlock-Before-Notify (`b3f5fb13b`, `3c55dbc0f`, `20010c7da`)
- **Step / Hypothesis:** Eliminate remaining `#UND` lazy-VFP traps on small memory operations and integer struct copies in `qnx_neon_mem.S` and Mesa, and eliminate sibling-core mutex wake contention on QNX `SyncMutexUnlock_r` in PPSSPP.
- **What We Tried:**
  1. Added strictly 4-byte-aligned pure-integer `ldmia`/`stmia`/word/byte fast paths in [qnx_neon_mem.S](../../tools/qnx-neon-mem/qnx_neon_mem.S) for `<256B` `memcpy`/`memmove` and `<512B` `memset` before entering NEON.
  2. Switched [mesa-qnx-armv7.ini](../../tools/qnx-freedreno/mesa-qnx-armv7.ini) from `-mfpu=neon-vfpv4` to `-mfpu=vfpv4` (keeping `.fpu neon` explicitly in `qnx_neon_mem.S`) and routed `qfd_fast_memcpy()` in [qnx_compat.c](../../tools/qnx-freedreno/mesa-overlay/util/qnx_compat.c) through `__wrap_memcpy`.
  3. Unlocked mutexes prior to `notify_one()` across all 9 sites in PPSSPP [GLRenderManager.cpp](../../cores-src/ppsspp/Common/GPU/OpenGL/GLRenderManager.cpp) and [sceSas.cpp](../../cores-src/ppsspp/Core/HLE/sceSas.cpp), and added `-mfpu=vfpv4 -fno-tree-vectorize` overrides on PPSSPP GL/GPU directories in `cores-src/ppsspp/libretro/Makefile`.
- **Outcome:** `PARTIAL` (Items 1, 2, and mutex unlock `WORKED`; PPSSPP `GPU/` & `GPU/Common/` `-mfpu=vfpv4` override `REGRESSED` — see Step 1.3)
- **Root Cause & Lesson Learned (`b3f5fb13b`, `3c55dbc0f`, `20010c7da`, 2026-12-24):** Small copies and GCC-emitted NEON `vmov.i32`/`vld1` 64-bit struct zero-inits triggered lazy-VFP traps on QNX 6.5; pure-integer `<256B`/`<512B` fast paths (verified with 59,375 Unicorn ARMv7-A + Strongly-Ordered tests and 95,712 live Krait tests) and Mesa `-mfpu=vfpv4` cleanly eliminated them. Unlocking mutexes before `notify_one()` prevented waking threads on sibling Krait cores from immediately bouncing into `SyncMutexUnlock_r`.

### 1.3 PPSSPP `GPU/` & `GPU/Common/` `-mfpu=vfpv4` Silently Disables `__ARM_NEON` (`9c08a79a3`)
- **Step / Hypothesis:** Inspecting the PPSSPP build flags from Step 1.2 (`20010c7da`) to confirm no hand-written NEON fast paths were degraded.
- **What We Tried:** Audited preprocessor defines and object code under `cores-src/ppsspp/GPU/` and `GPU/Common/` when compiled with `-mfpu=vfpv4`, then reverted the `-mfpu=vfpv4` override on those directories in `cores-src/ppsspp/libretro/Makefile`.
- **Outcome:** `REGRESSED` (caught and reverted)
- **Root Cause & Lesson Learned (`9c08a79a3`, 2026-12-24):** Passing `-mfpu=vfpv4` on `GPU/` and `GPU/Common/` accidentally undefined `__ARM_NEON`, silently disabling `PPSSPP_ARCH(ARM_NEON)` across PPSSPP's hand-written NEON kernels (`QuickTexHashNEON`, `IndexGenerator`, `Math3D`, `TextureDecoder`, `DrawEngineCommon`, `VertexDecoder`). Never apply `-mfpu=vfpv4` broadly to directories containing `PPSSPP_ARCH(ARM_NEON)` guarded C/C++ kernels.

### 1.4 NEON `cc_i16_upsample`, Word-Aligned `__wrap_memcmp`, `ir3_cache` MRU, `fd3_program` Precompute, and PPSSPP Push Buffers (`48a33c865`, `cb1c44fd0`, `9c08a79a3`)
- **Step / Hypothesis:** Attack the top hotspots exposed by `libra_sigprof.so`: `cc_i16_upsample` (24.8% of `RenderThread` in God of War, 6.3% in WipEout Pure), QNX `libc.so.3` byte-at-a-time `memcmp`, Mesa `ir3_cache` + `fd3_program_emit` overhead, and PPSSPP `u_default_buffer_subdata → __qfd_neon_memcpy` (28% of `RenderThread`).
- **What We Tried:**
  1. Vectorized Convoluted-Cosine 4-tap audio resampling in [cc_resampler_int16.c](../../src/audio/drivers_resampler/cc_resampler_int16.c) using ARMv7 NEON `float32x4` (`48a33c865`).
  2. Added strictly 4-byte-aligned pure-integer `__wrap_memcmp` in [qnx_mesa_mem.S](../../tools/qnx-freedreno/mesa-overlay/gallium/qnx_mesa_mem.S), a 4-entry MRU front-cache in `ir3_cache_lookup()` (invalidated in `ir3_cache_invalidate()`), and one-time precomputation of invariant `regid`s, `ir3_link_shaders()` linkage regs, base `vinterp`/`flatshade` masks, and `gras_cl_clip_cntl` FP bits in `fd3_program_create()` (`cb1c44fd0`).
  3. Defaulted QNX GLES3 push buffers in `GLRenderManager.cpp` to `GLBufferStrategy::FLUSH_INVALIDATE_UNMAP`, and hoisted `Memory::GetPointer`/`GetPointerWrite` out of `GPUCommon::DoBlockTransfer`'s per-row loop (`9c08a79a3`).
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`48a33c865`, `cb1c44fd0`, `9c08a79a3`, 2026-12-24):**
  - `cc_i16_upsample` previously ran 40× 64-bit `int64` multiplies per output sample on 32-bit ARMv7; NEON `float32x4` verified `<= 1 LSB` across 2,227 frames in QEMU and vanished from top hotspots.
  - `__wrap_memcmp` passed 19,600 QEMU tests (`UND_MEM=0`) and replaced byte-wise `libc.so.3` comparisons.
  - Live `flo-wifi` gains (throttled `941 MHz`): WipEout Pure `.state3` (`frameskip=off`) improved `24.16 → 25.25 VPS` (+4.5%, peak `26.9`) and reached **`39.4–43.9 VPS`** with `frameskip=1`; God of War `.state4` (`frameskip=1`) improved `20.90 → 24.30 VPS` (+16.3%, peak `26.6`); `qnx_gles2_bench --scenario all` passed `23/23` (`gl_errors=0`, `uniform_1000` `11.72 → 11.18 ms`, `ppsspp_like` `13.23 → 12.14 ms`).

---

## Phase 2 — `flo-wifi` Bring-Up, Thermal Clock Probe & 10-Core Sweep

### 2.1 Thermal CPU Clock Probe (`mhz_probe`)
- **Step / Hypothesis:** Raw `flo-wifi` FPS numbers were consistently ~60% of expected car head-unit speeds. Measure true sustained Krait CPU clock on the desk tablet under load.
- **What We Tried:** Built and ran a cycle-loop `mhz_probe` benchmark on `flo-wifi` after thermal warmup.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned:** `flo-wifi` thermally throttles its APQ8064 Krait cores to a rock-steady **`941.1 MHz`** (~62% of the car MHI2Q unit's fixed **`1512 MHz`**). All `flo-wifi` CPU-bound FPS measurements scale accordingly when projecting car performance.

### 2.2 Light Cores Choppy Video & Audio Diagnosis (`zelda3`, `cannonball`, `wipeout`)
- **Step / Hypothesis:** Even ultra-light 60 Hz cores (`zelda3` at `39.6 FPS`, `cannonball`/`outrun` at `39.8 FPS`, native `wipeout` at `44.7 FPS` with vsync) showed severe video stutter and choppy QSA audio (`conceal=100`, `reserve=0/16`) despite `<2%` CPU/GPU load.
- **What We Tried:** Measured `swap_ms` / `screen_wait_vsync()` cadence and QSA underrun counters across light cores with `video_vsync = "true"` vs `"false"`.
- **Outcome:** `WORKED` (diagnosed; root-caused to `flo_dsi_mirror` display pipeline — solved in Phase 4)
- **Root Cause & Lesson Learned:** On `flo-wifi`, `screen_wait_vsync()` on `dpy-4` blocked for **`~20–26 ms`** (`~18–19 ms` cold, `~20–24 ms` thermally throttled, reaching `26 ms` under load) instead of `16.67 ms`, pinning 60 Hz cores to ~40–45 FPS and starving the 48 kHz QSA audio ring buffer (`QSA conceal=100`).

### 2.3 `vitaquake2` `GLES=1` Check
- **Step / Hypothesis:** Check whether `vitaquake2` (running in software at `37.2 FPS`) could be switched to hardware GLES simply by enabling `GLES=1` in its build.
- **What We Tried:** Inspected `cores-src/vitaquake2` build rules and renderer source (`ref_gl`).
- **Outcome:** `FAILED` (by upstream design; documented)
- **Root Cause & Lesson Learned:** Passing `GLES=1` in `vitaquake2` forces `HAVE_OPENGL=0` and falls back to software rendering because its `ref_gl` backend is pure desktop OpenGL 1.x fixed-function (`glBegin`/`glEnd`, display lists, desktop matrices) with zero GLSL shaders. Hardware acceleration requires either a GLES2 renderer port or a GL1-to-GLES2 shim; documented at `37.2 FPS` software.

### 2.4 Full 10-Core (+ PPSSPP) Discovery Sweep
- **Step / Hypothesis:** Run every ported core on `flo-wifi` with live screenshots and audio checks to identify all startup/shader/runtime failures.
- **What We Tried:** Tested `ppsspp`, `wipeout` (native), `zelda3`, `cannonball` (`outrun`), `sm64ex`, `tyrquake`, `vitaquake2`, `vitaquake3`, `re3`, `revc`, `xash3d`, and `boom3`.
- **Outcome:** `PARTIAL` (6 cores ran; **5 broken cores** isolated for Phase 3)
- **Root Cause & Lesson Learned:** `ppsspp`, `wipeout`, `zelda3`, `cannonball`, `sm64ex` (`38–44 FPS`), `tyrquake` (`33.2 FPS`), and `vitaquake2` (`37.2 FPS`) initialized cleanly, while **`vitaquake3`**, **`boom3`**, **`re3`**, **`revc`**, and **`xash3d`** crashed or aborted on launch.

---

## Phase 3 — Fixing All 5 Broken Cores (Including Doom 3's 3-Layer Failure Chain)

### 3.1 `vitaquake3` & `boom3` Startup `strlen(NULL)` Crash (`032cb680d`)
- **Step / Hypothesis:** Both `vitaquake3` and `boom3` crashed with `SIGSEGV` inside `strlen(NULL)` during `gl2_init()`. Both request `RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT`.
- **What We Tried:** Traced `src/gfx/drivers_context/qnx_ctx.c` initialization order and added lazy creation of `egl.hw_ctx` sharing `egl.ctx` inside `gfx_ctx_qnx_bind_hw_render(true)` (with fallback to `egl.ctx` if shared context creation fails).
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`032cb680d`, 2026-12-24):** `gfx_ctx_qnx_init()` created `egl.ctx` and `egl.surf` before `video_driver.c` invoked `bind_hw_render(true)`, leaving `egl.hw_ctx == NULL`. Calling `egl_bind_hw_render(true)` then passed `EGL_NO_CONTEXT` to `eglMakeCurrent()`, unbinding GL before RetroArch's `gl2_init()` called `glGetString()` -> `NULL` -> `strlen(NULL)`. Lazy `hw_ctx` allocation fixed `vitaquake3` immediately (`30–34 FPS`, `flo_fix_quake3.png`) and unblocked `boom3` Layer 0.

### 3.2 `re3` & `revc` GLSL ES 3.00 Link Crash (`b4aa6a4c3`)
- **Step / Hypothesis:** `re3` (GTA III) and `revc` (Vice City) failed shader linking under Mesa Freedreno GLES3 with precision mismatch errors on `u_alphaRef`, `u_fogData`, and `u_fogColor`.
- **What We Tried:** Audited `cores-src/{re3,revc}/vendor/librw/src/gl/shaders/header.{vert,frag}` and `header_{vs,fs}.inc`, and qualified `u_alphaRef`, `u_fogData`, and `u_fogColor` with `highp` under `#ifdef GL_ES` in both vertex and fragment headers.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`b4aa6a4c3`, 2026-12-24):** Under `#version 300 es`, `librw` injects `precision highp float;` in vertex shaders and `precision mediump float;` in fragment shaders. Unqualified shared uniforms therefore resolved to `highp` in VS and `mediump` in FS, violating strict Mesa GLSL ES 3.00 cross-stage link rules. Matching `highp` unblocked both games cleanly (`re3` `38–43 FPS` `flo_fix_gta3.png`, `revc` `42–48 FPS` `flo_fix_gtavc.png`, zero shader errors).

### 3.3 `xash3d` (Half-Life 1) `missing essential exports` (`c3bba4374`)
- **Step / Hypothesis:** `xash3d` aborted at startup with `Host_ErrorInit: missing essential exports` inside `CL_LoadProgs()`.
- **What We Tried:** Compared `cdll_exports[]` (37 entries) against `s_client_table[]` in [mod_client_bridge.cpp](../../cores-src/xash3d/engine/platform/libretro/mod_client_bridge.cpp) and exported the two missing hooks (`HUD_DrawNormalTriangles` and `HUD_DrawTransparentTriangles`, defined in `hlsdk/cl_dll/tri.cpp`).
- **Outcome:** `WORKED` (menu verified at `32.6 FPS`, `flo_fix_halflife.png`; open follow-up noted on unload)
- **Root Cause & Lesson Learned (`c3bba4374`, 2026-12-24):** Static libretro client bridging omitted two required `cdll_exports[]` triangle callbacks. Exporting them fixed initialization; a separate `CL_Shutdown` `strcasecmp` (`ref=1`) fault on core unload remains open as a follow-up.

### 3.4 `boom3` (Doom 3) Layer 1 — `__qfd_neon_memcpy` `SIGSEGV` at `0x67b70` (`7388f429d`)
- **Step / Hypothesis:** Once `hw_ctx` was fixed, `boom3` crashed during asset load with `SIGSEGV` in `__qfd_neon_memcpy` at offset `0x67b70` while uploading compressed textures.
- **What We Tried:** Inspected [Image_load.cpp](../../cores-src/boom3/neo/renderer/Image_load.cpp) and stopped relabeling raw `.dds` DXT1/DXT3/DXT5 buffers as `GL_COMPRESSED_RGB8_ETC2` (`0x9274`) / ETC1 on GLES. Switched to native `GL_COMPRESSED_*_S3TC_DXT*_EXT` enums (supported by Mesa `fd3` / A320), added mip-loop bounds checks, and updated `BitsForInternalFormat`/`Print`.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`7388f429d`, 2026-12-24):** `Image_load.cpp` passed raw 4 bpp DXT1 `.dds` payloads to Mesa tagged as 8 bpp ETC2 (`0x9274`), causing `glCompressedTexImage2D` / `__qfd_neon_memcpy` to over-read past the end of the heap buffer by 2×. Using native S3TC enums matched payload size to format and eliminated the crash.

### 3.5 `boom3` Layer 2 — Two Hard-Locks Under `QNX_GLES_VER=3` (`8e1732f30`, `8e800c26f`, `7388f429d`)
- **Step / Hypothesis:** After Layer 1, `boom3` under `QNX_GLES_VER=3` hard-locked `flo-wifi` twice—freezing the system and killing `flo_usbd` so even USB reboot failed—requiring physical power-cycles. We investigated OOM, VBO PMEM exhaustion, and two Mesa `fd3` GLES3 IB/cache-flush bugs as possible causes:
  1. **Memory / OOM hypothesis:** Checked `free` memory at 15 s (`1014 MB / 2048 MB` free — ruled out system OOM), and trimmed QNX contiguous PMEM VBO allocations in [VertexCache.cpp](../../cores-src/boom3/neo/renderer/VertexCache.cpp) from `56+ MiB` (`3×8 MiB` ring + `16 MiB` arenas) to `~14 MiB` (`3×2 MiB` + `4 MiB`).
  2. **Mesa `SS_INDIRECT → SS_DIRECT` `HLSQ_FLUSH` hypothesis (`8e1732f30`):** Added [18-qnx-fd3-hlsq-indirect-const-flush.patch](../../tools/qnx-freedreno/patches/18-qnx-fd3-hlsq-indirect-const-flush.patch) so `QFD_SKIP_HLSQ_FLUSH=1` emits `CP_EVENT_WRITE(HLSQ_FLUSH)` whenever a batch transitions within-draw or cross-draw from `CP_LOAD_STATE(SS_INDIRECT)` (UBO const loads via `fd3_emit_const_bo()`) to `SS_DIRECT`.
  3. **Mesa `UCHE_CACHE_INVALIDATE1` end-address bug (`8e800c26f`):** Fixed `fd3_buffer_upload()` in [fd3_fast_clear.c](../../tools/qnx-freedreno/mesa-overlay/gallium/a3xx/fd3_fast_clear.c), which was writing a byte count (`inv_size`) instead of `inv_end = start + size - 1` (with `OPCODE(INVALIDATE)` and a 28-bit `256 MiB` range fallback to `fd3_emit_cache_flush()`) into `REG_A3XX_UCHE_CACHE_INVALIDATE1_REG` (`0x0ea1`).
  4. **Isolating GLES3 UBO/`BaseVertex` vs GLES2 (`7388f429d`):** Tested `boom3` on `QNX_GLES_VER=3` with `QFD_GLTHREAD=0` (and both Mesa fixes above) vs `QNX_GLES_VER=2` (`BOOM3_GLSL_ES2_RENDERER`).
- **Outcome:**
  - Mesa `HLSQ_FLUSH` & `UCHE_CACHE_INVALIDATE1` fixes: `WORKED` (correctness fixes verified `23/23` `qnx_gles2_bench` PASS)
  - `QNX_GLES_VER=3` (`QFD_GLTHREAD=0`): `LOCKED UP` (still hard-locked A320)
  - `QNX_GLES_VER=2` A/B (`7388f429d`): `WORKED` (`58.99 FPS` menu / Mars globe / `mars_city1` loader, clean exit with `QFD_GLTHREAD=1`)
- **Root Cause & Lesson Learned (`8e1732f30`, `8e800c26f`, `7388f429d`, 2026-12-24):** Even with OOM ruled out, PMEM trimmed, `SS_INDIRECT` flushes fixed, `UCHE_CACHE_INVALIDATE1` fixed, and `QFD_GLTHREAD=0`, `QNX_GLES_VER=3` still hung Adreno 320, proving the hang is isolated to `boom3`'s GLES3 UBO / `glDrawElementsBaseVertex` path. Defaulting `QNX_GLES_VER=2` in `build.sh` kept full GLSL lighting, shadows, and native S3TC `.dds` while eliminating the GPU hang.

### 3.6 `boom3` Layer 3 — `23.55 FPS`, `800×375` Scissor Clipping, `170 s` Load & 91% GPU Bound (`04a52ea0d`)
- **Step / Hypothesis:** Once in-game (`map game/mars_city1`), `boom3` ran at only `23.55 FPS` (`flo_boom3_mars_3d.png`), took `~170 s` to load `mars_city1`, and clipped the frontend presentation.
- **What We Tried:**
  1. Skipped `RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT` on `__QNX__` in [libretro.cpp](../../cores-src/boom3/neo/sys/libretro/libretro.cpp), and explicitly reset `GL_SCISSOR_TEST`, `GL_DEPTH_TEST`, `GL_STENCIL_TEST`, `GL_CULL_FACE`, and `glColorMask(GL_TRUE, ...)` after `glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL)`.
  2. Detected `GL_OES_texture_npot` on GLES2 in [RenderSystem_init.cpp](../../cores-src/boom3/neo/renderer/RenderSystem_init.cpp), defaulted `r_usePhong=0` (Blinn-Phong disabled) and `image_filter` to `GL_LINEAR_MIPMAP_NEAREST` in [Image_init.cpp](../../cores-src/boom3/neo/renderer/Image_init.cpp) / [Common.cpp](../../cores-src/boom3/neo/framework/Common.cpp), added missing `BitsForInternalFormat()` formats (`GL_RGBA`/`RGB`/`ALPHA`/`LUMINANCE`/`LUMINANCE_ALPHA`), and removed per-mip `qglGetIntegerv(GL_UNPACK_ALIGNMENT)` sync stalls in [Image_load.cpp](../../cores-src/boom3/neo/renderer/Image_load.cpp).
  3. Evaluated `-DHAVE_MMAP` to speed up `.pk4` reads, and profiled runtime with `QFD_PERF` (and noted `libra_sigprof.so` interaction).
- **Outcome:** `WORKED` (`front` `6.38–8.07 ms → 0.000–0.008 ms`; unclipped `1024×480` `flo_boom3_opt_full.png`; `~170 s → 109 s` load; `-DHAVE_MMAP` intentionally avoided)
- **Root Cause & Lesson Learned (`04a52ea0d`, 2026-12-24):**
  - `SET_HW_SHARED_CONTEXT` triggered 2×/frame `eglMakeCurrent` + `_mesa_glthread_finish` stalls (`6.38–8.07 ms` in `front`); skipping it on QNX dropped `front` to `0.000–0.008 ms`.
  - Live screenshots immediately revealed bottom-left `800×375` clipping because `boom3`'s `qglEnable(GL_SCISSOR_TEST)` bypassed `glsm` state tracking, leaving scissor enabled when RetroArch presented the `1024×480` quad.
  - Hardcoding NPOT false padded `_currentRender` to `1024×512`, `r_usePhong=1` hammered A320's quarter-rate SFU (`pow`/`normalize`), and per-mip `glGetIntegerv` forced `glthread` sync stalls on every mipmap upload (`~170 s → 109 s`).
  - Intentionally kept `-DHAVE_MMAP` disabled/avoided in QNX builds: `rzip.cpp` keeps all `1.55 GB` of `.pk4` archives mapped simultaneously, colliding with the `0x28000000+` `/dev/mem` GSL/PMEM VA arena on 32-bit QNX.
  - `QFD_PERF` proved `mars_city1` is **91% Adreno 320 GPU-bound** (`wait=911 ms/s`). *(Also noted that running `libra_sigprof.so` alongside `boom3`'s disconnect/teardown path requires clean `SIGPROF` teardown discipline.)*

---

## Phase 4 — `flo_dsi_mirror` / Swapchain Bottleneck (`qnx_swap_bench` & Handback)

### 4.1 Isolating `screen_wait_vsync()` Blocking (`video_vsync=true` vs `false`)
- **Step / Hypothesis:** Determine whether choppy `zelda3` audio/video (`39.6–42.1 FPS`, `QSA conceal=100`) came from RetroArch, Mesa, or `flo_dsi_mirror` / `screen_wait_vsync()`.
- **What We Tried:** A/B tested `zelda3` on `flo-wifi` with `video_vsync = "true"` vs `"false"` and inspected `vsync_timeouts` and QSA counters.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned:** With `video_vsync = "true"`, `zelda3` ran at `~42.1 FPS` with `conceal=100`; flipping `video_vsync = "false"` immediately jumped `zelda3` to **`60.0 FPS`** audio-synced (`conceal=0`, `swap=1.5–2.1 ms`) while `/dev/shmem/flo_fps` still dropped to `~38–42 FPS`. `screen_wait_vsync()` was returning `0` (`vsync_timeouts=0`) after blocking `18–24 ms`, proving the bottleneck lived downstream in `flo_dsi_mirror` / `libhaldisplay_asic_AF.so`.

### 4.2 Standalone `qnx_swap_bench` + `ClockCycles()` + `/dev/shmem/flo_fps` + `pcm-ready` Keepalive (`838d19456`, `8501599c3`, `5d86bd68e`)
- **Step / Hypothesis:** Build a zero-RetroArch, zero-audio EGL/GLES2 swapchain benchmark (`qnx_swap_bench`) to hand off a clean reproducer to the `flo_dsi_mirror` owner.
- **What We Tried:**
  1. Built [qnx_swap_bench.c](../../tools/qnx-swap-bench/qnx_swap_bench.c) (`838d19456`) with 8 swapchain modes (`novsync`, `screen-vsync`, `egl-vsync`, `adaptive`, `paced-60`, `low-30`, `low-30-vsync`, `low-20`, `sweep`), dual sweeping bars, parity corner blocks, and 5×7 GLES2 HUD.
  2. Initial `CLOCK_MONOTONIC` timing quantized to `1.007 ms` QNX ticks → upgraded to sub-µs QNX `ClockCycles()` normalized with Q32 shift against `SYSPAGE_ENTRY(qtime)->cycles_per_sec`.
  3. `/dev/shmem/flo_fps` evolved from a plain number to structured `FPS` / `frames` / `posts` / `reprog` / `to` strings → added a structured `flo_fps_sample` parser with plain-number fallback.
  4. Added turnkey [run-swap-bench.sh](../../tools/qnx-swap-bench/run-swap-bench.sh) (`8501599c3`) and documented [FLO_MIRROR_HANDOVER.md](../../tools/qnx-swap-bench/FLO_MIRROR_HANDOVER.md) (`2693c155e`). After handback testing hit `RaControlServer`'s ~10 s timeout during `--seconds 10` sweeps, added a `pcm-ready` keepalive after `enter-nolaunch` (`5d86bd68e`).
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`838d19456`, `8501599c3`, `5d86bd68e`, 2026-12-24):** `qnx_swap_bench` cleanly reproduced all three `flo_dsi_mirror` anomalies without RetroArch: `screen-vsync` blocked `18.0–20.4 ms` (`52.05 FPS`, mirror `39.45 Hz`), `novsync` hit `31.07 ms` max stalls and dragged mirror to `26.74 Hz`, and `egl-vsync` (`SWAP_INTERVAL=1`) ignored pacing at `116.29 FPS`.

### 4.3 Post-Handover Verification After `mhi2q-nexus7` `2d0ac1c` (`5d86bd68e`)
- **Step / Hypothesis:** Re-verify real RetroArch cores with default `video_vsync = "true"` after flashing `mhi2q-nexus7` commit `2d0ac1c` (`libflo_vsync_shim.so` + zero-copy `flo_dsi_mirror`).
- **What We Tried:** Re-ran `qnx_swap_bench` and live RetroArch `zelda3`, native `wipeout`, `tyrquake`, and `boom3` with `video_vsync = "true"`.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`5d86bd68e`, 2026-12-24):** `screen-vsync` jumped to `59.87 FPS`, `adaptive` to `59.94 FPS`, and `novsync` to `60.0 FPS` (`100%` mirror capture). In RetroArch with `video_vsync = "true"`, **`zelda3`** hit **`58.0–60.3 FPS`** (`59.8 FPS` in `/dev/shmem/flo_fps`, **`QSA conceal=0`**), native **`wipeout`** hit **`61.4–62.1 FPS`** (`57.0 FPS` mirror, **`conceal=0`**), and `tyrquake` stayed **`conceal=0`** (`53.9 FPS` mirror).

---

## Phase 5 — Black Squares Investigation, Android `V@127.0` Shim & 3-Way Stress Matrix

### 5.1 Non-Destructive `RA_GL_LIB_DIR` Override (`be78e228c`)
- **Step / Hypothesis:** Enable instant A/B testing between Mesa `fd3` and the Android `V@127.0` shim on `flo-wifi` without overwriting `/mnt/app/root/retroarch/lib`.
- **What We Tried:** Added optional `RA_GL_LIB_DIR` prefixing in [pkg/ra.sh](../../pkg/ra.sh) (synced to `build/mnt_app/root/retroarch/ra.sh`), read from `$RA_MEDIA/config/ra_env.sh` or `/tmp/ra_env.sh`.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`be78e228c`, 2026-12-25):** Clean driver switching via `RA_GL_LIB_DIR` eliminated manual `/mnt/app` copies and made A/B bisection repeatable.

### 5.2 `revc` (`SIGSEGV ip=0`) & `vitaquake3` (`Missing glActiveTexture`) on Android `V@127.0` (`3cbb1a6a5`)
- **Step / Hypothesis:** Launching `revc` and `vitaquake3` against the Android `V@127.0` shim failed immediately (`revc` `SIGSEGV` at `ip=0`; `vitaquake3` `Missing glActiveTexture`) even though both worked on Mesa.
- **What We Tried:** Checked `eglQueryString(EGL_EXTENSIONS)` on Android `V@127.0` `libEGL_adreno.so` and added an `android_elf_dlsym(g_dso_gles2 / g_dso_egl)` fallback inside `wrap_eglGetProcAddress()` in [adreno_wrapper.c](../../tools/qnx-adreno-shim/adreno_wrapper.c).
- **Outcome:** `WORKED` (`357/357` host import tests + ASan/UBSan PASS; `revc` launched live on `flo-wifi`)
- **Root Cause & Lesson Learned (`3cbb1a6a5`, 2026-12-25):** Android `V@127.0` `libEGL_adreno.so` does not advertise `EGL_KHR_get_all_proc_addresses`, so `eglGetProcAddress()` returns `NULL` for core GLES2/3 and EGL 1.4 entrypoints. Libretro cores (like `revc`/`re3`/`vitaquake3`) resolve core GL functions via `eglGetProcAddress()`. Falling back to `android_elf_dlsym()` resolved all core symbols cleanly.

### 5.3 GTA III New Game Black Squares on `V@127.0` → `--mode stress` + 3-Way Matrix (`f8596ea56`, `d5c733d66`)
- **Step / Hypothesis:** Even after `wrap_eglGetProcAddress` was fixed, starting a GTA III (`re3`) New Game on Android `V@127.0` still showed black squares/corrupted geometry, and we needed to isolate driver/GSL faults from display/mirror artifacts across Mesa, Android `V@127.0`, and stock QNX Adreno.
- **What We Tried:**
  1. Extended [qnx_swap_bench.c](../../tools/qnx-swap-bench/qnx_swap_bench.c) with `--mode stress` (offscreen `1024×480` `GL_DEPTH24_STENCIL8_OES` FBO, rotating `--stress-mb` `512×512` RGBA texture + VBO pool, `--stress-churn-every` delete/recreate churn, 12 dual-texture ALU passes, `glGetError()`, `/dev/shmem/flo_fps` correlation) and added `--driver mesa|adreno|stock` to `run-swap-bench.sh` (`f8596ea56`), paired with live `sloginfo -w` streaming.
  2. Ran `--mode stress` across all 3 drivers and captured screenshots.
- **Outcome:** `WORKED` (smoking guns isolated; `V@127.0` memdesc bug fixed in `d5c733d66`)
- **Root Cause & Lesson Learned (`f8596ea56`, `d5c733d66`, 2026-12-25):** Live `sloginfo -w` + 3-way stress exposed **three distinct issues**:
  1. **Smoking Gun #1 (`V@127.0` `gsl_shim.c` PMEM/SMMU corruption):** `android_to_qnx_md()` reconstructed `q->flags = 0x040c0000` directly into `+0x18` (`kva`) of the 32-byte `qnx_gsl_memdesc32_t` (`+0x14 priv`, `+0x18 kva`, `+0x1c qflags`). Every `gsl_memory_free_pure` and `gsl_command_freememontimestamp` therefore failed `kgsl_pers_smmu_unmap_pt` (`status=95`) / `cannot find va 40c0000`, producing **345 KGSL/SMMU errors** and leaking **~240 MB** of PMEM in 45 s. Caching every allocated 32-byte `qnx_gsl_memdesc32_t` verbatim in a mutex-guarded 4096-bucket hash table in [gsl_shim.c](../../tools/qnx-adreno-shim/gsl_shim.c) (`d5c733d66`, with ASan+UBSan regression test in [test_host_logic.c](../../tools/qnx-adreno-shim/test_host_logic.c)) dropped 45 s 64 MB/24-pass fast-churn KGSL/SMMU errors **`345 → 0`** and free RAM **`1206 MB → 1206 MB` (`0 MB` leak)**.
  2. **Smoking Gun #2 (Mirror jitter & `mdp=0x85, dsi=0x5` is independent of Mesa/shim):** Backwards/forwards frame jitter, `~55%` `flo_mirror` capture, and `mdp=0x85, dsi=0x5` reproduced identically under **stock QNX Adreno** (`--driver stock --mode stress`, `25.77 FPS`), proving that artifact lives in `flo_dsi_mirror` / `displaymanager`, not Mesa or `qnx-adreno-shim`.
  3. **Screenshot tool hazard on `flo-wifi`:** Invoking `/mnt/app/armle/usr/bin/screenshot` repeatedly crashed `/proc/boot/screen` inside `screen-debug.so@win_stat_ext+0x3df0` on `flo-wifi`. Use `QFD_DUMP_BMP` when capturing on `flo-wifi` if `screen-debug.so` faults.

---

## Phase 6 — Finishing Mesa `a3xx` `TILE_4X4` Tiling + `QFD_UCHE_PAD` + NEON Swizzler

### 6.1 Isolating Mesa's `11.18 FPS` vs `V@127.0` `31.53 FPS` Stress Gap (`IR3_SHADER_DEBUG` & `ttile` Probe)
- **Step / Hypothesis:** On `--mode stress`, Mesa (`11.12–11.18 FPS`) trailed Android `V@127.0` (`31.53 FPS`) and stock QNX (`25.77 FPS`) by nearly 3×. Initial suspicion fell on the `ir3` shader compiler emitting weaker ALU/sampling code than `V@127.0`.
- **What We Tried:** Dumped compiled stress shaders via `IR3_SHADER_DEBUG=vs,fs`, then tested `FD_MESA_DEBUG=ttile` on `--mode stress` and `qnx_gles2_bench`.
- **Outcome:** `PARTIAL` (hypothesis disproved; **3 upstream `a3xx` `ttile` bugs exposed**, jumping straight to `29.10 FPS`!)
- **Root Cause & Lesson Learned:** `IR3_SHADER_DEBUG=vs,fs` proved `ir3` was *already* emitting optimal 55-instruction `FOUR_QUADS` FP16 code with native `sin`/`cos` SFU ops and `sam.f16`. Turning on raw `FD_MESA_DEBUG=ttile` immediately jumped `--mode stress` from `11.18 FPS` to **`29.10 FPS` (+160%)**, proving the entire 2.8× deficit was **linear texture layout + 2048-byte UCHE cache-set aliasing**, not shader codegen. However, upstream `a3xx` `ttile` failed in three places:
  1. **Garbled `512×8` HUD & diagonal `1024×480` wrap:** `TPL1`, `RB_MRT`, and `RB_COPY_DEST` emitted `1×` linear `pitch_bytes` instead of the `4×` microtile-band stride (and `PITCHALIGN + 2`) required by Adreno 320.
  2. **`upload_4mb` `11.1×` regression (`3.38 → 37.43 ms`):** Upstream lacked a CPU `TILE_4X4` swizzler, forcing slow 3D `u_blitter` staging blits on every texture upload.
  3. **WipEout Pure hang + VRAM bloat:** Upstream illegally tiled `<8×8`, 1D, 3D, and compressed/16bpp edge cases and PoT-bloated tiled slice heights.

### 6.2 Completing A320 `TILE_4X4` Contract, `QFD_UCHE_PAD`, & NEON Swizzler (`fd3e3ea6f`)
- **Step / Hypothesis:** Implement the exact Adreno 320 `TILE_4X4` hardware register contract, 2048-byte UCHE stride-aliasing padding (`QFD_UCHE_PAD`), and a NEON write-combined CPU swizzler.
- **What We Tried:** Created [19-qnx-fd3-a3xx-tile4x4-and-neon-swizzle.patch](../../tools/qnx-freedreno/patches/19-qnx-fd3-a3xx-tile4x4-and-neon-swizzle.patch) and [fd3_tile_neon.c](../../tools/qnx-freedreno/mesa-overlay/gallium/a3xx/fd3_tile_neon.c) / [fd3_tile_neon.h](../../tools/qnx-freedreno/mesa-overlay/gallium/a3xx/fd3_tile_neon.h):
  1. Emitted `4 * pitch_bytes` and `PITCHALIGN + 2` in `fd3_texture.c`, `fd3_emit.c` (`fd3_emit_gmem_restore_tex`), and `fd3_gmem.c` (`emit_mrt`, `emit_gmem2mem_surf`).
  2. Enforced A320 tile eligibility in `fd3_resource.c` (`2D`/`2D_ARRAY`/`CUBE`/`RECT` only, `w,h >= 8`, `cpp` in `{1, 2, 4}`, non-compressed, non-scanout/linear, `<= 2 MiB` band limit) and tight `align(h, 4)` height (`QFD_TTILE_TIGHT_H=1`).
  3. Added 128-byte-step stride padding (`QFD_UCHE_PAD`) in `setup_slices()` (`04-qnx-a3xx-perf-and-workarounds.patch`) to break 2048-byte (`0x800`) UCHE cache-set and DRAM-bank conflicts on PoT widths.
  4. Wired `fd3_tile_neon` (pure-integer scalar loops for `<16` tiles / `1 bpp` / unaligned edges to avoid lazy-VFP `#UND` traps, plus `QFD_NOINLINE` NEON 64B WC bursts for `4 bpp` / `2 bpp`) into `fd_texture_subdata()` and `transfer_map()`/`unmap()`.
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`fd3e3ea6f`, 2026-12-25):**
  - [test_tile4x4.c](../../tools/qnx-freedreno/test_tile4x4.c) passed **26,460 / 26,460** tests under QEMU QNX 6.5.
  - `qnx_gles2_bench` `upload_4mb` dropped **`37.43 → 3.63 ms`** (`1155 MB/s`, later measured `3.55 ms` / `1182 MB/s` — faster than `V@127.0`'s `4.39 ms`); `ppsspp_like` dropped `12.04 → 11.47 ms`.
  - `qnx_swap_bench --mode stress` climbed **`11.12 → 25.83 FPS`** (`QFD_TTILE=1`) → **`31.22 FPS`** (`QFD_TTILE=1 QFD_UCHE_PAD=1`, **+181% / 2.81×**).
  - Visual screenshots confirmed razor-sharp `512×8` HUD (`flo_mesa_tile4x4_stress.png`) and clean WipEout Pure `.state3` (`flo_mesa_tile4x4_wipeout.png`, no hang).

### 6.3 Broader `dEQP-GLES2` Suite Catches 7 `WXYZ` Tiled Swap Regressions (`30ed0f54f`)
- **Step / Hypothesis:** Although the initial 56 `dEQP-GLES2` checks passed, run the broader 112-test `dEQP-GLES2` conformance suite across texture formats, mipmaps, and FBO clears under `QFD_TTILE=1 QFD_UCHE_PAD=1`.
- **What We Tried:** Executed 112 `dEQP-GLES2` tests on `flo-wifi`, isolated **7 failures** (`basic_texsubimage2d.{rgb565,rgba5551}_{2d,cube}` and `fbo.render.color_clear.tex2d_bgra*`), and removed the `tile_mode ? WZYX` override in `fd3_gmem.c` (`emit_mrt`, `emit_gmem2mem_surf`) and [fd3_fast_clear.c](../../tools/qnx-freedreno/mesa-overlay/gallium/a3xx/fd3_fast_clear.c) (`emit_subpass_clears`) so all tiled formats use `fd3_pipe2swap(format)`.
- **Outcome:** `REGRESSED` → `WORKED` after fix
- **Root Cause & Lesson Learned (`30ed0f54f`, 2026-12-25):** Overriding `WXYZ` formats (`B5G6R5`, `B5G5R5A1`, `B8G8R8A8`) with `WZYX` when `tile_mode != 0` mismatched `TPL1` and CPU `TILE_4X4` swizzle order. Using `fd3_pipe2swap(format)` uniformly fixed all 7 failures: **112 / 112 `dEQP-GLES2` PASS (0 Fail)**. Live 6-game verification passed cleanly with 0 KGSL/GPU errors: God of War `.state4` **`24.3 → 26.9 VPS`**, GTA III `60.00 FPS`, GTA VC `58.90 FPS`, Quake III `46.55 FPS`, SM64 `44.63 FPS`, and Doom 3 clean.

### 6.4 Defaulting `QFD_TTILE=1` & `QFD_UCHE_PAD=1` ON (`7eb8d4f8e`, `8f16dfaca`)
- **Step / Hypothesis:** Enable `QFD_TTILE=1` and `QFD_UCHE_PAD=1` by default on QNX 6.5 (retaining `=0` runtime opt-outs), switch `flo-wifi` back to default Mesa, and verify out-of-the-box performance with zero env overrides.
- **What We Tried:** Updated `04-qnx-a3xx-perf-and-workarounds.patch` and `19-qnx-fd3-a3xx-tile4x4-and-neon-swizzle.patch` defaults (`7eb8d4f8e`), ran `qnx-check-so`, QEMU `dlopen(RTLD_NOW)`, live `qnx_swap_bench --mode stress`, and `ra.sh` Ozone smoke test, and encoded invariants into docs and skills (`8f16dfaca`).
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`7eb8d4f8e`, `8f16dfaca`, 2026-12-25):** Out-of-the-box Mesa `fd3` with zero env overrides hit **`31.93 FPS`** (`gl_err=0x0`) on `--mode stress`—up **+187%** from `11.12 FPS` linear, beating stock QNX Adreno (`25.77 FPS`) by **+24%**, and matching/beating Android `V@127.0` (`31.53 FPS`) with full conformance and zero PMEM leaks.

---

## Phase 7 — Full 108-Commit Branch Audit & Cross-Stack Hardening (`5f50bd263`..`bb75d8f26`)

### 7.1 Auditing `374055f965..df6de36b1` Across Mesa, RetroArch, Cores, Shims, and Build/Ops
- **Step / Hypothesis:** Before continuing optimization, audit the entire diverged branch (`108` commits) across five tracks (Mesa `fd3`, RetroArch QNX frontend/audio, libretro cores, Android `V@127.0` shim/profiler/swap-bench, and build/packaging/ops) to catch silent regressions, ABI/signal hazards, and inadvertent foot-guns.
- **What We Tried:** Fixed and rebuilt all five tracks, audited every binary with `qnx-check-so` + QEMU `dlopen(RTLD_NOW)` + host ASan/UBSan, deployed to `flo-wifi`, and ran unified live conformance + visual verification:
  1. **Mesa `fd3` (`5f50bd263`):** Defaulted `QFD_NO_ERROR=0` and `QFD_TIGHT_MIPADDR=0` (opt-in `=1`); drained `glthread` and unbound `st_api`/`glapi` in `qnx_egl_Terminate()`; added full `fd3_gmem_fits()` checks (`tile_max_w=992`, `tile_max_h`, MSAA, 16 KiB per-attachment alignment) and a `0×0` FBO guard; gated `ir3_cp` A6xx constant demotion on `compiler->gen >= 6`; enabled stale single-file shader cache pruning across driver rebuilds and guarded unsigned `time_t` subtraction when RTC `< 1980`.
  2. **RetroArch QNX frontend & audio (`98a19ec2a`):** Destroyed `qnx->native_window` in `gfx_ctx_qnx_destroy()` (stopping 3-buffer Screen leaks on core switch); returned `!qnx_lifecycle_paused` in `gfx_ctx_qnx_has_focus()` (stopping 100% CPU menu spin on `SIGUSR1`); reset `screen_vsync_failed` on pause/resume; preserved latched `qnx_lifecycle_quit` across `egl_destroy()`; fixed frame-0 skip on the first non-unity multichannel chunk in `qnx_qsa.c` and declined `SET_AUDIO_CALLBACK`/`audio_init_thread` while multichannel is active.
  3. **Cores (`d8ee6fabe`):**
     - `ppsspp`: fixed missing `* bpp` in `DoBlockTransfer` byte-span checks and masked `src`/`dst` with `0x3FFFFFFF` in `srcDstOverlap`.
     - `re3`/`revc`: packed `u_boneMatrices[64]` as `vec4[192]` (3 affine rows, fitting A320's 256 `GL_MAX_VERTEX_UNIFORM_VECTORS` limit without UBOs), added NULL shader & `!m_bSpritesLoaded` teardown guards (eliminating exit `SIGSEGV`), and added `src/extras/shaders/obj/*.inc` generation rules in both `Makefile.libretro` files.
     - `boom3`: defaulted `QNX_GLES_VER ?= 2` in `neo/Makefile`, reset `GL_POLYGON_OFFSET_FILL`/`glDepthMask`/VBO bindings on unbind, and wrapped uncompressed DDS uploads in `GL_UNPACK_ALIGNMENT 1 -> 4`.
     - `xash3d`: removed premature `GL_ClearExtensions()` before `R_Shutdown()` and NULL-checked `pfnShutdown`.
     - `mupen64plus_next` & `pcsx_rearmed`: masked async/RT signals around worker thread creation (preserving synchronous fault signals) and configured `CLOCK_MONOTONIC` condvars.
  4. **Android `V@127.0` shim, profiler & swap-bench (`d21f777fc`):** Unpinned default `QFD_{GL,SUBQ,SWAP}_CPU=-1`; serialized `sub_set_swap_interval` against `swap_in_progress` + added `FRONT_BUFFER` guards; preserved synchronous fault signals across all 4 `sigfillset` sites; refcounted `gsl_library_open`/`close` teardown (`g_gsl_lib_refcount`); guarded `#ifdef SA_RESTART` (omitted on QNX 6.5) + added clean join/unmap destructor in [ra_sigprof.c](../../tools/qnx-profiler/ra_sigprof.c); replaced `eval` with POSIX `set --` and added `/ramdisk/adreno_v127` fallback in [run-swap-bench.sh](../../tools/qnx-swap-bench/run-swap-bench.sh).
  5. **Build, packaging & ops (`bb75d8f26`):** Fixed outer `QNX_GLES_VER="${QNX_GLES_VER:-2}"` default in `build.sh`/`tools/build-boom3.sh`; preserved tracked `sm64ex_libretro.info` when `SM64_BASEROM` is unset; switched no-SD `RA_VOLATILE_DIR` to `/ramdisk/retroarch` (since `/tmp` is flat) and removed trailing `:` in `LD_LIBRARY_PATH`; expanded `.gitignore` and cleaned stale `mmi-ops`/README references.
- **Outcome:** `WORKED` (caught and fixed one subtle bug during Track 4 live verify — see Step 7.2)
- **Root Cause & Lesson Learned (`5f50bd263`..`bb75d8f26`, 2026-12-25):**
  - Live Mesa verification: `qnx_gles2_bench` **23/23 PASS** (`draw_1000=4.467 ms`, `upload_4mb=4.544 ms`), `--driver mesa --mode stress` **`31.96 FPS`** (`gl_err=0x0`), `dEQP-GLES2` **94/94 PASS** (including `negative_api.buffer.*` 19/19 enabled by `QFD_NO_ERROR=0` and `add.mediump_*` 40/40).
  - Live Android `V@127.0` verification: ASan+UBSan **5/5 PASS (0 leaks)**, `--driver adreno --mode stress` **`31.91 FPS`** (`gl_err=0x0`, **0 KGSL/SMMU errors**).
  - Live visual screenshots clean: GTA VC `59.07 FPS` + **0 exit SIGSEGV** (`flo_audit_revc.png`), GoW `.state4` (`flo_audit_gow.png`), Doom 3 `58.99 FPS` (`flo_audit_boom3.png`).

### 7.2 `qnx-adreno-shim` Lazy `gsl_subq_start()` Clobbered Active Context (`d21f777fc`)
- **Step / Hypothesis:** Initial Track 4 live test of `--driver adreno --mode stress` failed `issueib_sync` with `rc=-5` (`next client ts 0 must be greater than current ts 0`).
- **What We Tried:** Traced `gsl_subq_start()` vs `shim_gsl_context_create()` in [gsl_shim.c](../../tools/qnx-adreno-shim/gsl_shim.c) and removed `memset(g_subq.ctxs, 0, ...)` from lazy `gsl_subq_start()`, moving cleanup strictly to refcounted `shim_gsl_library_close()`.
- **Outcome:** `FAILED` → `WORKED` after fix
- **Root Cause & Lesson Learned (`d21f777fc`, 2026-12-25):** `shim_gsl_context_create()` registered `ctx 5` before the first submission lazily started the subq worker; `gsl_subq_start()` then zeroed `g_subq.ctxs`, wiping `ctx 5`'s timestamp counter back to `0`. Removing the lazy `memset` and guarding teardown with `g_gsl_lib_refcount` restored `31.91 FPS` with `0` KGSL/SMMU errors.

---

## Phase 8 — Real In-Game Performance Iteration (`wipeout`, `sm64ex`, `re3`/`revc`, `boom3`) & Black Squares Forensic Root-Cause

### 8.1 Scripted In-Game Automation (`QNP1` UDP NetPad + Muted Benchmarks)
- **Step / Hypothesis:** Menu FPS (`59 FPS`) hid severe in-game bottlenecks across `wipeout-rewrite`, `sm64ex`, `re3` (GTA III), `revc` (GTA VC), and `boom3` (Doom 3). Establish reproducible, **muted** (`audio_mute_enable = "true"`) in-game 3D benchmarks driven automatically from Linux.
- **What We Tried:** Built a Python `QNP1` UDP sender targeting `RA_QNX_NETPAD_PORT=55400` (`src/input/drivers_joypad/qnx_netpad.c`) to navigate menus, skip cutscenes, and steer/move in-game, plus a temporary `autoexec.cfg` (`map game/mars_city1`) for Doom 3. Captured real in-game baselines on `flo-wifi` (including after the Nexus 7 boot-image update moving telemetry to `/dev/flo/{fps,thermal,key_cmd,power}` with sustained `state=0` `1512/1134/400 MHz` clocks).
- **Outcome:** `WORKED` (in-game baselines exposed massive gaps: `wipeout-rewrite` Altima VII `5.0–5.9 FPS` display / `32.07` OSD; `sm64ex` Courtyard `11.0–19.0` display / `32.5–40.7` OSD; `re3` Callahan Bridge `16.44–16.79 FPS`; `revc` Ocean Beach `28.2–30.0 FPS`; `boom3` `mars_city1` `23.25` at `state=1` / `32.73` OSD at `state=0`)
- **Root Cause & Lesson Learned (2026-12-25):** Menu benchmarks dramatically understate real GL/driver load; scripted `QNP1` UDP control + hardware screenshots + `FD_MESA_DEBUG=bstat` + `libra_sigprof.so` + `QFD_PERF_STATS=1` enabled deterministic apples-to-apples in-game profiling. *(Also noted `boom3` `map game/admin` hit a `SIGSEGV` at `ip=f9561294` after `PrintWarnings()` — open follow-up.)*

### 8.2 `wipeout-rewrite` 10× Speedup — Un-Orphaned Ring VBO Triggering `92.8%` CPU WC Readbacks (`ca37126ee`)
- **Step / Hypothesis:** Profile `wipeout-rewrite` actually racing on Altima VII (`5.0–5.9 FPS` real display) with `libra_sigprof.so` + `FD_MESA_DEBUG=bstat` to find why a 1995 PS1 port crawled.
- **What We Tried:**
  1. `ra_sigprof` (`2,329` running samples @ 200 Hz) pinpointed **`92.8%` of total CPU time** (`2,162 / 2,329`) in `libGLESv2.so.1:__qfd_neon_memcpy` called from `util_resource_copy_region` (`fd_try_shadow_resource`).
  2. In [render_gl.c](../../cores-src/wipeout/src/render_gl.c), switched the `16,384`-tri (`1.57 MiB`) ring VBO to `GL_STREAM_DRAW` and added `glBufferData(GL_ARRAY_BUFFER, ..., NULL, GL_STREAM_DRAW)` on ring wrap in `render_flush()`.
  3. Fixed [track.c](../../cores-src/wipeout/src/wipeout/track.c) line 316 comparing linear `cam_dot` against `RENDER_FADEOUT_FAR * RENDER_FADEOUT_FAR` (`4.096e9` — submitting the entire race circuit every frame!) instead of `RENDER_FADEOUT_FAR`.
  4. Switched QNX/GLES2 mipmap filtering to `GL_LINEAR_MIPMAP_NEAREST` with `2.0x` max anisotropy, replaced all `double` literals in `sfx_stereo_mix()` ([sfx.c](../../cores-src/wipeout/src/wipeout/sfx.c), verified 0 `f64` ops via `objdump`), and enabled `-O3` in [Makefile.libretro](../../cores-src/wipeout/Makefile.libretro).
- **Outcome:** `WORKED` (**~10× real display speedup to locked 60 FPS**)
- **Root Cause & Lesson Learned (`ca37126ee`, 2026-12-25):** Because `wipeout` never orphaned its 1.57 MiB ring VBO on wrap, Mesa's `valid_buffer_range` permanently covered `[0..1.57 MiB]`. Every subsequent `glBufferSubData()` saw a busy, valid range and triggered `fd_try_shadow_resource()`, allocating a new 1.57 MiB BO and CPU-copying the entire 1.57 MiB buffer out of **uncacheable Write-Combining (`QFD_WC_REMAP=1`) memory** 50–150× per frame! Orphaning once on wrap resets `valid_buffer_range`, hitting Mesa's `PIPE_MAP_UNSYNCHRONIZED` fast path with zero shadows and zero stalls. Live Altima VII race jumped **`32.07 → 59.78 FPS` OSD** and **`5.0–5.9 → 53.3–58.5 FPS`** on `/dev/flo/fps` (`total=11.5–13.0 ms`, `batch_nondraw: 341 → 0`, `flo_opt_wipeout.png`).

### 8.3 `re3` (GTA III) & `revc` (GTA VC) Pass #1 & Pass #2 — GMEM Resolves, Color Restores, Dual-Pass Alpha, & `librw` Caches (`4e24896ae`)
- **Step / Hypothesis:** Live profiling of `re3` on Callahan Bridge (`16.44 FPS`, `49.5 ms/frame`) showed **`batch_sysmem=873`** and **`batch_restore=1,456` / `6,433`**, with `glthread` saturated in `fd3_emit_state`, `_mesa_update_texture_state`, `rw::gl3::flushUniforms`, and `fd3_emit_vertex_bufs`.
- **What We Tried:**
  1. **Eliminated unconditional / double `glCopyTexSubImage2D` resolves & oversized buffers (Pass #1):** Gated `Idle()` `CPostFX::GetBackBuffer()` + `ScreenDroplets::Render()` on `ScreenDroplets::ms_numDrops > 0` with a per-frame `CPostFX::bBackBufferValid` dedup flag; resized PostFX buffers in `CPostFX::Open()` from `Pow(2, int(log2(1024))+1) = 2048×512` (`8 MiB`) to exact NPOT `1024×480` (`3.75 MiB`) with explicit `rwTEXTUREADDRESSCLAMP`; added `re3_postfx`/`revc_postfx` core options (`simple|normal|off`, defaulting to `simple` and `CMBlur::BlurOn = false` on `__QNX__`).
  2. **Fixed `librw` caches & CPU draw-call churn (Pass #1 & Pass #2):** Fixed inverted cache check (`==` → `!=`) in `setAddressU()`/`setAddressV()` (`gl3device.cpp`), cached `FOGCOLOR`, uploaded only `nBones * 3` `vec4`s in `uploadSkinMatrices()`, capped anisotropy to `2.0f` on `__QNX__`, cached enabled vertex-attrib bitmasks with end-of-frame `flushDisableAttribs()` (deliberately **skipped `RW_GL_USE_VAOS`** after static audit uncovered 4 latent `librw` bugs: `glDeleteBuffers` on VAO, `im2DVao` bound in `im3DTransform`, broken ring `vboOff`, and NULL GLES2 pointers), wired `CRenderer::ms_lodDistScale` from core options, and enabled `-O3`.
  3. **Eliminated main-scene `FD_BUFFER_COLOR` GMEM restores & dual-pass PS2 alpha-test (Pass #2):** Added `rwCAMERACLEARIMAGE` to full-screen clears in `DoRWStuffStartOfFrame_Horizon()`, `DoRWStuffStartOfFrame()` (`Alpha != 0`), `FrontendIdle()`, and full-overwrite `ShadowCamera` passes in `revc`; defaulted `gPS2alphaTest = false` on `__QNX__` (avoiding 2× `drawInst_GSemu()` draws per alpha-tested mesh).
  4. **Isolated remaining `re3` vs `revc` gap (`QFD_PERF_STATS=1`):** Tested `re3_draw_distance = "default"` (`1.2f`) vs `"low"` (`0.8f`).
- **Outcome:** `WORKED`
- **Root Cause & Lesson Learned (`4e24896ae`, 2026-12-25):**
  - **`revc` (Ocean Beach):** Jumped **`30.00 → 44.62 FPS` OSD** and **`28.20 → 41.67 FPS`** real display (`swap=15.9–17.0 ms`, `batch_sysmem=1`, `flo_pass2_revc.png`).
  - **`re3` (Callahan Bridge):** `batch_sysmem` collapsed **`873 → 1`**, `batch_restore` collapsed **111× (`6,433 → 58`, `46.9% → 2.0%`)**, and `batch_total` dropped **4.8× (`13,726 → 2,832`)** (`flo_pass2_re3.png`).
  - **`re3` draw-distance discovery:** Unlike Vice City (`COcclusion`, 350 occluders), GTA III has **no occlusion culling**, so PC `1.2f` draw distance renders `2.25×` the Portland Island area (`wait_ms/sub=20.7 ms`, `15–19 FPS`). Switching `re3_draw_distance = "low"` (`0.8f`, PS2 draw distance) dropped `wait_ms/sub` from `20.7 → 7.9 ms` (`total=17.5–18.8 ms`) and jumped Callahan Bridge straight to **`40.9–45.5 FPS`** — matching `revc`!

### 8.4 `sm64ex` Pass #1 & Pass #2 — Eliminating Per-Draw `glBufferData` BO Churn & Isolating the Remaining `18.5 ms` GPU Limit (`11d6afd86`)
- **Step / Hypothesis:** `sm64ex` ran poorly in-game (`11–19 FPS` display, `32–40` OSD) and previously showed long-run black squares. Audit found `gfx_opengl_draw_triangles()` calling `glBufferData(..., GL_STREAM_DRAW)` on the same VBO on **every single draw call** (~15k–25k BO reallocations/sec + GSL IPCs).
- **What We Tried:**
  1. Replaced per-draw `glBufferData()` in [gfx_opengl.c](../../cores-src/sm64ex/src/pc/gfx/gfx_opengl.c) with a 2 MiB streaming ring VBO (orphan once on wrap + `glBufferSubData`), stride-aligned `glDrawArrays(GL_TRIANGLES, first_vtx, ...)` hoisting `glVertexAttribPointer()` out of the draw loop to shader switches, and cached enabled vertex-attrib masks.
  2. Optimized [gfx_pc.c](../../cores-src/sm64ex/src/pc/gfx/gfx_pc.c) (reciprocal multiplies replacing ~26 float divides/tri, cached per-frame aspect ratio, skipping redundant `G_TEXRECT` viewport flushes, targeted `textures_changed[tile]`, `MAX_CACHED_TEXTURES = 1024`), switched `NODRAWINGDISTANCE` from `1` (960-object pool, zero culling) to `0` with 2× N64 `oDrawingDistance` (`4000`/`8000`) in [spawn_object.c](../../cores-src/sm64ex/src/game/spawn_object.c), and enabled `-O3`.
  3. Ran a muted bottleneck-isolation matrix (`1024×480` vs `640×300`, `vsync` on/off, `QFD_GLTHREAD=1` vs `0`, `sm64ex_framerate=60` vs `30`, `RA_QNX_ADAPTIVE_VSYNC=0`) with `QFD_PERF_STATS=1`.
- **Outcome:** `WORKED` (eliminated BO-churn hazard, locked `30.0 FPS` at 30 Hz, narrowed 60 Hz gap to ~1.8 ms, and isolated the exact remaining GPU bottleneck)
- **Root Cause & Lesson Learned (`11d6afd86`, 2026-12-25):**
  - Steady-state BO allocations dropped to **`0/s`**, `swap` dropped `26.3–27.5 ms → 17.6–18.8 ms` (`QFD_GLTHREAD=0`) / `20.0–21.8 ms` (`QFD_GLTHREAD=1`), and `/dev/flo/fps` rose `14.66 → 20.2–21.3 FPS` (`27.0 FPS` with `RA_QNX_ADAPTIVE_VSYNC=0`, `flo_pass2_sm64.png`). At `sm64ex_framerate = "30"`, it locks at **`30.0 FPS`** with **`4.38 ms` swap** (`sm64_30fps_courtyard.png`).
  - Cutting resolution **2.56×** (`1024×480 → 640×300`) saved only `1.2 ms`, proving `sm64ex` is **not fillrate-bound**; `QFD_PERF_STATS=1` showed **`wait = 18.5–19.4 ms/frame`** (`bo = 115/frame`, `ib = 4/submit`) because SM64 switches across ~26–35 GLSL combiner programs (`HLSQ_FLUSH` + `SPSHADERRESTART` + `SS_INDIRECT` reloads) and ~60 individual texture BOs across 3–6 HW-binned tiles, plus false `rdp.textures_changed` flushes in `gfx_dp_set_tile_size()` and unresolved `Z16` depth on `hw_render_fbo`. Designed a zero-branch 3-archetype shader + false-flush + `glInvalidateFramebuffer(GL_DEPTH_ATTACHMENT)` Pass #3 plan (estimated `-4–7 ms`) to clear the `16.67 ms` 60 Hz bar.

### 8.5 Forensic Root-Cause of the "Black Squares" Crash (`screen-debug.so@win_stat_ext+0x3df0` + `SMMU_MDP4_0`)
- **Step / Hypothesis:** During the `revc` `QFD_PERF_STATS=1` run, the Nexus 7 display exhibited the recurring "black squares" freeze while SSH stayed alive. Capture full live forensics before rebooting to prove once and for all whether black squares come from Mesa/Adreno/RetroArch or the `flo` display stack.
- **What We Tried:** Pulled `/mnt/ota/system/core/screen.core.gz`, `/proc/boot/screen`, `/proc/boot/screen-debug.so`, `/mnt/ota/system/core/postmortem_smmu_mdp4_0.txt`, and `postmortem_smmu_debug.txt` into gitignored `build/forensics/`, and disassembled the exact faulting IP from the core dump registers and linkmap.
- **Outcome:** `WORKED` (**100% definitive root-cause proved**)
- **Root Cause & Lesson Learned (2026-12-25):**
  1. `/proc/boot/screen` (`pid 1122329 tid 28`) crashed with **`SIGSEGV (SEGV_MAPERR)`** at `0x780d62b0` = **`screen-debug.so + 0x62b0`** inside **`win_stat_ext+0x3df0`** (`ldr r4, [r4, #8]` -> `r4 = 0x0`, followed by `ldr r3, [r4, #16]` -> `NULL + 0x10` dereference) after thousands of `wfd_BindSourceToPipelineInternal: ATTACHING A NULL SOURCE TO PIPELINE` warnings during client buffer/window transitions.
  2. This path is invoked when `flo_dsi_mirror` polls `/dev/screen/0/str-1` (served by `screen-debug.so` at ~1,250 Hz) concurrently with window/stream state changes.
  3. The moment `/proc/boot/screen` dies, closing `/dev/smmu/SMMU_MDP4_0/RD_YCbCr` frees page table `PT-0x00d2c5a0` while MDP4 DMA is still scanning out `0x8f700000`, flooding `SMMU_MDP4_0` with continuous Translation/Access faults (`FSR-0x8000000a`, `Faddr-0x8f700000..0x8f7fdde0`), which renders as **black squares** on the panel and freezes all Screen clients.
  4. **Conclusion:** The "black squares" crash is **100% a `flo`-only `flo_dsi_mirror` ↔ `screen-debug.so` race**—not Mesa `fd3`, Android `V@127.0`, RetroArch, SM64, or GTA III/VC—explaining why the exact same visual artifact occurred across all three GPU drivers and multiple unrelated cores.
