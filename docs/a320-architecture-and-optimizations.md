# Mesa Freedreno A320 on Audi MHI2Q (QNX 6.5): Architecture, Optimizations & Bug Postmortems

> **Target Hardware:** Audi MHI2Q Head Unit — Qualcomm APQ8064 (4× 1512 MHz Krait ARMv7, Adreno 320 GPU) running QNX Neutrino 6.5.0.  
> **Pinned Mesa Base:** `479773c7e4264506f2d9ec4bf15c6bf677f0d67a` (Mesa 26.3.0-devel).  
> **Companion RE Docs:** [stock-swapchain-and-qnx-re.md](./stock-swapchain-and-qnx-re.md) · [stock-re-src/README.md](./stock-re-src/README.md) · [tools/qnx-freedreno/README.md](../../tools/qnx-freedreno/README.md)

---

## 1. Performance Summary (WipEout Pure / PPSSPP on Live MHI2Q)

| Milestone | Key Changes | WipEout Pure FPS | Core Time | Swap Time | Visuals |
| :--- | :--- | ---: | ---: | ---: | :--- |
| Initial Mesa bring-up | Sync swap, default pthread mutexes | 19.7 FPS | 27–28 ms | ~15 ms | Clean |
| Stock Qualcomm `OpenGLES20.so` | Reference stock driver on HU | 29.5 FPS | 22.3 ms | ~1.5 ms | Clean |
| Zero-syscall sync + async swap + Fast-Clear (`9bedec6a0`) | `simple_mtx` futex/atomic, `DEFER(4)`/`FLUSH(8)` updater, A320 HW fast-clear, `-mtune=cortex-a15 -mfpu=vfpv3-d16`, binning frag-tex skip | 40–46 FPS | 18–21 ms | 1.1 ms | Clean |
| Narrowed `!46635` staging (`78f945dae`) | Allowed `PIPE_BUFFER` staging `<= 8192` + `QFD_NO_ERROR=1` + `GLES 2.0` | 58–64 FPS (peak 72) | 11.4–12.4 ms | 1.1 ms | **Black flashing** (A320 `u_blitter` bug) |
| **Current: Zero-Stall `CP_MEM_WRITE` + Whole-Buffer Invalidate** | Restored `!46670`, promoted whole-buffer `DISCARD_RANGE`, added `fd3_buffer_upload()` (`CP_MEM_WRITE` nondraw batch), fixed swap flush/fence order | *Ready for live car test (expected 55–64 FPS)* | *~11–13 ms* | *1.1 ms* | *Expected clean* |

```mermaid
xychart-beta
    title "WipEout Pure Live HU Performance Progression (FPS)"
    x-axis ["Mesa Sync Baseline", "Stock Qualcomm GLES2", "Async Swap + FastClear", "Zero-Stall Buffers (Target)"]
    y-axis "Frames Per Second (FPS)" 0 --> 70
    bar [19.7, 29.5, 44.0, 62.0]
```

---

## 2. End-to-End Driver & Build Architecture

The QNX Freedreno port replaces stock `libEGL.so.1` and `libGLESv2.so.1` for RetroArch while talking directly to the stock QNX kernel/userspace graphics libraries in `/proc/boot/` (`libGSLUser.so` and `libscreen.so.1`). All custom C code lives in editable overlay files under `tools/qnx-freedreno/mesa-overlay/`, while upstream Mesa hooks are split into 4 small, disjoint, numbered patches under `tools/qnx-freedreno/patches/`.

