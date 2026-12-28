# `adreno-v127-shim/` — Android Adreno 320 `V@127.0` QNX 6.5.0 Shim

Drop-in QNX 6.5.0 `libGLESv2.so.1` + `libEGL.so.1` wrapper that loads unmodified Android ARMv7 `OpenGL ES 3.0 V@127.0` Qualcomm Adreno 320 binaries (`libadreno_utils.so`, `libsc-a3xx.so`, `libGLESv2_adreno.so`, `libEGL_adreno.so`) directly on Audi MHI2Q (APQ8064 / QNX 6.5.0), backed by QNX `libGSLUser.so` and zero-copy `libscreen.so.1`.

For full architecture details, Ghidra/REA-verified ABI invariants, dEQP validation, and live MHI2Q benchmarks vs Mesa Freedreno `fd3`, see [docs/android-adreno-v127-qnx-shim.md](../docs/android-adreno-v127-qnx-shim.md).

## Source Layout

| File | Role |
| :--- | :--- |
| `android_elf_loader.{c,h}` | Custom in-process ARMv7 ELF loader (`PT_LOAD`, ARM relocs, `PT_ARM_EXIDX` registration). |
| `bionic_shim.{c,h}` + `arm_setjmp.S` | Bionic ↔ QNX runtime bridge (4-byte `pthread_mutex_t`/`pthread_once_t`, `stat`/`uname`/`open` translation, C++ ABI, ARMv7 `setjmp`/`longjmp`, built-in NEON `memcpy`/`memset`). |
| `gsl_shim.{c,h}` | Android KGSL ↔ QNX `libGSLUser.so` ABI translator (`ibdesc` 24B→16B + `MEMLIST` filter, inverted cache-mode enum, `panelSettings`, BGRA scanout bit, async coalescing GSL submit worker). |
| `qnx_eglsub_screen.{c,h}` | Native QNX Screen `eglSubDriverMain` subdriver (`gsl_smmu_map` zero-copy + 1-frame `DEFER(4)`/`FLUSH(8)` async swapchain). |
| `gen_trampolines.py` + `adreno_wrapper.c` | Generates 585 zero-overhead ARMv7 trampolines (213 `egl*` + 372 `gl*`) and `libEGL.so.1` forwarder stub, plus `eglCreatePbufferSurface` / `glGetString` / `eglGetProcAddress` wrappers. |
| `phase0_test.c` / `phase1a_pbuffer_test.c` | Standalone compiler & offscreen Pbuffer GPU bring-up tests. |
| `CMakeLists.txt` | CMake targets for `libGLESv2.so.1`, `libEGL.so.1`, bring-up tests, and host ASan/UBSan + ABI CTest suites (driven by root `Makefile`). |

## Build & Regression Tests

```bash
# 1. Fetch & SHA-256 verify the 4 Android V@127.0 blobs from Google's official
#    AOSP Nexus 7 (flo MOB30X) Qualcomm driver archive into build/adreno-v127-blobs/
#    (prompts to accept Qualcomm's embedded license, or pass FETCH_BLOBS_FLAGS=--accept-license)
make fetch-blobs

# 2. Cross-build & run ABI + ASan/UBSan regression suite
make adreno-shim
make test
```

*(Pass a custom directory via `QFD_ANDROID_V127_DIR=/path/to/v127_blobs` to override `build/adreno-v127-blobs/`.)*

Outputs:
- `dist/adreno-v127-shim/libGLESv2.so.1` (+ `libGLESv2.so` symlink)
- `dist/adreno-v127-shim/libEGL.so.1` (+ `libEGL.so` symlink)
- `dist/adreno-v127-shim/phase0_test`, `dist/adreno-v127-shim/phase1a_pbuffer_test`

`make test` (via CTest `adreno_shim_abi` and `adreno_shim_host_logic`) runs both static/binary ABI verification (`test_shim_abi.py`: 357/357 Android imports, 585 trampolines, SONAME/DT_NEEDED, kuser helper scan) and native ASan+UBSan concurrency/unit tests (`test_host_logic.c`: inverted cache flags, `MEMLIST` filter, async submit coalescing, duplicate mid-pass timestamps, `QUEUED` vs `RETIRED` checks, ring-full backpressure, DCVS hint, `os_compress`/`os_uncompress`).

## Staging & Running on MHI2Q (Non-Destructive `/ramdisk`)

Place the 4 Android `V@127.0` binaries (`libadreno_utils.so`, `libsc-a3xx.so`, `libGLESv2_adreno.so`, `libEGL_adreno.so`) alongside `libGLESv2.so.1` and `libEGL.so.1` (plus `libGLESv2.so` / `libEGL.so` symlinks) in `/ramdisk/adreno_v127` (or any directory — `adreno_wrapper.c` auto-discovers payloads next to `libGLESv2.so.1` via `dladdr()`), then prepend that directory to `LD_LIBRARY_PATH`:

```sh
export QFD_ADRENO_DIR=/ramdisk/adreno_v127
export LD_LIBRARY_PATH=/ramdisk/adreno_v127:$LD_LIBRARY_PATH
```

Key debug/tuning env vars: `QFD_GSL_ASYNC_SUBMIT=0|1`, `QFD_GSL_COALESCE=0|1`, `QFD_BINS_PER_SUBMIT=256`, `QFD_FORCE_GLES2=0|1`, `QFD_NO_SWAP_RB=0|1`, `QFD_SYNC_SWAP=0|1`, `QFD_SWAP_STATS=1`, `QFD_GSL_STATS=1`, `QFD_DUMP_BMP=/ramdisk/shot.bmp`.
