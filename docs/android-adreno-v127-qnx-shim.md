# Android Adreno 320 `OpenGL ES 3.0 V@127.0` on QNX 6.5.0 (Audi MHI2Q): Shim Architecture, RE Verification & Benchmarks

> **Target Hardware:** Audi MHI2Q Head Unit — Qualcomm APQ8064 / Snapdragon 602A (4× 1512 MHz Krait ARMv7, Adreno 320 GPU) running QNX Neutrino 6.5.0.  
> **Driver Payload:** Android ARMv7 `OpenGL ES 3.0 V@127.0` (`libadreno_utils.so`, `libsc-a3xx.so`, `libGLESv2_adreno.so`, `libEGL_adreno.so`) from LineageOS 17.1 Nexus 7 2013 (`flo`, APQ8064 / Adreno 320).  
> **Shim Implementation:** [tools/qnx-adreno-shim/](../../tools/qnx-adreno-shim/) (`libGLESv2.so.1` + `libEGL.so.1` drop-in replacement).  
> **Companion Docs:** [a320-architecture-and-optimizations.md](./a320-architecture-and-optimizations.md) · [stock-swapchain-and-qnx-re.md](./stock-swapchain-and-qnx-re.md) · [a320-external-driver-re-and-optimization-opportunities.md](./a320-external-driver-re-and-optimization-opportunities.md)

---

## 1. Motivation & High-Level Architecture

Both the Audi MHI2Q (QNX 6.5.0) and the Nexus 7 2013 `flo` (Android) run on the exact same **Qualcomm APQ8064 ARMv7-A softfp** CPU + **Adreno 320 (Oxili)** GPU hardware. While the stock MHI2Q QNX driver (`V@6.0` / GLES 2.0) is from 2013 and Mesa Freedreno `fd3` has limited A3xx optimization focus, Android's `V@127.0` driver ships a mature, Qualcomm-tuned GLES 3.0 runtime and `libsc-a3xx.so` shader compiler.

Rather than rewriting the GLES 3.0 driver, [tools/qnx-adreno-shim/](../../tools/qnx-adreno-shim/) provides a drop-in QNX `libGLESv2.so.1` + `libEGL.so.1` pair that loads the 4 unmodified Android ELF `.so` files in-process on QNX 6.5.0 and bridges every OS, GPU, and display boundary natively:

```mermaid
flowchart TD
    APP["QNX Application (RetroArch / PPSSPP / dEQP / qnx_gles2_bench)"]
    EGLW["Drop-in libEGL.so.1 (213 egl* forwarder stubs)"]
    GLW["Drop-in libGLESv2.so.1 (372 gl* + 213 egl* trampolines & wrappers)"]
    LDR["Custom Android ARMv7 ELF Loader (android_elf_loader.c)"]
    BIONIC["Bionic + libc++ + NEON mem Shim (bionic_shim.c + qnx_neon_mem.S)"]
    ADRV["Android V@127.0 Payload: libEGL_adreno + libGLESv2_adreno + libsc-a3xx + libadreno_utils"]
    GSL["GSL ABI Translator + Async Coalescing Submit Worker (gsl_shim.c)"]
    SUB["Zero-Copy QNX Screen eglSubDriverMain (qnx_eglsub_screen.c)"]
    QGSL["QNX libGSLUser.so -> GSLKernel-A320.so (APQ8064 GPU)"]
    QSCR["QNX libscreen.so.1 (DEFER(4) + SCHED_FIFO FLUSH(8) -> MDP Scanout)"]

    APP --> EGLW --> GLW
    APP --> GLW
    GLW --> LDR --> ADRV
    ADRV <--> BIONIC
    ADRV <--> GSL --> QGSL
    ADRV <--> SUB --> QSCR
    SUB -.->|"gsl_smmu_map()"| GSL
```

---

## 2. Verified ABI & Reverse-Engineering Invariants

Every translation boundary in `tools/qnx-adreno-shim/` was verified directly against Ghidra/REA disassembly of the shipped Android `V@127.0` binaries and MHI2Q QNX `libGSLUser.so` / `GSLKernel-A320.so` / `eglsub-screen.so` libraries.