```mermaid
flowchart TD
    APP["RetroArch + PPSSPP Core (QNX ARMv7)"]
    EGLSTUB["libEGL.so.1 (qnx_egl_stub.c)"]
    GLES["libGLESv2.so.1"]

    subgraph QNXEGL["QNX EGL Layer (mesa-overlay/gallium/)"]
        CORE["qnx_egl.c (Display, Config, BindAPI)"]
        SCR["qnx_egl_screen.c (libscreen dlopen, visuals)"]
        SURF["qnx_egl_surface.c (Window/Pbuffer, SMMU import)"]
        SWAP["qnx_egl_swap.c (DEFER/FLUSH async updater)"]
        CTX["qnx_egl_context.c (MakeCurrent, GetProcAddress)"]
    end

    subgraph MESA["Mesa Gallium + Freedreno A3xx (4 Numbered Patches)"]
        ST["Mesa State Tracker + GLES2/3"]
        FD["Freedreno Common (freedreno_resource.c, batch, fence)"]
        FD3["A3xx Backend (fd3_draw, fd3_gmem, fd3_emit)"]
        FAST["Overlay: a3xx/fd3_fast_clear.c (HW Fast-Clear + CP_MEM_WRITE)"]
    end

    subgraph QNXDRM["QNX DRM/GSL Winsys (mesa-overlay/qnx/)"]
        DEV["qnx_device.c (GSL init, DCVS 0x976)"]
        BO["qnx_bo.c (GSL alloc, SMMU import, munlock+msync)"]
        PIPE["qnx_pipe.c (gsl_command_issueib_sync, timestamps)"]
        RING["qnx_ringbuffer_sp.c (PM4 IB stream)"]
    end

    subgraph STOCK["Stock QNX /proc/boot/ Stack"]
        GSLU["libGSLUser.so"]
        SCREEN["libscreen.so.1"]
        GSLK["GSLKernel-A320.so + Adreno 320 HW"]
        MDP["QNX Screen Compositor + MDP Display"]
    end

    APP --> EGLSTUB --> GLES
    APP --> GLES
    GLES --> QNXEGL
    CORE & SCR & SURF & SWAP & CTX --> ST
    ST --> FD --> FD3
    FD3 --> FAST
    FD --> QNXDRM
    DEV & BO & PIPE & RING --> GSLU
    SURF & SWAP --> SCREEN
    GSLU --> GSLK
    SCREEN --> MDP
```

### Modular Source & Patch Layout (`tools/qnx-freedreno/`)

| Path | Role |
| :--- | :--- |
| `mesa-overlay/gallium/qnx_egl*.{c,h}` | 6 focused EGL modules (100–364 lines each; `QNX_EGL_EXPORT` / `QNX_EGL_HIDDEN` cleanly enforced) |
| `mesa-overlay/gallium/a3xx/fd3_fast_clear.{c,h}` | A320 hardware fast-clear (`RB_RESOLVE_PASS`) + `fd3_buffer_upload()` (`CP_MEM_WRITE` nondraw batch) |
| `mesa-overlay/gallium/qnx/meson.build` | Standalone Meson targets (`libGLESv2.so.1`, `libEGL.so.1`, `qnx-freedreno-gles2-bench`, `qnx-freedreno-screen-probe`) |
| `mesa-overlay/qnx/*.{c,h}` | QNX GSL DRM backend (`qnx_device.c`, `qnx_bo.c`, `qnx_pipe.c`, `qnx_ringbuffer_sp.c`, `qnx_priv.h`) |
| `patches/01-qnx-platform-compat.patch` | QNX 6.5 OS/C11/POSIX shims (`simple_mtx`, `u_queue`, `threads_posix` `SIGRTMIN` mask, `memstream`, root `meson.build`) |
| `patches/02-qnx-drm-winsys-hooks.patch` | Freedreno DRM/ir3/fence/screen QNX hooks |
| `patches/03-qnx-a3xx-fast-clear-hooks.patch` | Minimal hooks in `freedreno_draw.c`, `fd3_draw.c`, `fd3_gmem.c`, and `meson.build` (`subdir('qnx')`) |
| `patches/04-qnx-a3xx-perf-and-workarounds.patch` | `!46670` guard, whole-buffer `DISCARD_RANGE` promotion, `CP_MEM_WRITE` hook, binning frag-tex skip, `QFD_SKIP_HLSQ_FLUSH`, `QFD_MT_UPLOAD` |

---

## 3. Stock-Parity Async Swapchain (`DEFER(4)` / `FLUSH(8)`)

Reverse-engineering `eglsub-screen.so` and `libscreen.so.1` revealed how Qualcomm achieves ~1.1 ms `eglSwapBuffers()` without stalling the GL thread on QNX Screen IPC or GPU retirement:

1. **Flush-Before-Resource-Flush Ordering (Critical Bug Fix in `7786c7390`):**
   - Calling `pipe->flush_resource(color_rscs[idx])` *before* `st_context_flush(..., &fence)` cleared `ctx->batch` without updating `ctx->last_fence`, causing `st_context_flush()` to return **last frame's already-retired fence** (`T_{N-1}`).
   - `qnx_egl_SwapBuffers()` now calls `st_context_flush(ST_FLUSH_FRONT | ST_FLUSH_END_OF_FRAME, &fence)` **first**, guaranteeing `fence` tracks the exact GPU batch that rendered `color_rscs[idx]`.
