---
name: qnx-android-adreno-shim
description: >-
  Architecture, verified Android-to-QNX ABI translations, host regression suite, and
  non-destructive /ramdisk staging workflow for adreno-v127-shim/ (Android ARMv7
  Adreno 320 V@127.0 GLES3/EGL driver on QNX 6.5.0). Use when editing, debugging,
  testing, or profiling the Android Adreno shim in this repository.
---

# Android Adreno 320 (`V@127.0`) QNX 6.5.0 Shim Runbook

## 1. Payload & Loader Architecture
- **Driver payload (`build/adreno-v127-blobs/` or `${QFD_ANDROID_V127_DIR}`):** `libadreno_utils.so`, `libsc-a3xx.so`, `libGLESv2_adreno.so`, `libEGL_adreno.so` (fetched & SHA-256 verified from Google's official AOSP Nexus 7 2013 `flo` `MOB30X` Qualcomm driver archive via `./build.sh fetch-blobs`).
- **No Android `libc++.so` binary needed:** The 14-symbol C++ ABI shim resolves all 357/357 imports across all 4 Android DSOs (`libsc-a3xx.so` statically embeds LLVM).
- **Custom ARM32 ELF loader (`adreno-v127-shim/android_elf_loader.c`):** Handles non-zero `min_vaddr` load bias, `DT_REL`, APS2 SLEB128 `DT_ANDROID_REL`, `JMPREL`, `DT_GNU_HASH`, `PT_ARM_EXIDX`, `MS_INVALIDATE_ICACHE`, and `INIT_ARRAY`.
- **Mandatory Linux ARM32 kuser helper patching:** Before `mprotect`ing executable `PT_LOAD` segments, scan 4-byte-aligned literal pools in `libGLESv2_adreno.so` and patch `0xffff0fa0` (×5 `__kuser_memory_barrier`) and `0xffff0fc0` (×43 `__kuser_cmpxchg`) to QNX ARMv7 replacements in `arm_setjmp.S`.

## 2. Verified Android ↔ QNX 6.5.0 ABI Translations (Ghidra-Verified)
### Bionic / POSIX (`bionic_shim.c`, `arm_setjmp.S`)
- **`jmp_buf` size mismatch:** QNX `sizeof(jmp_buf)` (272B) > Bionic (256B). Route `setjmp`/`longjmp` to the safe 104B ARMv7 assembly implementation in `arm_setjmp.S`.
- **4-byte Bionic sync primitives:** Wrap Bionic's 4-byte `pthread_mutex_t`, `pthread_cond_t`, and `pthread_once_t` around heap-allocated QNX structs (using volatile-read fast-paths instead of unconditional `__sync_fetch_and_add(..., 0)`).
- **`pthread_create` / `os_thread_create`:** Ignore Bionic `pthread_attr_t` layout and **mask all signals (`sigfillset` + `pthread_sigmask`) around thread creation** so worker threads never steal Audi HMI's `SIGRTMIN` (41).
- **Constant translations:** `MAP_ANONYMOUS` (`0x20 -> 0x80000`), `CLOCK_MONOTONIC` (`1 -> 2`), `open` `O_*` flags, `stat`/`fstat`/`lstat`/`uname` struct layouts.
- **NEON `memcpy`/`memset`:** Link `neon-mem/qnx_neon_mem.S` directly into `libGLESv2.so.1` and route all Android `memcpy`/`memset`/`__memcpy_chk`/`__aeabi_*`/`os_memcpy`/`os_memset`/`gsl_memory_*` calls to `qnx_neon_memcpy`/`qnx_neon_memset`.

### GSL & OS Helpers (`gsl_shim.c`)
- **`gsl_memdesc_t` & verbatim 32-byte QNX wire preservation:** Android 40B (`hostptr, pad, gpuaddr64, size32, pad, flags32, id32, mmapsize32, pad`) ↔ QNX 32B `qnx_gsl_memdesc32_t` (`+0x00 hostptr`, `+0x08 gpuaddr`, `+0x10 size_lo`, `+0x14 priv`, `+0x18 kva`, `+0x1c qflags`). **Never reconstruct `q->flags` into `+0x18` (`kva`)** on free/cacheop (causes `smmu_unmap_pt` status 95 + `kgsl_pers_freepmem` lookup failure and leaks 100% of churned PMEM). Cache every allocated `qnx_gsl_memdesc32_t` verbatim in `gsl_shim.c`'s mutex-guarded 4096-bucket hash table (keyed by `gpuaddr` with `hostptr` fallback) and pass it unmodified to `free_pure`, `freememontimestamp_pure`, and `cacheoperation`.
- **`gsl_ibdesc_t`:** Android 24B ↔ QNX 16B. When `flags & 1` (`GSL_CMDBATCH_FLAG_MEMLIST`), **filter out alloc-list entries where `(ctrl & 3) != 0`** before calling QNX `gsl_command_issueib_sync`.
- **Inverted cache-mode enum (CRITICAL):** Android `0<<26 = WRITECOMBINE, 1<<26 = UNCACHED`; QNX `GSLKernel-A320.so` `0<<26 = UNCACHED, 1<<26 = WRITECOMBINE`. Translate `0x00000000 <-> 0x04000000` in `translate_alloc_flags()`, preserve original Android flags in `out_md->flags`, and fast-path WC/UC `gsl_memory_cacheoperation()` to ARMv7 `dsb`.
- **`panelSettings_t` (`0x750` bytes):**
  - `+0x008` (`flags_ext`): set bit 30 (`0x40000000u`) to switch default surfaces from `RGBA_8888 (0x0f)` to hardware `BGRA_8888 (0x14)` matching QNX `SCREEN_FORMAT_RGBA8888` (fixes R↔B swap at zero cost; toggle via `QFD_NO_SWAP_RB=1`).
  - `+0x170`: bins-per-submit (`256`, configurable via `QFD_BINS_PER_SUBMIT`).
- **Async Coalescing GSL Submit Worker (`"GSL subq"`):**
  - Set `qflags |= 0x80000080u` on `gsl_context_create` for client-supplied strictly increasing timestamps (`1..0xfffffffe`).
  - `rb_cmdbuffer_issue` reuses the same timestamp across mid-renderpass IB chunks: `checktimestamp` and `freememontimestamp` must check both in-flight and queued ring items (`item.ts <= ts`), and `shim_gsl_syncobj_wait` must drain before waiting.
  - Keep condvar signaling waiter-gated and pin worker off Thread 1 (`QFD_GL_CPU=0`, `QFD_SUBQ_CPU=3`, `QFD_SWAP_CPU=3`) to avoid QNX lazy-VFP preemption traps.
- **`os_*` helper invariants:** `os_mutex_create` **must** use `PTHREAD_MUTEX_RECURSIVE` (else `libEGL_adreno.so` deadlocks); `os_tls_alloc` returns `pthread_key + 1` (`-1` on error); `os_timedWaitOnSemaphore` timeout is in **seconds**; `os_timestamp` returns `int64_t` **milliseconds**; `os_compress`/`os_uncompress` are safe as symmetric NEON identity copies (`core_glLinkProgram` allocates `src_len + 0x200`).

### QNX Screen Subdriver (`qnx_eglsub_screen.c`, `adreno_wrapper.c`)
- **`drv[6]` (`FixupConfig`):** Enable `EGL_WINDOW_BIT` (`cfg[0xf] |= 4`) on 8-8-8-8 configs while keeping all configs valid for Pbuffers (required by RetroArch and dEQP).
- **`drv[21]` (`GetSurfaceAttributes`):** `{w, h, 32, stride_bytes, 0, 0}`; **`drv[26]` (`GetPixelOffsets`):** `{r=16, g=8, b=0, a=24}`.
- **Swapchain (`drv[0xe]`):** Enforce 1-frame `swap_in_progress` gate (`libscreen` deadlocks on 2 concurrent `DEFER(4)` posts), run `eglTimestampListWait` + `FLUSH(8)` + `gsl_device_send_swap_buffer_msg(swap_interval)` on `"GLscrn updater"` (`SCHED_FIFO` prio 25), and query/propagate `SCREEN_PROPERTY_SWAP_INTERVAL (0x2d)`.
- **`adreno_wrapper.c`:** Wrap `eglCreatePbufferSurface` (sanitize `EGL_DONT_CARE (-1) -> 64` for QNX dEQP), `glGetString` (`QFD_FORCE_GLES2=1`), and `eglGetProcAddress` (return wrapped functions, and fall back to `android_elf_dlsym(g_dso_gles2 / g_dso_egl)` for core GLES2/3 and EGL 1.4 symbols because Android `V@127.0` `libEGL_adreno.so` lacks `EGL_KHR_get_all_proc_addresses`).

## 3. Build, Test, Stage & Verify Workflow
1. **Cross-build & host regression suite (must pass before touching HU):**
   ```bash
   ./adreno-v127-shim/build.sh && ./adreno-v127-shim/run_tests.sh
   ```
   Verifies: 357/357 Android imports resolved, 372 `gl*` + 213 `egl*` + NEON exports, kuser literal scan (`{0xffff0fc0: 43, 0xffff0fa0: 5}`), and ASan+UBSan (`-fno-sanitize-recover=all`) host concurrency tests.
2. **Payload discovery (`adreno_wrapper.c`):** Checks `QFD_ADRENO_DIR`, then `dladdr()` self-directory (locates the 4 Android `.so` payloads alongside `libGLESv2.so.1` automatically), then `/ramdisk/adreno_v127` and `/opt/adreno_v127`.
3. **Live validation order on HU:**
   - **dEQP sanity** (`--deqp-surface-width=256 --deqp-surface-height=256 --deqp-gl-config-name=rgba8888d24s8`): `info`, `prerequisite`, `depth_stencil_clear`, `flush_finish`, `buffer.write.basic`.
   - **Synthetic perf:** `/ramdisk/qnx_gles2_bench` (0 GL errors).
   - **Live games + screenshots:** WipEout Pure `.state3`, God of War `.state1`, Ape Escape with `QFD_DUMP_BMP=/tmp/shot.bmp` (or `/mnt/app/armle/usr/bin/screenshot`), saved as PNGs in `build/screenshots/`.