### 2.1 Custom In-Process Android ARMv7 ELF Loader (`android_elf_loader.c`)

QNX's native dynamic linker cannot directly `dlopen()` Android Bionic ELF binaries because of `DT_NEEDED` (`libc.so`, `libgsl.so`, `liblog.so`, `libc++.so`), Bionic ABI struct mismatches, and ARM unwind tables. Our custom loader:
- Maps `PT_LOAD` segments (`PF_R/W/X`) cleanly with page alignment, zeroes `.bss`, and handles `R_ARM_RELATIVE`, `R_ARM_GLOB_DAT`, `R_ARM_JUMP_SLOT`, `R_ARM_ABS32`, and `R_ARM_COPY`.
- Resolves inter-library symbols across the 4 loaded Android DSOs first (`libadreno_utils.so` → `libsc-a3xx.so` → `libGLESv2_adreno.so` → `libEGL_adreno.so`), then falls back to `gsl_shim_resolve()` and `bionic_shim_resolve()`.
- Registers `PT_ARM_EXIDX` sections so `__gnu_Unwind_Find_exidx()` supports C++ exception unwinding inside `libsc-a3xx.so`.
- Intercepts `dlopen` / `os_lib_map` so `libEGL_adreno.so`'s lookup of `eglsubAndroid.so` (`eglSubDriverMain`) binds directly to our native QNX Screen subdriver (`qnx_screen_eglSubDriverMain`).

### 2.2 Bionic ↔ QNX 6.5.0 Runtime Bridge (`bionic_shim.c` + `arm_setjmp.S` + `qnx_neon_mem.S`)

| Boundary | Android ARM32 Bionic | QNX 6.5.0 ARMv7 | Shim Handling |
| :--- | :--- | :--- | :--- |
| `pthread_mutex_t` | **4 bytes** (`0x0`, `0x4000`, `0x8000` static init) | **8 bytes** (`sync_t`) | Heap-allocated QNX `pthread_mutex_t*` stored in the 4-byte Bionic slot; lock-free volatile read on initialized fast-path (`v >= 0x10000`). |
| `pthread_once_t` | **4 bytes** (`2` = done) | **12 bytes** | Dedicated 4-byte wrapper with volatile read fast-path + mutex slow-path. |
| `pthread_create` | Android `pthread_attr_t` layout | QNX `pthread_attr_t` layout | Passes `NULL` attr and blocks all signals (`SIG_SETMASK`, especially QNX `SIGRTMIN=41`) around thread spawn. |
| `setjmp` / `longjmp` | Android `jmp_buf` (256 bytes, `r4-r11,sp,lr,d8-d15`) | Incompatible QNX `jmp_buf` | Custom ARMv7 assembly [arm_setjmp.S](../../tools/qnx-adreno-shim/arm_setjmp.S) preserving `r4-r11,sp,lr,d8-d15` (used by `libsc-a3xx.so` error recovery). |
| `stat` / `fstat` | 104-byte `bionic_stat32` | QNX `struct stat` | Explicit field-by-field translation (`shim_stat` / `shim_fstat`). |
| `uname` | 65-byte fields | 257-byte fields | Explicit translation (`shim_uname`) preventing stack smash. |
| `open()` `O_*` flags | Linux (`O_CREAT=0x40`, `O_TRUNC=0x200`, `O_APPEND=0x400`) | QNX (`O_CREAT=0x100`, `O_TRUNC=0x400`, `O_APPEND=0x008`) | Bit-level flag translator in `shim_open()`. |
| `memcpy` / `memset` | Bionic NEON `memcpy`/`memset` | Scalar `libc.so.3` (`BuildID cc5d5af4...`) | Links Unicorn-verified [qnx_neon_mem.S](../../tools/qnx-neon-mem/qnx_neon_mem.S) as internal `qnx_neon_memcpy`/`qnx_neon_memset` (`PROT_NOCACHE` safe, preserves `q4-q7`) for all Android `memcpy`, `memset`, `__memcpy_chk`, `__memset_chk`, `__aeabi_memcpy`, `__aeabi_memset`, `os_memcpy`, `os_memset`, and `gsl_memory_*`. |
| `__aeabi_memset` | `(void *dst, size_t n, int c)` | Standard `(dst, c, n)` | Swaps `n` and `c` before invoking `qnx_neon_memset`. |