2. **Two-Phase Screen Post Handshake:**
   - GL thread waits on the hard 1-frame `swap_in_progress` gate (matching `eglsub-screen.so` `updater+0xb4`), then stages `screen_post_window(..., flags = 4 /* DEFER */)`, which returns `309` (`0x135`) immediately without IPC.
   - GL thread pushes `{idx, fence}` to the `SCHED_FIFO` priority 25 updater thread (`qnx_swap_updater_main`), picks the next backbuffer via `qnx_pick_next_buf()` avoiding `cur_idx`, `SCREEN_PROPERTY_FRONT_BUFFER (0x0f)`, and `buf_pending[]`, and immediately returns to RetroArch.
   - Updater thread blocks on `pscreen->fence_finish(fence)` until Adreno 320 finishes rendering, then sends `screen_post_window(..., flags = 8 /* FLUSH */)` (`ret = 0`) to commit the deferred post to QNX Screen / MDP.
3. **DCVS Clock Voting (`IOCTL_KGSL_SWAPBUFFER_MSG = 0x976`):**
   - Sent on every swap with `surf->swap_interval` (default `1` per EGL spec; `> 1` risks downclocking `gDCVS` global MMPM vote).

```mermaid
sequenceDiagram
    participant GL as GL Thread (qnx_egl_swap.c)
    participant UPD as Updater Thread (SCHED_FIFO prio 25)
    participant GPU as Adreno 320 / GSLKernel
    participant SCR as libscreen / MDP Compositor

    GL->>GPU: st_context_flush(ST_FLUSH_FRONT | EOF, &fence_N)
    GL->>GPU: IOCTL_KGSL_SWAPBUFFER_MSG (0x976, swap_interval)
    GL->>GL: Wait while swap_in_progress == 1 (1-frame gate)
    GL->>SCR: screen_post_window(buf[idx], flags=4 DEFER)
    SCR-->>GL: returns 309 (0x135) — staged locally, no IPC
    GL->>UPD: Enqueue {idx, fence_N}, set swap_in_progress=1
    GL->>GL: qnx_pick_next_buf() avoiding cur_idx, FRONT_BUFFER(0x0f), pending
    Note over GL: Returns immediately (~1.1 ms) to render Frame N+1

    UPD->>GPU: fence_finish(fence_N) — waits for Frame N GPU completion
    GPU-->>UPD: Frame N retired
    UPD->>SCR: screen_post_window(buf[idx], flags=8 FLUSH)
    SCR-->>UPD: returns 0 — flips buffer to MDP
    UPD->>GL: Clear buf_pending[idx] & swap_in_progress=0, broadcast cond
```

---

## 4. A320 Hardware Fast-Clear (`RB_RESOLVE_PASS`)

Stock `OpenGLES20.so` (`0x84e8c` Mode 1 / `0x867dc`) avoids drawing full-screen clear quads by programming the Adreno 320 Render Backend (`RB`) directly in `RB_RESOLVE_PASS` mode. Our implementation in [fd3_fast_clear.c](../../tools/qnx-freedreno/mesa-overlay/gallium/a3xx/fd3_fast_clear.c) mirrors this hardware sequence:

```mermaid
flowchart LR
    GLCLR["glClear(COLOR | DEPTH | STENCIL)"] --> GATE{"fd3_clear() Gate"}
    GATE -- "QFD_FAST_CLEAR=0 or scissor/mask/unsupported fmt" --> SLOW["Fallback: u_blitter full-screen quad"]
    GATE -- "Eligible (RGBA8/RGB565/Z16/Z24S8, full tile)" --> RECORD["Record subpass->fast_cleared + clear_color/depth/stencil"]
    RECORD --> TILE["Per-Tile: fd3_emit_tile()"]
    TILE --> SETUP["emit_resolve_pass_setup() (RB_MODE_CONTROL = RB_RESOLVE_PASS)"]
    SETUP --> COL["Color RT0..3: RB_CLEAR_COLOR_DW0..3 + RB_COPY_CONTROL(RB_COPY_CLEAR | FASTCLEAR)"]
    COL --> PIGGY{"Full Z/S clear eligible?"}
    PIGGY -- "Yes (piggyback on RT0)" --> DC["OR in RB_COPY_CONTROL_DEPTHCLEAR"]
    PIGGY -- "Separate Z/S pass" --> ZSPASS["Z16: DEPTHCLEAR + RB_DEPTH_CLEAR / Z24S8: FASTCLEAR(mask)"]
    DC --> DRAW["fd_draw(DI_PT_RECTLIST, 2 verts)"]
    ZSPASS --> DRAW
    DRAW --> RESTORE["emit_rendering_pass_restore() (RB_RENDERING_PASS)"]
    RESTORE --> GEOM["fd3_emit_ib(subpass->draw)"]
```

