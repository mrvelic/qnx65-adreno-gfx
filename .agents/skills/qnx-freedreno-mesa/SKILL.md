---
name: qnx-freedreno-mesa
description: >-
  Patch-series management, Docker ARMv7 cross-build, NEON memcpy/memset wrap
  verification, non-destructive /ramdisk staging, runtime A/B env toggles, and
  profiling workflow for mesa-freedreno/ (Mesa Freedreno fd3 on QNX 6.5 /
  Adreno 320). Use when modifying Mesa patches or overlays, rebuilding
  libGLESv2.so.1, profiling glthread/fd3, or testing A/B Mesa knobs on the HU.
---

# Mesa Freedreno `fd3` QNX 6.5 Build, Staging & Profiling Workflow

## 1. Strict Patch-Series & Cross-Build Workflow
- `mesa-freedreno/build-mesa-qnx.sh` enforces that `build/mesa-freedreno-src` is either pristine `HEAD` or **exactly** matches `mesa-freedreno/patches/01..NN.patch`. Any unexported edit in `build/mesa-freedreno-src` fails the build immediately.
- **Adding a new patch `NN`:**
  1. Edit files in `build/mesa-freedreno-src` (and/or `mesa-freedreno/mesa-overlay/`).
  2. Export only the incremental delta on top of `01..(NN-1)` using a temporary `GIT_INDEX_FILE` matching `build-mesa-qnx.sh`: `GIT_INDEX_FILE=$tmp git -C build/mesa-freedreno-src read-tree HEAD`, apply `01..(NN-1)` with `--cached` (using absolute patch paths), then `GIT_INDEX_FILE=$tmp git -C build/mesa-freedreno-src diff > mesa-freedreno/patches/NN-<slug>.patch`.
  3. Run `make mesa` (or `./mesa-freedreno/build-mesa-qnx.sh`) — validates `01..NN` cleanly against `HEAD` and cross-builds via Docker `qnx65-mesa-builder:gcc15` (GCC 15.3.0 + binutils 2.47) with `--user "$(id -u):$(id -g)" -e HOME=/tmp`. Note: editing `mesa-qnx-armv7.ini` compiler flags requires removing `build/mesa-qnx-a3xx` first (Meson `configure` does not reload cross-file `c_args`).