### 2.3 GSL ABI Translator (`gsl_shim.c`)

Verified via Ghidra on Android `libgsl.so` / `libGLESv2_adreno.so` vs QNX `libGSLUser.so` / `GSLKernel-A320.so`:

1. **Indirect Buffer (`ibdesc`) Struct Layout & `MEMLIST` Filtering:**
   - Android `V@127.0` passes 24-byte `gsl_ibdesc_t` entries (`uint32_t gpuaddr_lo, gpuaddr_hi, hostptr, sizedwords, ctrl, pad`), and sets `GSL_CMDBATCH_FLAG_MEMLIST` (bit 0) to mix allocation-list entries (`(ctrl & 3) != 0`) into the IB array.
   - QNX `libGSLUser.so` expects 16-byte `qnx_gsl_direct_ib32_t` entries (`gpuaddr_lo, 0, sizedwords, 0`) and rejects `MEMLIST` entries.
   - `shim_gsl_command_issueib_sync` strips `(flags & 1) && ((ctrl & 3) != 0)` and zero-length entries, packs 16-byte QNX descriptors, and clears bit 0 in `qflags`.

2. **Inverted Cache-Mode Enum (Bits 26..27 of `memflags`):**
   - Verified in Android `libgsl.so` (`ioctl_kgsl_sharedmem_alloc`) vs QNX `GSLKernel-A320.so`:
     - **Android KGSL:** `0<<26 = WRITECOMBINE`, `1<<26 = UNCACHED`, `2<<26 = WRITETHROUGH`, `3<<26 = WRITEBACK`
     - **QNX GSLKernel:** `0<<26 = UNCACHED`, `1<<26 = WRITECOMBINE`, `2<<26 = WRITETHROUGH`, `3<<26 = WRITEBACK`
   - `translate_alloc_flags()` swaps `0x00000000 ↔ 0x04000000`, preserves alignment bits `16..23` (default 4K), strips Android-only bits (`USE_CPU_MAP 0x10000000`, `GPUONLY 0x8`), stores original Android flags in `out_md->flags`, and translates again inside `android_to_qnx_md()`.
   - `shim_gsl_memory_cacheoperation()` fast-paths WC and UC mappings (`acache == 0 || acache == 0x04000000`) to a single ARMv7 `dsb` instruction (zero IPC).

3. **Context Creation `USER_GENERATED_TS` Bit Translation & True Client Timestamps:**
   - Verified in QNX `libGSLUser.so` `next_timestamp()` (`0x150e8`): setting **both** bit 31 (`0x80000000`) and bit 7 (`0x80`, `QNX_GSL_CONTEXT_FLAG_USER_GENERATED_TS`) in `gsl_context_create()` enables strictly-increasing client-generated timestamps.
   - When the Async Submit Worker is enabled (`QFD_GSL_ASYNC_SUBMIT=1`, default), `shim_gsl_context_create()` sets `qflags |= 0x80000080u` so `shim_gsl_command_issueib_sync()` can assign monotonic timestamps (`1..0xfffffffe`) on Thread 1 in O(1) even when Android passes `*timestamp == 0`, while preserving monotonic ordering across coalesced batches.

4. **Hardware R↔B Channel Order (`panelSettings_t` `flags_ext` Bit 30):**
   - QNX `SCREEN_FORMAT_RGBA8888` scans out little-endian `[B, G, R, A]` bytes.
   - Verified via Ghidra on `libEGL_adreno.so` (`eglSetSurfaceDescriptor`) and `libGLESv2_adreno.so` (`FUN_0005e1dc`): setting bit 30 (`0x40000000`) in `panelSettings[+0x008]` (`flags_ext = 0x16008121 | 0x40000000`) configures default window surfaces to `BGRA_8888 (0x14)` directly in Adreno RB hardware at zero runtime cost, while `glReadPixels(GL_RGBA)` still returns standard RGBA. Toggleable via `QFD_NO_SWAP_RB=1`.