- **Default:** Enabled (`QFD_FAST_CLEAR=1`). Disable with `QFD_FAST_CLEAR=0`.
- **Verified:** `qnx_gles2_bench` PASS (`glError=0x0`), visually clean in WipEout Pure.

---

## 5. Postmortem & Fix: A320 `PIPE_BUFFER` Staging Black Flashing

### Why Commit `78f945dae` Jumped to 58–64 FPS *and* Triggered Severe Black Flashing

At commit `9bedec6a0`, the upstream `!46670` guard (`if (rsc->b.b.target == PIPE_BUFFER && !ctx->blit) return NULL;`) blocked all `PIPE_BUFFER` staging uploads on A320, forcing ~2.0 `fd_bo_cpu_prep()` GPU stalls per frame (40–46 FPS, visually clean).

Narrowing that guard to `!46635` (`box->width > 8192`) in `78f945dae` eliminated ~1.1 stalls/frame (jumping to **58–64 FPS**), but exposed **two independent fatal bugs** in Mesa's A320 3D `u_blitter` staging path (`fd_alloc_staging()` → `fd_blit_from_staging()` → `fd_blitter_blit()`):

1. **`a3xx/fd3_texture.c:158` programs `TEX_CONST_1.WIDTH = 0` for every `PIPE_BUFFER` staging blit:**
   - `fd_blitter_blit()` calls `default_src_texture()`, setting `cso->target = PIPE_TEXTURE_1D` and zeroing `cso->u.tex.*` — which aliases `cso->u.buf.size = 0` in the union.
   - Unlike A4xx/A5xx/A6xx (which check `cso->target == PIPE_BUFFER`), **`fd3_texture.c:158` checks `prsc->target == PIPE_BUFFER`**, so it reads `cso->u.buf.size == 0` and sets **`WIDTH = 0`** on every staged VBO/IBO/UBO copy!
   - Sampling a `WIDTH = 0` texture writes zeros/garbage into the target buffer, blanking geometry every frame.
2. **Register overflows when updating subranges of buffers `>= 8192` bytes:**
   - `u_blitter` sets `fb_state.width = dst->width0` (the *entire* destination buffer size, not `box->width`).
   - On Adreno 320: `RB_RENDER_CONTROL.BIN_WIDTH` (8-bit, `shr=5`) wraps at `8192` bytes; `RB_FRAME_BUFFER_DIMENSION.WIDTH` (14-bit) wraps power-of-2 buffers `>= 16384` to `0`; `RB_MRT_BUF_INFO.COLOR_BUF_PITCH` (`shr=5`) drops non-32B alignment bits.

### The Zero-Stall Fix (No 3D `u_blitter`, Works for Any Buffer Size)

Instead of trying to force 3D textured-quad blits onto A320 `PIPE_BUFFER`s, we restore `!46670` and handle busy `PIPE_BUFFER` writes cleanly at the Command Processor (CP) / BO level:

```mermaid
flowchart TD
    MAP["glBufferSubData / glMapBufferRange (PIPE_BUFFER, DISCARD_RANGE)"]
    WHOLE{"box->x == 0 && box->width >= width0?"}
    INVAL["Promote to PIPE_MAP_DISCARD_WHOLE_RESOURCE -> invalidate_resource() (realloc_bo)"]
    BUSY{"Buffer busy on GPU?"}
    UNSYNC["Direct CPU map + memcpy (no wait)"]
    CPCHECK{"4-byte aligned, width <= 16 KB, QFD_CP_MEM_WRITE != 0?"}
    CPALLOC["malloc(box->width), return tmp immediately (0 CPU stall)"]
    CPUNMAP["Unmap: fd3_buffer_upload() on nondraw batch"]
    CPPKT["WFI -> chunked CP_MEM_WRITE (<=256 dwords/pkt) -> WFI + UCHE_CACHE_INVALIDATE"]
    WAIT["Fallback: fd_resource_wait() + CPU memcpy"]

    MAP --> WHOLE
    WHOLE -- "Yes" --> INVAL
    WHOLE -- "No (partial range)" --> BUSY
    BUSY -- "No" --> UNSYNC
    BUSY -- "Yes" --> CPCHECK
    CPCHECK -- "Yes" --> CPALLOC --> CPUNMAP --> CPPKT
    CPCHECK -- "No (unaligned or >16 KB)" --> WAIT
```

