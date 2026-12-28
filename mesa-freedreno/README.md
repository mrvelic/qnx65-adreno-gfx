# QNX Freedreno A3xx Port (Audi MHI2Q / Adreno 320)

Native Mesa Freedreno A3xx (OpenGL ES 3.0 / EGL 1.4) userspace driver for the
Audi MHI2Q head unit (APQ8064 / Adreno 320 / QNX 6.5.0), running directly over
the stock `/proc/boot/libGSLUser.so` → `/dev/kgsl-3D` → `GSLKernel-A320.so`
transport alongside Audi's Kanzi HMI.

## Architecture

```text
Applications / Games / dEQP-GLES2/3
        |
libEGL.so.1 + libGLESv2.so.1  (mesa-overlay/gallium/qnx_egl.c)
        |
Mesa State Tracker + Gallium Freedreno A3xx + IR3  (OpenGL ES 3.0)
        |
Mesa QNX DRM Backend  (mesa-overlay/qnx/qnx_{device,pipe,bo,ringbuffer_sp}.c)
        |
qfd winsys  (qfd_winsys.{h,c} + ../gsl-abi/qnx_gsl_abi.h)
        |
stock /proc/boot/libGSLUser.so + /proc/boot/libscreen.so.1
        |
/dev/kgsl-3D -> GSLKernel-A320.so -> Adreno 320
```

Pinned Mesa commit: `479773c7e4264506f2d9ec4bf15c6bf677f0d67a`.
`patches/` (a numbered, topic-scoped series applied in sorted order),
`mesa-qnx-armv7.ini`, and `mesa-overlay/` reproduce the full QNX ARMv7 build
from a clean Mesa checkout.

---

## Verified Hardware & QFD Context Invariants (Live MHI2Q HU)

These invariants were verified against `GSLKernel-A320.so`, `OpenGLES20.so`,
`eglsub-screen.so`, and live hardware runs on MU1316/MU1329:

1. **Context creation flags (`QFD_CONTEXT_FLAGS_FREEDRENO_DEFAULT = 0x02`):**
   - Set **`NO_GMEM_ALLOC` (`0x02`) only**.
   - **Never set `PREAMBLE` (`0x10`)**: without a separate preamble IB, QNX GSL
     treats `ibs[0]` as a context-switch preamble and **silently skips `ibs[0]`**
     whenever our context stays active on the GPU (retiring the timestamp with
     `ret=0` and zero GSL errors). Freedreno's `fd3_emit_restore()` already
     restores all A320 state at the start of every batch.
   - **Never set `TRASH_STATE` (`0x20`)**: triggers debug register trashing on
     every switch.
2. **BO allocation & cacheability (`QFD_MEMFLAGS_FREEDRENO_DEFAULT = 0x000c0000`):**
   - Bits `[23:16]` are the alignment exponent (`0x000c0000` = 4 KiB align,
     *not* writeback).
   - Bits `[27:26]` are cache mode, and in `GSLKernel-A320.so`
     (`kgsl_pers_allocpmem`) **only bit 27 (`0x08000000`) has any effect**
     (bit 27 set → cached `pmem` `0x410`; clear → uncached `pmem` `0x10`).
   - Stock `OpenGLES20.so` allocates every GPU buffer as uncached + 4 KiB
     aligned (`0x000c0000`). `qnx_clean_bo()` gates `QFD_CACHE_CLEAN` on bit 27
     and issues `__sync_synchronize()` before submit.
3. **Cache maintenance & `FD_BO_STATE_IDLE` readback:**
   - External SMMU-imported QNX Screen buffers return `-1` from
     `gsl_memory_cacheoperation`; `qfd_bo_cache()` uses `munlock()` followed by
     `msync(..., 0x02000000 | MS_SYNC/MS_INVALIDATE)` (`MS_CACHE_ONLY`),
     matching `GSLKernel-A320.so` and `eglsub-screen.so`.
   - `patches/02-qnx-drm-winsys-hooks.patch` ensures `fd_bo_cpu_prep()` still
     calls `qnx_bo_cpu_prep()` on `FD_BO_PREP_READ` even when
     `state == FD_BO_STATE_IDLE`.
4. **Submit, timestamps & BO destruction:**
   - `gsl_command_issueib_sync` `timestamp` is persisted in/out on `qnx_pipe`
     (`last_timestamp`), matching `OpenGLES20.so` (`rb_cmdbuffer_issue`).
   - `FD_TIMESTAMP` reads `gsl_command_readtimestamp` id `3` (last-issued; id `2`
     is CP-retired).
   - Merged submits exceeding `QFD_MAX_SUBMIT_IBS` (`256`) are chunked instead
     of failing `-E2BIG`.
   - `qnx_bo_destroy()` waits on all `bo->fences` before `qfd_bo_del()` because
     QNX GSL does not refcount non-IB BOs per submit.
