# `qnx-adreno-gfx` — QNX 6.5 ARMv7 / Adreno 320 Userspace Graphics Stack

Standalone, application-agnostic OpenGL ES 3.0 / EGL 1.4 userspace graphics drivers, GSL ABI layer, conformance harness, and swapchain benchmarks for **Qualcomm APQ8064 / Adreno 320 on QNX Neutrino 6.5.0 ARMv7** (Audi MHI2Q / Snapdragon 602A).

Both drivers export drop-in `libEGL.so.1` + `libGLESv2.so.1` shared libraries that run directly over QNX's stock `/proc/boot/libGSLUser.so` → `/dev/kgsl-3D` → `GSLKernel-A320.so` and zero-copy `libscreen.so.1` without modifying the QNX kernel or display server.

## Components

| Directory | Description | Output (`dist/`) |
| :--- | :--- | :--- |
| [`mesa-freedreno/`](mesa-freedreno/README.md) | Native **Mesa Freedreno A3xx (`fd3`)** OpenGL ES 3.0 / EGL 1.4 port (numbered patch series `01..19` + QNX DRM/Gallium/EGL/glapi/NEON overlays + host mock-GSL tests). | `dist/mesa-freedreno/{libEGL.so.1,libGLESv2.so.1}` |
| [`adreno-v127-shim/`](adreno-v127-shim/README.md) | **Android Adreno 320 `V@127.0` shim** (in-process ARMv7 ELF loader, Bionic/POSIX/C++ ABI bridge, KGSL↔QNX GSL translator, native QNX Screen subdriver). Requires user-supplied Android `V@127.0` `.so` blobs via `QFD_ANDROID_V127_DIR`. | `dist/adreno-v127-shim/{libEGL.so.1,libGLESv2.so.1}` |
| [`gsl-abi/`](gsl-abi/README.md) | Clean-room QNX `libGSLUser.so` ABI definitions (`qnx_gsl_abi.h`) and non-submitting device probe. | `build/gsl-abi/qnx_gsl_probe` |
| [`neon-mem/`](neon-mem/README.md) | Strongly-Ordered/WC-safe ARMv7 NEON `memcpy`/`memset`/`memmove` assembly (statically linked into Mesa & Adreno shim, and buildable as standalone `LD_PRELOAD` `.so`). | `dist/neon-mem/libqnx_neon_mem.so` |
| [`deqp/`](deqp/) | Opt-in Khronos **dEQP-GLES2 / dEQP-GLES3** (`VK-GL-CTS 3.2.14.0`) source fetcher (`fetch-cts.sh`), cross-build & on-target runner. | `dist/deqp/deqp-qnx-bundle.tar.gz` |
| [`benchmarks/swap-bench/`](benchmarks/swap-bench/README.md) | Standalone QNX Screen / EGL swapchain pacing & GPU memory stress benchmark (`qnx_swap_bench`). | `dist/benchmarks/qnx_swap_bench` |
| [`docs/`](docs/) | Adreno 320 hardware architecture notes, optimization blueprints, driver comparison reports, and clean-room stock-driver RE summaries. | — |

## Prerequisites

- Docker with `qnx65-armv7-toolchain:latest` (from sibling `../qnx65-armv7-toolchain`).
- For Mesa builds: `qnx65-mesa-builder:gcc15`, built once via:
  ```sh
  docker build -t qnx65-mesa-builder:gcc15 -f mesa-freedreno/mesa-builder.Dockerfile mesa-freedreno
  ```
- For the Android `V@127.0` shim: fetch the 4 verified Android `.so` payloads directly from Google's official Nexus 7 (`flo`, `MOB30X`) Qualcomm AOSP driver package via `./build.sh fetch-blobs` (displays & prompts for Qualcomm's license, or pass `--accept-license`, saving into gitignored `build/adreno-v127-blobs/`), or point `QFD_ANDROID_V127_DIR` at your own directory containing `libadreno_utils.so`, `libsc-a3xx.so`, `libGLESv2_adreno.so`, and `libEGL_adreno.so`.

## Quick Start

```sh
# Build Mesa Freedreno A3xx (libEGL.so.1 + libGLESv2.so.1 + probes)
./build.sh mesa

# Fetch verified Android V@127.0 blobs (Google AOSP flo MOB30X) & build the shim
./build.sh fetch-blobs
./build.sh adreno-shim

# Build NEON mem library, GSL/winsys probes, and swapchain benchmark
./build.sh neon-mem
./build.sh probes
./build.sh swap-bench

# Opt-in: fetch pinned VK-GL-CTS 3.2.14.0 source & cross-build dEQP-GLES2/3
# (not built by `./build.sh all` unless `--with-deqp` or `QFD_BUILD_DEQP=1` is set)
./build.sh deqp

# Run host regression tests (mock-GSL, shim ABI + ASan/UBSan, Unicorn NEON)
./build.sh test

# Package a self-contained Mesa tarball (libs, symbols, GLES/EGL headers)
./build.sh package
```

## Runtime Integration for Consumers

Prepend the chosen driver directory to `LD_LIBRARY_PATH` ahead of stock `/mnt/app/eso/lib` and `/mnt/app/armle/lib`:

- **Mesa Freedreno A3xx:**
  - `export QFD_WC_REMAP=1` — enables Write-Combining (`0x441`) BO alias (recommended on QNX 6.5).
  - `export MESA_SHADER_CACHE_DIR=/path/to/writable/cache` (or `QFD_CACHE_DIR=...`) — enables the FAT32-safe `foz_db` on-disk shader cache.
  - See [mesa-freedreno/README.md](mesa-freedreno/README.md) and `.agents/skills/qnx-freedreno-mesa/SKILL.md` for all `QFD_*` runtime knobs.
- **Android `V@127.0` Shim:**
  - Place the 4 unmodified Android `.so` payloads in the same directory as `libGLESv2.so.1` + `libEGL.so.1` (auto-discovered via `dladdr()`), or point `QFD_ADRENO_DIR=/path/to/payloads`.
  - See [adreno-v127-shim/README.md](adreno-v127-shim/README.md) for tuning flags (`QFD_GSL_ASYNC_SUBMIT`, `QFD_BINS_PER_SUBMIT`, `QFD_FORCE_GLES2`, etc.).