5. **Binning Batching (`panelSettings[+0x170]`):**
   - Android's default `-8` flushes every binning pass and every 8 bins (cheap on Linux ioctl, expensive over QNX `MsgSend` IPC).
   - Setting `panelSettings[+0x170] = 256` (`QFD_BINS_PER_SUBMIT`, default `256`) batches all bins of a renderpass into a single submission.

6. **Program Binary / EGL Blob Cache (`os_compress` / `os_uncompress`):**
   - Verified via Ghidra (`core_glLinkProgram` `0x69b88` and `FUN_00069754`): `libGLESv2_adreno.so` allocates `dst` with `src_len + 0x200` bytes and does **not** check the return value of `os_compress()` / `os_uncompress()`.
   - Returning `-1` without copying would hand back a zero-filled cache key/blob. Implementing both as symmetric identity copies (`qnx_neon_memcpy` + `*dst_len = src_len`) satisfies the exact contract with zero compression overhead.

7. **Verified Command Buffer Pool (`FUN_0007e028`):**
   - `panelSettings[+0x1cc] = 0` selects the maximum 64 KB (`0x10000`) IB chunk size, and `panelSettings[+0x00c] & 0x40` (`0x10030042`) enables the 16-entry per-context IB BO pool so steady-state frames avoid `gsl_memory_alloc_pure` IPC churn.

### 2.4 Zero-Copy QNX Screen Subdriver (`qnx_eglsub_screen.c`)

- Queries `SCREEN_PROPERTY_RENDER_BUFFER_COUNT` and `SCREEN_PROPERTY_RENDER_BUFFERS` (up to 3 buffers) from the QNX `screen_window_t`.
- Maps each Screen buffer's host pointer directly into the Adreno 320 SMMU via `gsl_smmu_map(..., QNX_GSL_SMMU_FLAGS_EGLSUB_SCREEN)` — **zero CPU copy** from GPU render target to MDP scanout.
- **One-Frame `DEFER(4)` + `FLUSH(8)` Async Swapchain Invariant:**
  - QNX `libscreen.so.1` permits **at most one** `SCREEN_POST_DEFER (4)` in flight before `SCREEN_POST_FLUSH (8)` completes; issuing a second concurrent `DEFER(4)` deadlocks inside `libscreen` against the updater thread's `FLUSH(8)`.
  - `sub_swap_buffers()` enforces a strict `swap_in_progress` gate, issues `DEFER(4)` synchronously on the calling thread (recognizing `309`/`0x135` as normal deferred success), and hands `(buf_idx, wait_fn, wait_arg1, wait_arg2)` to a dedicated `SCHED_FIFO` prio 25 updater thread (`"GLscrn updater"`) that sends the `gsl_device_send_swap_buffer_msg(swap_interval)` DCVS clock/BW governor hint (keeping Thread 1 free of extra `MsgSend`/VFP traps), waits for the GPU fence (`eglTimestampListWait` — verified 2-arg ABI), and posts `FLUSH(8)` (with retry + `DIRECT` fallback).
  - `sub_create_window_surface()` queries the initial `SCREEN_PROPERTY_SWAP_INTERVAL (0x2d)` from the window, and `sub_set_swap_interval()` propagates `eglSwapInterval()` changes back to `screen_set_window_property_iv(win, 0x2d, &interval)` so `0` (uncapped) vs `1` (60 Hz vsync) actively controls QNX Screen presentation.
  - Waiter-gated condvar signaling ensures `pthread_cond_broadcast` only enters QNX `__KER_SYNC_CONDVAR_SIGNAL` when the counterpart thread is actually sleeping.

---

## 3. Profiling Discovery: QNX Lazy VFP Traps & Async Coalescing GSL Submit Worker