5. **QNX Screen zero-copy swapchain (`qnx_egl.c`):**
   - Use **2 or 3** Screen buffers (3 is fastest; **never 4**, which triggers
     `EGL_BAD_ALLOC` and hangs the unit).
   - Buffers are imported zero-copy via `gsl_smmu_map(vaddr, stride * ((h + 31) & ~31), 0, 0, &gpuaddr, 0x1600)` and unmapped with 3-arg `gsl_smmu_unmap(gpuaddr, size, 0)`.
   - `qnx_egl_SwapBuffers()` flushes the backbuffer (`flush_resource()` +
     `st_context_flush()`), posts with `screen_post_window(..., 0)`, rotates
     `cur_idx` via `SCREEN_PROPERTY_RENDER_BUFFERS` (`0x25`), bumps
     `surf->base.stamp`, and calls `st_context_invalidate_state(st, ST_INVALIDATE_FB_STATE)`.
   - EGL current context/surfaces/error are `__thread` TLS.

---

## Build, Test & Deploy

### 1. Host Mock-GSL & `TILE_4X4` Unit Tests
```sh
make test
```
Verifies BO/context/cache/SMMU contracts, external BO cache ops, 128/256/257-IB
submit boundaries, and 26,460 `TILE_4X4` swizzle cases via CTest.

### 2. Cross-Build Mesa Freedreno A3xx (`libEGL.so.1` + `libGLESv2.so.1`)
```sh
make mesa
# or directly:
./mesa-freedreno/build-mesa-qnx.sh
```
Outputs stripped libraries and `qnx-freedreno-gles2-bench` into
`dist/mesa-freedreno/` (with unstripped `.debug` symbols in `dist/symbols/`).

### 3. On-Target EGL/Swapchain Regression Test (`qfd_egl_selftest`)
Build with `make mesa-demos` (outputs `build/mesa-freedreno/qfd_egl_selftest`
and `build/mesa-freedreno/qfd_mesa_demo`). Exercises 3-buffer swap + `glFlush` +
`glReadPixels`, `DEPTH24_STENCIL8` FBO + `glBlitFramebuffer -> FBO 0`, BO churn
+ `eglWaitClient`, multi-threaded EGL TLS isolation,
`eglQueryString(EGL_NO_DISPLAY)` (`EGL_BAD_DISPLAY`), and `eglDestroySurface`
while current.

### 4. Khronos dEQP (`deqp-gles2` / `deqp-gles3`)
Opt-in reproducible build recipe and HU runner live under `deqp/`:
- Fetches `VK-GL-CTS` tag `opengl-es-cts-3.2.14.0` (pinned commit
  `ed5729a4e50de78f577cc043627aef93af8f16f6`) on demand into gitignored
  `build/deqp-qnx/cts` via `deqp/fetch-cts.sh`, with custom pbuffer platform
  `targets/qnx-mib2q/`, `vk-gl-cts-3.2.14.0-qnx-gles-only.patch`, and
  SHA-256-pinned `zlib` + `libpng` (`deqp/deps/CMakeLists.txt`).
- Links with `-static-libstdc++ -static-libgcc` to avoid a QNX 6.5 `ldqnx.so.2`
  `R_ARM_COPY` SIGSEGV on `std::cout`.
- Fetch source only (optional; `make deqp` invokes this automatically):
  `make fetch-deqp` (or `./deqp/fetch-cts.sh`)
- Build & package (opt-in; skipped by `make all` unless `WITH_DEQP=1`):
  `make deqp` (or `./deqp/build-deqp-qnx.sh`)
- Run on HU (per-branch to stay under the 116 MB free RAM budget):
  `QFD_GL_LIB_DIR=/ramdisk/mesa_new /fs/sda0/deqp/run-deqp.sh smoke` / `gles2` / `gles3`.

---

## Live HU Verification Summary (2026-12-04)

| Suite | Result |
| --- | --- |
| `qfd_winsys_selftest` (host mock GSL) | **PASS** |
| `qfd_egl_selftest` (HU 1024×480 3-buf zero-copy) | **PASS (5/5)** |
| `dEQP-GLES2.info.*` (HU 256×256 pbuffer) | **PASS (6/6)** |
| `dEQP-GLES2.functional.prerequisite.*` (HU) | **PASS (3/3)** |
| `qnx-freedreno-gles2-bench` `draws_1000` (HU) | **155.1 FPS** (`6.45 ms`) |
| `qnx-freedreno-gles2-bench` `uniform_1000` (HU) | **70.4 FPS** (`14.20 ms`) |
| `qnx-freedreno-gles2-bench` `ppsspp_like` (HU) | **62.1 FPS** (`16.11 ms` vs stock `22.99 ms` / `43.5 FPS`) |
| `qnx-freedreno-gles2-bench` `ppsspp_optimized` (HU) | **106.8 FPS** (`9.37 ms`) |
