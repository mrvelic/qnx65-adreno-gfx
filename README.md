# `qnx65-adreno-gfx` — QNX 6.5 ARMv7 / Adreno 320 Userspace Graphics Stack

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
| [`docs/`](docs/) | [QNX 6.5 platform quirks & build guidelines](docs/qnx65-platform-quirks.md), Adreno 320 hardware architecture notes, optimization blueprints, and driver comparison reports. | — |

## Prerequisites & Toolchain Setup

- **QNX 6.5 ARMv7 Cross-Toolchain:** [`luka-dev/qnx65-armv7-toolchain`](https://github.com/luka-dev/qnx65-armv7-toolchain) — self-contained Docker cross-toolchain (GCC 15.3.0, GNU binutils 2.47, CMake 3.31+, Meson, Ninja, `/opt/qnx-cross/qnx-armv7.cmake`, and QEMU QNX 6.5 test harness). See its [README](https://github.com/luka-dev/qnx65-armv7-toolchain#quick-start) for full setup and usage details.
  ```sh
  # Clone alongside this repo (or anywhere else and set QNX_TOOLCHAIN_DIR)
  git clone https://github.com/luka-dev/qnx65-armv7-toolchain.git ../qnx65-armv7-toolchain
  cd ../qnx65-armv7-toolchain

  # Build the default :latest image (GCC 15.3 + Go + Rust), or lean :15 (GCC 15.3 C/C++ only):
  ./host-scripts/qnx-run.sh build        # builds qnx65-armv7-toolchain:latest
  # ./host-scripts/qnx-run.sh build 15   # lean C/C++-only alternative (pass QNX_DOCKER_IMAGE=qnx65-armv7-toolchain:15)

  # Optional: build the QEMU runner image for QNX 6.5 runtime smoke tests
  ./host-scripts/qnx-run.sh build qemu
  ```
  If your clone lives outside `../qnx65-armv7-toolchain`, export `QNX_TOOLCHAIN_DIR=/path/to/qnx65-armv7-toolchain` (used by `make toolchain-image`, `make test`'s `qnx-check-so` ELF/ABI audit, and QEMU smoke tests).
- **Host build/test tools:** `make`, `cmake`, `ninja`, `docker`, and `python3` (for `make test` native host/CTest regression suites).
- **Mesa builder image:** `qnx65-mesa-builder:gcc15` (built automatically on top of `QNX_DOCKER_IMAGE` by `make mesa` / `make mesa-image` from [`mesa-freedreno/mesa-builder.Dockerfile`](mesa-freedreno/mesa-builder.Dockerfile)).
- **Android `V@127.0` shim payloads (optional):** Fetch the 4 verified Android `.so` payloads directly from Google's official Nexus 7 (`flo`, `MOB30X`) Qualcomm AOSP driver package via `make fetch-blobs` (displays & prompts for Qualcomm's license, or pass `FETCH_BLOBS_FLAGS=--accept-license`, saving into gitignored `build/adreno-v127-blobs/`), or pass `QFD_ANDROID_V127_DIR=/path/to/blobs` containing `libadreno_utils.so`, `libsc-a3xx.so`, `libGLESv2_adreno.so`, and `libEGL_adreno.so`.

### Key Environment Variables

| Variable | Default | Purpose |
| :--- | :--- | :--- |
| `QNX_TOOLCHAIN_DIR` | `../qnx65-armv7-toolchain` | Path to local [`luka-dev/qnx65-armv7-toolchain`](https://github.com/luka-dev/qnx65-armv7-toolchain) clone (used for `qnx-check-so`, `qemu-run.sh`, and `make toolchain-image`). |
| `QNX_DOCKER_IMAGE` | `qnx65-armv7-toolchain:latest` | Toolchain Docker image tag (also supports `qnx65-armv7-toolchain:15`). |
| `QFD_ANDROID_V127_DIR` | `build/adreno-v127-blobs` | Directory containing the 4 Android `V@127.0` `.so` blobs (can be outside the repo). |
| `QFD_JOBS` | `4` | Parallel Ninja/Meson build jobs. |
| `WITH_DEQP` | `0` | Set to `1` to include the opt-in dEQP build in `make all`. |

## Quick Start

The repository uses a top-level [`Makefile`](Makefile) driving a unified CMake + Ninja project ([`CMakeLists.txt`](CMakeLists.txt) / [`CMakePresets.json`](CMakePresets.json)) for all first-party QNX C/ASM targets and host tests, Meson + Ninja for Mesa Freedreno, and CMake `ExternalProject` (SHA-256-pinned `zlib` + `libpng`) for dEQP:

```sh
# Build core stack (Mesa + NEON mem + probes + swap-bench + demos; + adreno-shim if blobs present)
make

# Or build individual components:
make mesa          # Mesa Freedreno A3xx (libEGL.so.1 + libGLESv2.so.1 + bench/probe)
make fetch-blobs   # Fetch verified Android V@127.0 blobs (Google AOSP flo MOB30X)
make adreno-shim   # Android V@127.0 QNX shim (libEGL.so.1 + libGLESv2.so.1 + bring-up tests)
make neon-mem      # Standalone libqnx_neon_mem.so + test_neon_mem
make probes        # GSL ABI probe + QFD winsys transport probes + test_tile4x4
make swap-bench    # QNX Screen / EGL swapchain benchmark (auto-builds Mesa if needed)
make mesa-demos    # qfd_egl_selftest + qfd_mesa_demo (auto-builds Mesa if needed)

# Opt-in: fetch pinned VK-GL-CTS 3.2.14.0 & cross-build pinned zlib/libpng + dEQP-GLES2/3
# (not built by `make all` unless `WITH_DEQP=1` is set)
make deqp

# Run CTest host suites (mock-GSL, tile4x4, ASan/UBSan shim, ABI, Unicorn NEON) + Mesa ELF checks
make test

# Package a self-contained Mesa tarball (libs, symbols, GLES/EGL headers)
make package
```

## Runtime Integration for Consumers

Prepend the chosen driver directory to `LD_LIBRARY_PATH` ahead of stock `/mnt/app/eso/lib` and `/mnt/app/armle/lib`:

- **Mesa Freedreno A3xx:**
  - Write-Combining (`0x441`) BO aliasing (`QFD_WC_REMAP=1`) and the 1 MiB small-BO slab suballocator (`QFD_BO_SLAB=1`) are enabled by default (set `QFD_WC_REMAP=0` to fall back to `PROT_NOCACHE`, or `QFD_WC_DEBUG=1` to log WC remap diagnostics).
  - `export MESA_SHADER_CACHE_DIR=/path/to/writable/cache` (or `QFD_CACHE_DIR=...`) — enables the FAT32-safe `foz_db` on-disk shader cache.
  - See [mesa-freedreno/README.md](mesa-freedreno/README.md) and `.agents/skills/qnx-freedreno-mesa/SKILL.md` for all `QFD_*` runtime knobs.
- **Android `V@127.0` Shim:**
  - Place the 4 unmodified Android `.so` payloads in the same directory as `libGLESv2.so.1` + `libEGL.so.1` (auto-discovered via `dladdr()`), or point `QFD_ADRENO_DIR=/path/to/payloads`.
  - See [adreno-v127-shim/README.md](adreno-v127-shim/README.md) for tuning flags (`QFD_GSL_ASYNC_SUBMIT`, `QFD_BINS_PER_SUBMIT`, `QFD_FORCE_GLES2`, etc.).

## License

First-party code and Mesa patches/overlays are licensed under the [MIT License](LICENSE). The dEQP QNX target (`deqp/targets/qnx-mib2q/`) and CTS patch follow Khronos VK-GL-CTS's Apache-2.0 license; fetched upstream sources and optional Android driver blobs retain their respective licenses.