- **Overlay-first modularization & patch hygiene:** Place QNX-specific subsystems in `mesa-freedreno/mesa-overlay/` (e.g. `glapi/qnx_glapi.c`, `gallium/qnx_mesa_mem.S`, `gallium/a3xx/fd3_tile_neon.{c,h}`) and keep numbered patches disjoint with zero superseded churn across commits.
- **Adreno 320 `TILE_4X4`, `QFD_UCHE_PAD`, and `fd3_tile_neon` invariants:** `TPL1` (`fd3_texture.c`, `fd3_emit.c`), `RB_MRT`, and `RB_COPY_DEST` (`fd3_gmem.c`) require **`4 * pitch_bytes`** and **`PITCHALIGN + 2`** when `tile_mode == TILE_4X4`, tight `align(h, 4)` height (`QFD_TTILE_TIGHT_H=1`), and consistent `fd3_pipe2swap(format)` across `emit_mrt`, `emit_gmem2mem_surf`, and `fd3_fast_clear.c` (never override tiled `WXYZ` formats with `WZYX`). `fd3_tile_neon.{c,h}` keeps `< 16` tiles, `1 bpp`, and edges in pure-integer scalar loops (zero lazy-VFP traps) and outlines 4bpp/2bpp 64B WC bursts (`QFD_NOINLINE`); verify regressions with `mesa-freedreno/test_tile4x4.c` under QEMU QNX 6.5 (26,460 cases).
- **Assembler guard, lazy-VFP elimination, `glthread` & shader-cache invariants:**
  - `mesa-overlay/util/qnx_compat.h` is force-included globally via `-include`; keep its C declarations guarded by `#ifndef __ASSEMBLER__` so `.S` sources (`qnx_neon_mem.S`, `qnx_mesa_mem.S`) assemble cleanly. In `qnx_compat.c`, guard inline-asm `.fpu` switches with `#ifndef __ARM_NEON` so GCC 15 `d16–d31` allocation under `-mfpu=neon-vfpv4` assembles cleanly.
  - **Lazy-VFP trap elimination (`-fno-tree-vectorize` + `qnx_mesa_mem.S`):** Live MHI2Q sampling showed ~44% of Mesa CPU samples were `#UND` lazy-VFP traps on small `memset`/`memcpy` and auto-vectorized integer hot paths. `mesa-qnx-armv7.ini` passes `-fno-tree-vectorize`, cold float helpers are outlined (`ATTRIBUTE_NOINLINE`), and `qnx_mesa_mem.S` handles `< 256B` `memcpy`/`memmove` and `< 512B` `memset` with pure-integer 4B-aligned `ldmia`/`stmia` before tail-calling `__qfd_neon_*` (`qnx_neon_mem.S`).
  - **FAT32-safe on-disk shader cache (`13-qnx-shader-disk-cache.patch`):** Uses `DISK_CACHE_SINGLE_FILE` (`foz_db`, 2 append-only files, 64 MiB cap, 1 writer thread), extracts ELF32 `NT_GNU_BUILD_ID` via `dladdr()` → `PT_NOTE`, keeps `stored_keys` in heap RAM (no `MAP_SHARED` `index` on FAT32), tolerates `flock()` `ENOSYS`/`EINVAL` on `fs-dos.so`, honors `MESA_SHADER_CACHE_DIR` / `XDG_CACHE_HOME` / `QFD_CACHE_DIR`, and falls back to `"rb"` read-only hits when storage is RO.
  - **`QFD_GLTHREAD=1` + `QFD_TC=0` invariants:** (1) `PIPE_MAP_THREAD_SAFE` transfers invoked from `tid 1` must be `calloc`/`free`'d in **both** `fd_resource_transfer_map()` and `fd_resource_transfer_unmap()` (never `slab_free(&ctx->transfer_pool)` concurrently with `tid 20`); (2) QNX fast glapi dispatch (`_qfd_fast_Dispatch`/`_qfd_fast_Context`) must keep `glthread` (`tid 20`) TLS-only (`_mesa_glapi_set_glthread_{dispatch,context}`) and read TLS directly inside cold `_mesa_make_current()`, `st_api_make_current()`, and `st_destroy_context()` to prevent unbound-thread aliasing or teardown `SIGSEGV`; (3) call `_mesa_glthread_finish()` before `st_api_make_current()` in `MakeCurrent`, `DestroyContext`, and `ReleaseThread`.
  - `build-mesa-qnx.sh` flattens Meson 1.7 + binutils 2.47 thin `.a` archives (`!<thin>`) into standalone archives via `ar -M` before copying into `dist/mesa-freedreno/`.
  - `libGLESv2.so.1` statically wraps `memcpy`/`memset`/`memmove` (never pass `-finline-stringops`, which turns variable-size `util_copy_rect` `memcpy()` into a byte loop), seals `.dynsym` via `mesa-overlay/gallium/qnx/qnx_glesv2.map` (`gl*`, `egl*`, `qnx_egl_*` only), and links `-Wl,--exclude-libs,libstdc++.a:libgcc.a:libgcc_eh.a -Wl,-z,nodelete` (never `-Wl,--exclude-libs,ALL`, which hides `libglapi_bridge.a`'s `gl*` exports).
  - After every build, verify `qnx-check-so`, zero dynamic `memcpy`/`memset`/`memmove` imports, `util_copy_rect` calling `__wrap_memcpy`, clean `NEEDED` (`libz.so.2`, `libm.so.2`, `libc.so.3`), and run a QEMU QNX 6.5 `dlopen(RTLD_NOW)` smoke test loading `libEGL.so.1` and `libGLESv2.so.1` before staging to the HU:
    ```sh
    readelf -d dist/mesa-freedreno/libGLESv2.so.1 | rg "NEEDED|SONAME"
    readelf --dyn-syms -W dist/mesa-freedreno/libGLESv2.so.1 | rg " (__wrap_)?(memcpy|memset|memmove)\b"
    ```

## 2. Non-Destructive HU Staging & Packaging
- **Stage before touching `/mnt/app`:**
  1. Upload candidate `dist/mesa-freedreno/{libGLESv2.so.1,libEGL.so.1,qnx-freedreno-gles2-bench}` (and optional `dist/benchmarks/qnx_swap_bench` or `build/mesa-freedreno/qfd_egl_selftest`) into `/fs/sda0/mesa_new/`.
  2. Create symlinks in `/ramdisk/mesa_new/` (`libGLESv2.so{,.1}`, `libEGL.so{,.1}`) — `/fs/sda0` is FAT32 and rejects symlinks, and `/ramdisk` has only ~20 MB total.
  3. Prepend `/ramdisk/mesa_new:` to `LD_LIBRARY_PATH` ahead of stock `/mnt/app/eso/lib` and `/mnt/app/armle/lib` when launching the target client or benchmark.
- **Verification order:**
  1. `dEQP-GLES2` / `dEQP-GLES3` (invoke `deqp-gles2` directly with `/ramdisk/mesa_new` containing unversioned `libEGL.so`/`libGLESv2.so` symlinks *before* stock libs; pass `--deqp-surface-type=pbuffer --deqp-surface-width=256 --deqp-surface-height=256 --deqp-gl-config-name=rgba8888d24s8`; use `dEQP-GLES2.functional.fragment_ops.depth.*`, not `functional.depth.*` which matches 0 tests).
  2. `qnx-freedreno-gles2-bench` (0 GL errors) and `qfd_egl_selftest` (3-buffer swap + FBO/depth blit + TLS isolation).
  3. `qnx_swap_bench` (`--mode sweep` / `--mode stress`) and target GLES applications with hardware-scanout screenshots.
- **Package for downstream consumers:** Run `make package` to generate `dist/qnx65-adreno-gfx-mesa-<rev>.tar.gz` (stripped `lib/`, unstripped `.debug` `symbols/`, `bin/qnx-freedreno-gles2-bench`, `include/{EGL,GLES2,GLES3,KHR}`, `MESA_COMMIT`, `SHA256SUMS`), and remove temporary `/fs/sda0/mesa_new` & `/ramdisk/mesa_new` staging dirs when done.

## 3. Key Runtime A/B Env Toggles (`libGLESv2.so.1`)
| Env Var | Default | Purpose |
| :--- | :---: | :--- |
| `QFD_GLTHREAD` | `1` | Async Gallium `glthread` command batching (`0` disables) |
| `QFD_FAST_GLAPI` | `1` | Single-active-GL-thread fast glapi dispatch bypassing `__emutls_get_address` (`0` forces full TLS lookup) |
| `QFD_SHADER_CACHE` | `1` | Persistent `foz_db` GLSL/`ir3` shader cache (`0` or `MESA_SHADER_CACHE_DISABLE=1` disables) |
| `QFD_SPLIT_TEX_DIRTY` | `1` | Split `FD_TEX_SUB_SAMPLER` vs `FD_TEX_SUB_VIEW` dirty tracking |
| `QFD_SKIP_REDUNDANT_PROG` | `1` | Skip redundant `fd3_program_emit()` + `HLSQ_FLUSH` on FBO-only or identical program binds |
| `QFD_FAST_TEX_SUBDATA` | `1` | Direct BO map + NEON copy fast path for idle linear 2D `fd_texture_subdata()` |
| `QFD_V127_HW_REGS` | `1` | 6 A320 mode/cache regs (`0x0e43`, `0x0f03`, `0x0ee0`, `0x0ea6`, `L0MODE=1`, `MAXTHRESHOLD=8`) + dynamic `FOUR_QUADS`/`TWO_QUADS` |
| `QFD_POSTDRAW_HLSQ_CLEAR` | `1` | Clear `HLSQ_CONTROL_0_REG` `SPSHADERRESTART \| SPCONSTFULLUPDATE` post-draw |
| `QFD_SKIP_2BIN_PASS` | `1` | Skip `batch->binning` + `draw_patches` on `<= 2` tiles (`480×272` FBOs) |
| `QFD_SKIP_TILE_WFI` | `1` | Skip redundant per-tile `HLSQ_FLUSH` / `fd_wfi()` |
| `QFD_A3XX_FP16` | `1` | A320 `mediump` → FP16 ALU + FS output lowering |
| `QFD_A3XX_FP16_IN` | `1` | Lower `mediump` FS varyings (`nir_var_shader_in`) to FP16 on A3xx (`0` disables) |
| `QFD_A3XX_FP16_TEX` | `2` | A3xx 16-bit texture lowering via `nir_opt_16bit_tex_image` (`2` = `sam.f16` dest + 16-bit tex srcs/projector, `1` = dest only, `0` = off) |
| `QFD_ASYNC_PIPELINE` | `1` | Non-blocking 3-buffer EGL swapchain validation + 0-IPC `qnx_pick_next_buf()` (`0` restores synchronous per-frame wait/resize probe) |
| `QFD_TTILE` | `1` | Adreno 320 `TILE_4X4` textures/FBOs + NEON CPU swizzler (`0` disables) |
| `QFD_UCHE_PAD` | `1` | 128B-step stride padding breaking 2048B UCHE/DRAM-bank conflicts (`0` disables; `>= 2` includes mipmapped textures) |
| `QFD_TTILE_TIGHT_H` | `1` | Tight `align(h, 4)` tiled slice height avoiding PoT VRAM bloat (`0` restores PoT height) |
| `QFD_BO_SLAB` | `1` | 1 MiB GSL-backed slab suballocator for small BOs (`<= QFD_BO_SLAB_MAX`, default 128 KiB; `0` disables) |
| `QFD_BO_ALIGN_PROMOTE` | `0` | Opt-in only (keep `0` default: `> 4 KiB` alignment triggers QNX GSLKernel `/dev/mem` `SEGV_MAPERR`) |
| `QFD_CHIP_ID` | `0x03020002` | Avoids false-positive `is_a3xx_p0()` dummy draws from GSL `0x03020000` |
| `QFD_WC_REMAP` | `1` | `0x441` Write-Combining BO/ringbuffer alias (auto-falls back if unprivileged; `0` disables; `QFD_WC_DEBUG=1` logs remap status) |
| `QFD_*_CPU` (`RENDER`/`GLTHREAD`/`SUBQ`/`SWAP`) | `-1` | Opt-in CPU pinning (keep `-1` default to avoid QNX `RUNMASK` inheritance) |
| `QFD_BATCH_FENCE_LAZY` | `0` | Opt-in lazy per-batch `fd_pipe_fence_create` on A3xx |
| `QFD_PROGRAM_BINARY` | `0` | Opt-in Mesa program binaries (`0` hides `GL_OES_get_program_binary` / `NumProgramBinaryFormats=0` on QNX so Qualcomm-binary clients fall back cleanly to GLSL + `foz_db`) |
| `QFD_RELAXED_ES` | `0` | Opt-in Mesa `allow_glsl_relaxed_es` (relaxes GLSL ES 1.00 cross-stage uniform precision mismatch and mixed ES versions) |
| `QFD_EGL_TRACE` | `0` | Log EGL config/surface/context/make-current/swap calls to `stderr` |
| `QFD_SHADER_TRACE` | `0` | Log release-build GLSL compile/link/binary failures directly to `stderr` (`1` = failures, `all`/`2` = all compiles/links) |

## 4. Profiling & Symbolization Notes
- Unstripped ELF symbols matching deployed basenames (`libGLESv2.so.1`, `libEGL.so.1`) are automatically mirrored to `dist/symbols/` alongside `dist/mesa-freedreno/*.debug` on every `make mesa` build for off-target profiler symbolization (`addr2line` / sampling profilers keyed by on-target basename).
- On FAT32 `/fs/sda0`, 1970 mtimes clamp to `Jan 01 1980`, so sort captured logs/traces by filename rather than `ls -t`.
- Inspect per-thread QNX state (`RUN`/`RDY`/`COND`/`REPLY`) alongside exact instruction offsets to separate GPU saturation (`submit_queue` `REPLY`), `glthread` CPU saturation, and sticky `#UND` lazy-VFP traps (all samples landing on the 1st NEON instruction `vld1.8`/`vdup.8` with `0` on the loop body indicates sticky `#UND` traps in `st.ip`, not true copy bandwidth).
