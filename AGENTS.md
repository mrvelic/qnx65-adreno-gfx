---
description: Workspace rules and QNX 6.5 / Adreno 320 engineering invariants for qnx65-adreno-gfx.
---

# `qnx65-adreno-gfx` Workspace Rules

## 1. Git & Clean-Room Hygiene
- **Never `git push`** unless explicitly instructed; keep work in clean, logical local commits.
- Never hardcode machine-local backup paths in repo scripts or docs; pass external Android `V@127.0` blob directories via `QFD_ANDROID_V127_DIR`.
- Document only clean-room technical findings, binary disassembly/symbol observations, and live hardware measurements.
- Keep `neon-mem/qnx_neon_mem.S` self-contained and verify every change via `make neon-mem && make test` (Unicorn ARMv7-A NEON + Strongly-Ordered alignment suite).

## 2. Skills & Verification Workflow
- Read `.agents/skills/qnx-freedreno-mesa/SKILL.md` before modifying Mesa patches or overlays.
- Read `.agents/skills/qnx-android-adreno-shim/SKILL.md` before modifying `adreno-v127-shim/`.
- After every Mesa build (`make mesa`), run `make test` (verifies `qnx-check-so`, zero dynamic `memcpy`/`memset`/`memmove` imports, clean `NEEDED` `libz.so.2`/`libm.so.2`/`libc.so.3`, and host tests) plus QEMU QNX 6.5 `dlopen(RTLD_NOW)` smoke tests (`../qnx65-armv7-toolchain/tests/qemu-run.sh`).
- After every shim build (`make adreno-shim`), run `make test` (or `ctest --preset host-test -R adreno_shim` for 357/357 Android imports, 585 trampolines, kuser scan, and ASan+UBSan concurrency suite).

## 3. Confirmed Anti-Patterns (Do Not Re-Attempt)
- **Mesa `u_threaded_context` (`QFD_TC=1`) on A320:** Causes 128B const-upload over-reads, 5000ms GPU hangs, and HU watchdog reboots.
- **Disabling A320 hardware binning (`FD_MESA_DEBUG=nobin`):** Adds +5 ms GPU time on heavy scenes.
- **Default Render-thread CPU-0 pinning (`QFD_RENDER_CPU=0`):** Child threads spawned after `eglMakeCurrent()` inherit QNX `RUNMASK=CPU 0`; keep all `QFD_*_CPU` defaults at `-1` (opt-in).
- **GCC 15 `-finline-stringops` on ARMv7:** Expands variable-size `memcpy()` (e.g., `util_copy_rect`) into a 1-byte `ldrb`/`strb` loop instead of calling `__wrap_memcpy`.
- **Default BO alignment promotion `> 4 KiB` (`QFD_BO_ALIGN_PROMOTE=1`):** Bypasses `libGSLUser.so`'s slab allocator into direct `GSLKernel` aligned allocations and causes intermittent `/dev/mem` `SEGV_MAPERR` faults on live QNX 6.5 hardware; keep `QFD_BO_ALIGN_PROMOTE=0` by default.

## 4. Target Hardware & QNX 6.5 Invariants
*(Full contributor reference with rationale and mitigations: [docs/qnx65-platform-quirks.md](docs/qnx65-platform-quirks.md).)*
- **Silicon & Fixed Clocks:** APQ8064 / Snapdragon 602A — 4× Krait r1p0 @ **1512 MHz fixed**, 2 MiB L2 @ **1134 MHz**, Write-Through L1D (64B lines), VFPv4-D32 + NEON FMA + `SDIV`/`UDIV`; Adreno 320 v2.2 (`chip_id = 0x03020002`, 512 KiB GMEM, **400 MHz fixed GPU clock** — map `GSLKernel-A320.so`'s `0x03020000` to `0x03020002` to avoid false-positive A3xx p0 dummy draws).
- **SMMU & Memory Attributes:** Keep GSL BO allocation alignment at `0x000c0000` (4 KiB). `PROT_NOCACHE` maps Strongly-Ordered; `shm_ctl_special(SHMCTL_PHYS, 0x441)` maps true Normal Non-Cacheable / Write-Combining (`QFD_WC_REMAP=1` by default, with automatic fallback if unprivileged; set `QFD_WC_REMAP=0` to disable).
- **QNX 6.5 Threading, Sync & Signals:** Use waiter-gated condvars, atomic+condvar futex (`UTIL_QUEUE_FENCE_QNX`, never `sched_yield()` spin-wait loops), `CLOCK_MONOTONIC` on timed condvars, `-fno-tree-vectorize` + pure-integer small `memcpy`/`memset` fast paths to eliminate lazy-VFP `#UND` traps, and mask async/RT signals (`sigfillset` + `sigdelset` for synchronous fault signals `SIGSEGV`/`SIGBUS`/`SIGFPE`/`SIGILL`/`SIGTRAP`) around worker thread creation so native workers never steal `SIGRTMIN` (41).
- **QNX Screen & GSL Safety:** Never `kill -9` GSL/Screen clients. Use 2–3 Screen buffers (never 4); `SCREEN_FORMAT_RGBA8888` is LE **`B8G8R8A8_UNORM`**; enforce a 1-frame in-flight gate on `DEFER(4)` before `FLUSH(8)`, and serialize all `screen_{get,set}_window_property_*` calls against `FLUSH(8)`. GSL contexts must pass `0x02` (`NO_GMEM_ALLOC`) and never `0x10`/`0x20`.
- **Toolchain:** Cross-build via `qnx65-armv7-toolchain:latest` / `qnx65-mesa-builder:gcc15` with `--user "$(id -u):$(id -g)" -e HOME=/tmp` on NFS; never enable RunFast/`FZ|DN` via `vmsr fpscr`.