- **Why `CP_MEM_WRITE` is completely safe on Adreno 320:**
  - `fd_batch_resource_write(nondraw_batch, rsc)` orders any subsequent draw batch reading `rsc` strictly after `nondraw_batch`.
  - Any prior unflushed draw batch reading `rsc` is flushed by `resource_transfer_map()` before `cp_mem_write` runs.
  - Emitting an unconditional `CP_WAIT_FOR_IDLE` (`fd_reset_wfi` + `fd_wfi`) **before** `CP_MEM_WRITE` ensures the prior batch's 3D pipeline (VFD/SP) finishes reading `rsc->bo` before CP overwrites it in-place.
  - Emitting `fd3_emit_cache_flush()` (`WFI` + `UCHE_CACHE_INVALIDATE`) **after** `CP_MEM_WRITE` guarantees subsequent VFD/UCHE reads see the new dwords.
  - `fd3_emit_sysmem_prep()` returns early when `batch->nondraw` is true, so zero RB/GRAS registers are touched.
  - **Runtime escape hatch:** `QFD_CP_MEM_WRITE=0` disables the `CP_MEM_WRITE` path without rebuilding.

---

## 6. Critical QNX 6.5 / MHI2Q Invariants & Runtime Knobs

### Platform & Toolchain Invariants
- **`SIGRTMIN` (41) thread-mask rule:** Audi's Java HMI audio hook sends `SIGRTMIN` when car media is paused/muted. Every background thread spawned inside Mesa (`qnx_egl_swap.c`, `src/c11/impl/threads_posix.c`) blocks all signals (`sigfillset` + `pthread_sigmask`) around thread creation so `SIGRTMIN` is never stolen from RetroArch.
- **QNX `ld.bfd 2.19.1` Cortex-A15 flags:** Never pass `-mcpu=cortex-a15` (emits EABI attribute 42, breaking `ld.bfd 2.19.1`). Use `-march=armv7-a -mtune=cortex-a15 -mfloat-abi=softfp -mfpu=vfpv3-d16`.
- **GSL context flags:** Always `0x02` (`NO_GMEM_ALLOC` only). Never `0x10` (`PREAMBLE`, causes GSL/CP to skip `ibs[0]`) or `0x20` (`TRASH_STATE`).
- **GSL memory flags:** The WC (`0x210`) branch in `GSLKernel-A320.so` is dead code; only bit 27 (`0x08000000`, cached `0x410`) has effect. External SMMU-imported Screen BOs require `munlock()` + QNX `msync(..., 0x02000000 | MS_SYNC/MS_INVALIDATE)` (`MS_CACHE_ONLY`).
- **Screen buffer count:** Always 2 or 3 (RetroArch uses 3); never 4 (`EGL_BAD_ALLOC` + hang).

### Runtime Environment Variables (`/tmp/ra_env.sh` or `ra.sh`)

| Variable | Default | Effect |
| :--- | :---: | :--- |
| `QFD_FAST_CLEAR` | `1` (ON) | A320 hardware `RB_RESOLVE_PASS` fast-clear (`0` falls back to `u_blitter` quads) |
| `QFD_CP_MEM_WRITE` | `1` (ON) | Zero-stall `CP_MEM_WRITE` nondraw upload for aligned busy `PIPE_BUFFER` subranges (`0` falls back to `fd_resource_wait`) |
| `QFD_NO_ERROR` | `0` (OFF) | Enables `ST_CONTEXT_FLAG_NO_ERROR` (`1` recommended for PPSSPP) |
| `MESA_GLES_VERSION_OVERRIDE` | unset | Set to `2.0` for PPSSPP to avoid GLES3 overhead on Adreno 320 |
| `QFD_SYNC_SWAP` | `0` (OFF) | `1` disables `DEFER`/`FLUSH` async updater thread (sync swap fallback) |
| `QFD_SKIP_HLSQ_FLUSH` | `0` (OFF) | Experimental opt-in; leave `0` to avoid shader-constant hazards |
| `QFD_MT_UPLOAD` | `0` (OFF) | Experimental opt-in 2-thread `memcpy` for `>= 64 KB` buffer uploads |