Live hardware profiling of **God of War: Chains of Olympus (`.state1`)** with `ra_prof` (`build/profiles/gow_v127.prof`, 8s @ 100 Hz) exposed why God of War initially trailed Mesa (`24.3 FPS` vs `39.0 FPS`) despite Android `V@127.0` beating Mesa on every synthetic benchmark:

| Hotspot in `gow_v127.prof` (Thread 1 — GL Render Thread) | Samples | Share of TID 1 | Root Cause | Fix Implemented |
| :--- | ---: | ---: | :--- | :--- |
| `libGLESv2_adreno.so` `rb_cmdbuffer_issue` `+0x8127c: vpop {d8}` | **222** | **36.3%** (83% of all GL driver samples!) | Every `gsl_command_issueib_sync` `MsgSend` context-switches into `GSLKernel-A320.so` (~65×/frame); QNX ARMv7 lazy VFP disables VFP on switch, triggering an undefined-instruction kernel trap on the very first VFP instruction after return (`vpop {d8}`). | **Async Coalescing GSL Submit Worker** (`SCHED_FIFO` prio 20 `"GSL subq"` pinned to CPU 3, Thread 1 pinned to CPU 0): offloads `q_command_issueib_sync` off Thread 1 and merges up to 64 IBs per `MsgSend`. |
| Thread 1 `REPLY` state (blocked in `GSLKernel` IPC) | **103** | **16.9%** | Synchronous `MsgSend` waiting for `GSLKernel-A320.so` reply (~125 µs × 65/frame). | Cut from 103 → **41 samples**; Thread 1 `issueib` time dropped **29×** (~320 ms → **11–15 ms** per 2s). |
| `libc.so.3` `SyncMutexLock_r` + `SyncCondvarSignal_r` | **96** | **15.7%** | Thread 1/11 queue contention while Thread 1 stalled + unconditional QNX `pthread_cond_signal` syscalls. | Waiter-gated condvar signaling in `gsl_shim.c` & `qnx_eglsub_screen.c` + lock-free fast-path in `bionic_mutex_get_or_init()`. |
| `libc.so.3` scalar `memcpy` (`+0x67ea0`) | **76** | **12.4%** | Android driver `memcpy`/`os_memcpy` routed to QNX scalar `libc.so.3`. | Built-in ARMv7 NEON `qnx_neon_memcpy` / `qnx_neon_memset` linked directly into `libGLESv2.so.1` (zero `libc.so.3` scalar `memcpy` samples remaining). |

**Post-Optimization Profile Findings (`gow_v127_pin.prof`, 8s @ 100 Hz):**
- **Eliminated completely:** `rb_cmdbuffer_issue` `vpop {d8}` traps dropped **222 → 0**, scalar `libc.so.3` `memcpy` dropped **76 → 0**, and Thread 1 `gsl_command_issueib_sync` time dropped from ~320 ms/2s to **11–15 ms/2s** (~0.25 ms/frame).
- **Why God of War `.state1` still sits at 25.0–25.7 FPS (vs Mesa `fd3` 39.0 FPS) while WipEout Pure `.state3` hits 48.0 FPS:**
  - Thread 1 is 90% CPU-bound (`335 RUNNING + 72 READY` out of 455 samples; GPU wait is only 14.7–17.1 ms/frame on the async updater thread, i.e., ~58 FPS GPU-capable).
  - God of War issues **64.5 submits/frame and 644 KB of PM4/frame** (`dw=8.2M` per 2s, `alloc=65`, `fmem=65`) vs WipEout Pure's **16.0 submits/frame and 105 KB of PM4/frame** (`fmem=0`).
  - Thread 1 CPU time breaks down to `libGLESv2_adreno.so` (33.7%), `qnx_neon_memcpy`/`qnx_neon_memset` 64B aligned copy loop (30.1%), `libc.so.3` alloc/sync (15.2%), `libsc-a3xx.so` (13.1% during warmup), and PPSSPP+RetroArch (6.6%).
  - Tuned Mesa `fd3` runs with `glthread=1` (`core 9.4 ms`, `swap 15.3 ms` → 39.0 FPS), offloading GL command serialization onto a second Krait core in parallel with PPSSPP. Adding a lightweight GL command-queue offload (or reducing GoW's 64 per-frame FBO/renderpass flushes) is the clear next lever for GoW.

**Duplicate-Timestamp Safety (Ghidra-Verified in `rb_cmdbuffer_issue` `0x80a30`):**  
`rb_cmdbuffer_issue()` only increments the user timestamp (`rb_timestamp_alloc`) when bit 1 (`0x2`) of its flags is set; mid-renderpass IB chunk flushes reuse the **same** `*timestamp`. Therefore `gsl_subq_ts_pending_locked()` checks both the worker's currently-in-flight batch (`active_ts <= ts`) and every queued ring entry (`item.ts <= ts`), guaranteeing:
- `gsl_command_checktimestamp()` returns `0` immediately (zero IPC) if any IB at or before `ts` is still queued or in-flight.
- `gsl_command_waittimestamp()`, `gsl_syncobj_wait()`, `gsl_memory_free_pure()`, and `gsl_context_destroy()` drain `g_subq` first.
- `gsl_command_freememontimestamp_pure()` drains only if `ts` is still pending in `g_subq`.

---

## 4. Validation & Benchmark Results (Live MHI2Q Hardware)

### 4.1 dEQP Conformance (`deqp-gles2` & `deqp-gles3`)

Run with `--deqp-gl-config-name=rgba8888d24s8 --deqp-surface-width=256 --deqp-surface-height=256` against Android `V@127.0` shim (**0 crashes, 0 hangs; 987 / 1,013 supported tests = 97.4% pass**; post-async-worker + NEON + DCVS re-verification passed **42 / 42 = 100%** across `info`, `prerequisite`, `depth_stencil_clear` GLES2+GLES3, `flush_finish`, and `buffer.write.basic`):

| Suite | Passed | Failed | Not Supported | Notes |
| :--- | ---: | ---: | ---: | :--- |
| `dEQP-GLES2.info.*` | 6 | 0 | 0 | **100%** |
| `dEQP-GLES2.functional.prerequisite.*` | 3 | 0 | 0 | **100%** (verifies exact RGBA readback with BGRA scanout) |
| `dEQP-GLES2.functional.implementation_limits.*` | 16 | 0 | 0 | **100%** |
| `dEQP-GLES2.functional.depth_stencil_clear.*` | 11 | 0 | 0 | **100%** |
| `dEQP-GLES2.functional.flush_finish.*` | 5 | 0 | 0 | **100%** |
| `dEQP-GLES2.functional.buffer.write.basic.*` | 6 | 0 | 0 | **100%** |
| `dEQP-GLES2.functional.draw.draw_arrays.first.*` | 3 | 0 | 0 | **100%** |
| `dEQP-GLES2.functional.fbo.completeness.*` | 305 | 13 | 54 | 95.9% supported (standard Qualcomm V@127.0 vendor extension quirks) |
| `dEQP-GLES3.info.*` | 6 | 0 | 0 | **100%** |
| `dEQP-GLES3.functional.prerequisite.*` | 3 | 0 | 0 | **100%** |
| `dEQP-GLES3.functional.implementation_limits.*` | 49 | 0 | 0 | **100%** |
| `dEQP-GLES3.functional.depth_stencil_clear.*` | 11 | 0 | 0 | **100%** |
| `dEQP-GLES3.functional.fbo.completeness.*` | 563 | 13 (+2 warn) | 12 | 97.4% supported |

### 4.2 Synthetic Benchmarks (`qnx_gles2_bench` — Mesa Freedreno `fd3` vs Android `V@127.0`)

| Scenario | Tuned Mesa `fd3` (`5078ebc85`) | Android `V@127.0` (Pre-Async) | Android `V@127.0` (+Async/NEON/DCVS) | Speedup vs Mesa |
| :--- | ---: | ---: | ---: | ---: |
| `draw_1000` | 5.039 ms | 3.706 ms | **4.001 ms** | **1.26×** |
| `state_1000` | 8.100 ms | 5.151 ms | **5.658 ms** | **1.43×** |
| `program_1000` | 5.997 ms | 3.984 ms | **4.222 ms** | **1.42×** |
| `texture_1000` | 12.350 ms | 9.498 ms | **9.722 ms** | **1.27×** |
| `ppsspp_like` | 11.314 ms | 10.150 ms | **10.532 ms** | **1.07×** |
| `ppsspp_optimized` | 7.141 ms | 5.595 ms | **6.012 ms** | **1.19×** |
| `fill_32x_discard` | 3.864 ms | 2.852 ms | **2.869 ms** | **1.35×** |
| `upload_4mb` | 4.350 ms | 2.957 ms (1.42 GB/s) | **3.119 ms (1.34 GB/s)** | **1.39×** |
| `readback` | 1.763 ms | 1.008 ms (518 MB/s) | **1.198 ms (436 MB/s)** | **1.47×** |
| `swap` | 8.533 ms (117.2 FPS) | 8.409 ms (118.9 FPS) | **8.335 ms (120.0 FPS)** | **1.02×** |

### 4.3 Live Game Benchmarks (Pixel-Perfect Colors Verified via Scanout `QFD_DUMP_BMP`)

| Game / Core | Tuned Mesa `fd3` | Android `V@127.0` (Pre-Async) | Android `V@127.0` (+Async/NEON/DCVS + `qnx_ctx` buffs) |
| :--- | ---: | ---: | :--- |
| **Ape Escape** (PCSX-ReARMed) | — | **121.8 FPS** | Verified pixel-perfect BGRA scanout |
| **WipEout Pure `.state3`** (PPSSPP) | 46–48 FPS | 48.7 FPS (`QFD_FORCE_GLES2=1`) | **48.0 FPS** (`QFD_FORCE_GLES2=1`, `ib=15.1ms/2s`) · **45.3 FPS** (GLES 3.0) |
| **God of War `.state1`** (PPSSPP) | **39.0 FPS** (`glthread=1`, `core 9.4ms`, `swap 15.3ms`) | 24.3 FPS (`core 39.4ms`, `swap 1.1ms`) | **25.7 FPS** (`QFD_FORCE_GLES2=1`) · **25.0 FPS** (GLES 3.0, `core 38.7ms`, `swap 1.2ms`) |

### 4.4 RetroArch QNX Context Driver Buffs (`src/gfx/drivers_context/qnx_ctx.c`)

Paired with the shim, [src/gfx/drivers_context/qnx_ctx.c](../../src/gfx/drivers_context/qnx_ctx.c) was upgraded for both Android `V@127.0` and Mesa `fd3`:
- **GLES 3.0 Context Creation:** Captures `major`/`minor` in `bind_api` (overrideable via `RA_QNX_GLES_VERSION=2|3`) and attempts `EGL_CONTEXT_CLIENT_VERSION=3` with automatic fallback to GLES 2.0.
- **Zero-Depth/Stencil Default Framebuffer (`FBO 0`):** Requests `EGL_DEPTH_SIZE=0, EGL_STENCIL_SIZE=0` on the window surface (verified live: `EGL config id=5 rgba=8/8/8/8 ds=0/0 buffer=32`), saving ~1.9 MB of GMEM/DDR bandwidth per frame when cores render into their own FBOs.
- **Adaptive VSync (`GFX_CTX_FLAGS_ADAPTIVE_VSYNC`):** Supports `swap_interval = -1` (or `RA_QNX_ADAPTIVE_VSYNC=1`), skipping `screen_wait_vsync` whenever the previous frame exceeded 15.5 ms so 30–55 FPS games avoid halving down to 30 FPS.
- **`EGL_SWAP_BEHAVIOR = EGL_BUFFER_DESTROYED`:** Resolved dynamically via `dlsym(RTLD_DEFAULT, "eglSurfaceAttrib")` so the binary stays 100% ABI-compatible with Mesa `fd3`'s minimal `libEGL.so.1`.
- **Per-Frame Overhead Reduction:** Caches `width`/`height` in `check_window` (eliminating 2× `eglQuerySurface()` per frame), reports `get_refresh_rate` (`60.0f`) and `get_video_output_size` (`1024x480`), collapses startup `dmdt` calls to one, and gates `ra_dbg` file I/O behind `RA_QNX_DEBUG=1`.

### 4.5 Automated Host Regression Suite (`tools/qnx-adreno-shim/run_tests.sh`)

Runs in <1 second on the host via `./tools/qnx-adreno-shim/run_tests.sh`:
- `test_shim_abi.py`: verifies **357 / 357** Android symbol imports across all 4 `.so`s resolve cleanly (0 missing), verifies all 372 `gl*` + 213 `egl*` + `qnx_neon_*` exports in `libGLESv2.so.1` and `libEGL.so.1`, and scans for Linux kuser helper call sites (`0xffff0fc0`: 43, `0xffff0fa0`: 5).
- `test_host_logic.c`: compiles production `gsl_shim.c` directly under `-fsanitize=address,undefined -fno-sanitize-recover=all` and tests cache-flag inversion, `MEMLIST` IB filtering, `panelSettings_t` defaults/overrides, and multi-threaded async coalescing submit worker concurrency (`checktimestamp`, `waittimestamp`, `freememontimestamp`, `drain`).

---

## 5. Runtime Environment Variables (`QFD_*`)

| Variable | Default | Purpose |
| :--- | :--- | :--- |
| `QFD_ADRENO_DIR` | auto-probe (`/ramdisk/adreno_v127`, `/mnt/app/root/retroarch/lib/adreno_v127`, `/fs/sda0/retroarch/adreno_v127`) | Directory containing the 4 Android `V@127.0` `.so` payload libraries. |
| `QFD_GSL_ASYNC_SUBMIT` | `1` (enabled) | Set `0` to force synchronous `gsl_command_issueib_sync` on the calling thread. |
| `QFD_GSL_COALESCE` | `1` (enabled) | Set `0` to disable merging consecutive queued IBs in the async submit worker. |
| `QFD_BINS_PER_SUBMIT` | `256` | Overrides `panelSettings[+0x170]` (bins per GSL submit; Android default `-8`). |
| `QFD_FORCE_GLES2` | `0` | Set `1` to report `OpenGL ES 2.0 V@127.0 AU@` / GLSL ES 1.00 from `glGetString` (useful for cores with lighter GLES2 paths). |
| `QFD_NO_SWAP_RB` | `0` | Set `1` to disable the hardware BGRA8888 default-surface bit (`flags_ext` bit 30). |
| `QFD_NO_DCVS_MSG` | `0` | Set `1` to disable per-frame `gsl_device_send_swap_buffer_msg()` DCVS hints to `GSLKernel-A320.so`. |
| `QFD_SYNC_SWAP` | `0` | Set `1` to disable the `DEFER(4)+FLUSH(8)` async swapchain updater and use synchronous `DIRECT` posts. |
| `QFD_SWAP_STATS` | `0` | Set `1` to log the first 5 swaps and 60-swap rolling FPS to stderr. |
| `QFD_GSL_STATS` | `0` | Set `1` to print 2-second GSL IPC/wait/alloc/free counters to stderr. |
| `QFD_GSL_TRACE` | `0` | Set `1` to trace every GSL call (`open`, `alloc`, `issueib`, `os_lib_map`). |
| `QFD_SHIM_ALOG` | `0` | Set `1` to forward Qualcomm `os_alog()` messages to stderr. |
| `QFD_GL_CPU` | `0` | Pin GL render thread to CPU core `0..3` (`-1` disables pinning). |
| `QFD_SUBQ_CPU` | `3` | Pin `"GSL subq"` async submit worker thread to CPU core `0..3` (`-1` disables). |
| `QFD_SWAP_CPU` | `3` | Pin `"GLscrn updater"` swapchain thread to CPU core `0..3` (`-1` disables). |
| `QFD_DUMP_BMP` | unset | Path to dump a live 32-bit BGRA scanout screenshot BMP at swap #240. |
