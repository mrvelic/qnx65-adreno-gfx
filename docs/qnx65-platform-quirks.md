# QNX 6.5.0 ARMv7 / APQ8064 (Adreno 320) Platform Quirks & Build Guidelines

Reference guide to QNX Neutrino 6.5.0 `armle-v7` toolchain, linker, CPU, memory, threading, Screen, GSL, and filesystem quirks verified on **Qualcomm APQ8064 / Snapdragon 602A** (Audi MHI2Q: 4× Krait r1p0 @ 1512 MHz fixed, 2 MiB L2 @ 1134 MHz, Adreno 320 v2.2 @ 400 MHz fixed) and under **QEMU QNX 6.5.0 (`procnto-smp`)**.

Every rule below corresponds to a real crash, silent miscompilation, GPU hang, or measured performance trap encountered while building and running Mesa Freedreno `fd3`, the Android Adreno `V@127.0` shim, Khronos dEQP, and QNX benchmarks.

---

## 1. Compiler, Linker & `ldqnx.so.2` Quirks

### 1.1 Dinkum C Headers & Assembler Guards
- QNX 6.5's Dinkumware headers do **not** transitively pull `<stddef.h>` (`size_t`, `ptrdiff_t`). Modern codebases often need `-include stddef.h` (or a compatibility header like `mesa-overlay/util/qnx_compat.h`).
- Never pass unguarded C declarations via `-include` to `.S` assembly files: guard all C declarations in force-included headers with `#ifndef __ASSEMBLER__`.

### 1.2 Static `libstdc++` / `libgcc` Isolation & Stock GCC 4.4.2 Coexistence
- Stock QNX 6.5 host applications link against GCC 4.4.2 `libstdc++.so.6.0.13` (`GLIBCXX_3.4.13` / `CXXABI_1.3.3`). Additionally, QNX 6.5's `ldqnx.so.2` can `SIGSEGV` on `R_ARM_COPY` relocations against `std::cout` in dynamically linked modern C++ binaries.
- For self-contained shared libraries and tools built with GCC 15.3.0 (`luka-dev/qnx65-armv7-toolchain`):
  - Link with `-static-libstdc++ -static-libgcc`.
  - Hide static runtime symbols from `.dynsym` using `-Wl,--exclude-libs,libstdc++.a:libgcc.a:libgcc_eh.a` (never `-Wl,--exclude-libs,ALL` if internal static convenience archives like `libglapi_bridge.a` intentionally export `gl*` symbols) paired with an explicit linker version script (e.g., `qnx_glesv2.map`).
  - Pass `-Wl,-z,nodelete` on GL/EGL driver DSOs so `dlclose()` cannot unmap TLS/destructor tables while threads exit.
  - Pair `-fno-semantic-interposition` with `-Wl,-Bsymbolic-functions` on shared libraries to avoid PLT indirection on internal calls.
  - Always audit emitted `.so`s with `qnx-check-so` and verify `dlopen(RTLD_NOW)` under QEMU QNX 6.5 (`make test` + `tests/qemu-run.sh`).

### 1.3 GCC 15 `-finline-stringops` Trap (Do Not Enable)
- On ARMv7, GCC 15 `-finline-stringops` expands variable-size `memcpy()` calls (such as Mesa's `util_copy_rect`) into a 1-byte `ldrb`/`strb` loop instead of calling `--wrap=memcpy` NEON routines.
- Leave `-finline-stringops` off (GCC still inlines small constant-size copies cleanly without it).

### 1.4 Meson Thin Archives (`!<thin>`)
- Meson ≥ 1.7 with GNU binutils 2.47 creates uninstalled static libraries as thin archives (`!<thin>`) containing build-directory-relative object paths.
- Flatten exported `.a` archives with `ar -M` (`CREATE` / `ADDLIB` / `SAVE` / `END`) before copying them into `dist/` (handled automatically by `mesa-freedreno/build-mesa-qnx.sh`).

### 1.5 Executable Size Ceiling, Static BSS & I-Cache Invalidation
- QNX 6.5 `procnto` commits static BSS at `exec()` and refuses oversized static executables (~15 MB ceiling observed on-unit). Allocate large buffers/arenas dynamically with `mmap()` rather than static BSS arrays.
- GCC's `__builtin___clear_cache()` is a **no-op** on QNX 6.5 ARM. Self-modifying code, JITs, and in-process ELF loaders (see `adreno-v127-shim/android_elf_loader.c`) **must** call `msync(addr, len, MS_INVALIDATE_ICACHE)` before executing patched or newly mapped instructions.
- Do **not** enable ARM VFP RunFast mode (`FZ|DN` via `vmsr fpscr`): it breaks IEEE-754 denormal/NaN handling expected by shaders and host apps.

### 1.6 No Host `RPATH` in Cross-Built ELFs
- Always configure CMake with `CMAKE_SKIP_BUILD_RPATH=ON` and `CMAKE_SKIP_INSTALL_RPATH=ON` (set in `CMakePresets.json`) so container paths like `/src/build/...` are never baked into QNX `DT_RPATH`/`DT_RUNPATH`.

---

## 2. Krait APQ8064 CPU, Lazy-VFP & Memory Attributes

### 2.1 Lazy-VFP `#UND` Trap Elimination
- QNX 6.5 lazily disables VFP/NEON (`FPEXC.EN = 0`) across frequent syscalls and thread preemptions; the next VFP/NEON instruction triggers an `#UND` kernel trap to restore VFP context.
- Live profiling showed ~44% of Mesa CPU samples landing on first-VFP instructions in integer hot paths.
- **Mitigations used in this repo:**
  - Compile integer-heavy driver code with `-fno-tree-vectorize` (`mesa-qnx-armv7.ini`).
  - Outline cold floating-point helpers (`ATTRIBUTE_NOINLINE`) so hot integer callers never emit `vpush {d8-d9}` prologues.
  - Handle small `memcpy`/`memmove` (`< 256 B`) and `memset` (`< 512 B`) in pure-integer 4B-aligned `ldmia`/`stmia` loops before tail-calling NEON (`qnx_mesa_mem.S` → `qnx_neon_mem.S`).

### 2.2 Strongly-Ordered `PROT_NOCACHE` vs Write-Combining (`0x441`)
- QNX 6.5 maps `PROT_NOCACHE` via TEX-remap `PRRR` Index 0 (**Strongly-Ordered**), which serializes every store and **faults on unaligned NEON/word accesses**.
- Remapping physically contiguous uncached GPU BOs via `shm_ctl_special(fd, SHMCTL_PHYS, paddr, size, 0x441)` (`ARM_PTE_V6_S | ARM_PTE_V6_SP_TEX(1) | ARM_PTE_V6_SP_XN`, `PRRR` Index 4) yields true **Normal Inner/Outer Non-Cacheable (Write-Combining)** memory (`QFD_WC_REMAP=1` by default in `qfd_winsys.c`, with automatic fallback if unprivileged).
- **Strict alignment for `PROT_NOCACHE` fallback:** Every NEON `{q...}` access in `neon-mem/qnx_neon_mem.S` must be 16-byte aligned (`:128`), `{d...}` 8-byte aligned (`:64`), and `ldr`/`str`/`ldmia`/`stmia` 4-byte aligned, verified under Unicorn ARMv7-A (`make test`).
- **Cross-core WC drain (`dsb sy`):** Inner-shareable mutex/condvar barriers do not flush a producer core's write-combining buffer before a worker on another Krait core submits IBs to the GPU. Issue `__asm__ __volatile__("dsb sy" ::: "memory")` on the producer core after WC uploads and before `submit_queue` handoff (see `patches/16-qnx-wc-barrier-and-ir3-cache-invalidation.patch`).

### 2.3 Stock `libc.so.3` Scalar Copies & 64-Bit Division
- Shipped QNX 6.5 `libc.so.3` implements `memcpy`, `memset`, and `memmove` as pure scalar loops (no NEON). Both Mesa (`--wrap=memcpy,--wrap=memset,--wrap=memmove,--wrap=memcmp`) and `adreno-v127-shim` link `neon-mem/qnx_neon_mem.S` statically; standalone apps can also `LD_PRELOAD=libqnx_neon_mem.so`.
- Krait r1p0 supports 32-bit `SDIV`/`UDIV`, but lacks 64-bit hardware division (`__aeabi_ldivmod` is a software library call) — avoid 64-bit integer divides in hot render/pacing loops.

---

## 3. QNX 6.5 Threading, Synchronization & Signals

### 3.1 `pthread_cond_signal` Is Always a Kernel Call
- Unlike Linux futexes, QNX 6.5 `pthread_cond_signal()` / `pthread_cond_broadcast()` **unconditionally enters the kernel** (`__KER_SYNC_CONDVAR_SIGNAL`, `svc #0x51`), even when zero threads are waiting.
- **Rule:** Track sleeping waiter counts under the protecting mutex and only call `pthread_cond_signal()` when waiters > 0. Unlock the mutex *before* signaling when safe so woken threads on sibling Krait cores do not immediately bounce back into `__KER_SYNC_MUTEX_LOCK`/`UNLOCK`.

### 3.2 Never Use `sched_yield()` Spin-Wait Loops
- Multi-millisecond `sched_yield()` loops burn an entire Krait core and flood `procnto-smp`'s READY queue.
- Replace spin-yield fences with a `0/1/2` atomic fast path backed by a hashed mutex+condvar futex table (implemented in `UTIL_QUEUE_FENCE_QNX` in `patches/08-qnx-futex-fence-and-unpinned-default.patch`).

### 3.3 `RUNMASK` Affinity Inheritance
- `ThreadCtl(_NTO_TCTL_RUNMASK, ...)` is **inherited by child threads** spawned afterward. Never default-pin a main or EGL render thread (keep `QFD_*_CPU=-1` by default), or downstream application threads spawned after `eglMakeCurrent()` will pile onto a single core.

### 3.4 `CLOCK_MONOTONIC` on Timed Condvars
- Automotive CAN/GPS time sync can jump `CLOCK_REALTIME` backwards or forwards abruptly. Always set `pthread_condattr_setclock(&attr, CLOCK_MONOTONIC)` on every `pthread_cond_timedwait()` path.

### 3.5 Signal Masking & Missing `SA_RESTART`
- Host QNX/HMI processes commonly rely on real-time signals (e.g. `SIGRTMIN` = 41) for lifecycle control. Mask async/RT signals (`sigfillset` + `sigdelset` for synchronous fault signals `SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL`, `SIGTRAP` + `pthread_sigmask`) around worker thread creation so driver workers never steal `SIGRTMIN` while still allowing crash/fault handlers to fire.
- `SA_RESTART` is **not defined** on QNX 6.5 — guard with `#ifdef SA_RESTART` and handle `EINTR` loops explicitly.
- In C++ codebases reusing heap memory for `std::mutex`, remember QNX kernel sync objects are bound to their virtual address and require explicit `pthread_mutex_destroy()` (`_GTHREAD_USE_MUTEX_INIT_FUNC`) before address reuse.

---

## 4. QNX Screen, GSL & MMAP Safety

### 4.1 Process Teardown
- **Never `kill -9`** an active GSL or QNX Screen client — abrupt termination can leave kernel GSL/Screen contexts wedged. Always send `SIGTERM` and wait for clean EGL/GSL/Screen teardown.

### 4.2 QNX Screen Swapchain Rules
- Use **2 or 3** Screen render buffers only (**never 4** — 4 buffers triggers `EGL_BAD_ALLOC` and can hang the head unit).
- `SCREEN_FORMAT_RGBA8888` on this little-endian ARMv7 target is **`B8G8R8A8_UNORM`** (`R` at bit 16, `G` at 8, `B` at 0, `A` at 24).
- Enforce a **1-frame in-flight gate** on `screen_post_window(..., DEFER=0x4)` before `FLUSH=0x8` (two concurrent `DEFER` posts deadlock `libscreen`).
- Serialize **all** `screen_{get,set}_window_property_*` calls against `FLUSH(8)` (`screen_get_window_property_pv` before `DEFER(4)`, `screen_set_window_property_iv(SWAP_INTERVAL)` only when `swap_in_progress == 0`), because `FLUSH(8)` holds only `scr->ring_mutex` and not `scr->list_mutex`.
- Default to full-window posts (`count = 0`, `rects = NULL`) rather than dirty-rect arrays to avoid a `screen-debug.so` TOCTOU crash when `/dev/screen/<pid>/win-*` is polled concurrently.

### 4.3 GSL Context, BO Allocation & SMMU Rules
- **Context flags:** Pass **`0x02` (`NO_GMEM_ALLOC`) only**. Never set `0x10` (`PREAMBLE` — QNX GSL silently skips `ibs[0]` when our context stays active) or `0x20` (`TRASH_STATE`).
- **Chip ID:** `GSLKernel-A320.so` reports `0x03020000`; map to `0x03020002` (Adreno 320 v2.2) so Mesa Freedreno does not emit false-positive A3xx p0 dummy draws.
- **BO alignment:** Keep allocation alignment at **4 KiB (`0x000c0000`, `QFD_BO_ALIGN_PROMOTE=0`)**. Requesting `> 4 KiB` alignment bypasses `libGSLUser.so`'s allocator into direct `GSLKernel` aligned allocations and causes intermittent `/dev/mem` `SEGV_MAPERR` faults.
- **Small-BO slab suballocator (`QFD_BO_SLAB=1`):** Allocating thousands of individual small BOs hits `O(N)` scaling in `libGSLUser`/`GSLKernel` + `procnto` VMA lists (climbing from ~2 ms to 22–32 ms per BO at 5,000+ live BOs). Suballocating `<= 128 KiB` BOs out of 1 MiB (256 × 4 KiB) GSL slabs collapses thousands of VMAs into ~50 slabs.
- **External SMMU buffers:** `gsl_memory_cacheoperation()` returns `-1` on externally imported Screen buffers; perform `munlock()` + `msync(..., 0x02000000 | MS_SYNC/MS_INVALIDATE)` (`MS_CACHE_ONLY`).
- **Virtual address space:** GSL `/dev/mem` mappings occupy `0x28000000+`; clients reserving large fixed-VA arenas should use persistent `PROT_NONE | MAP_PRIVATE | MAP_LAZY` rather than `MAP_SHARED` + `munmap()` cycles that can collide with GSL VA ranges.

### 4.4 QNX Screen Pixmap, `EGLImage` & Adreno 320 MSAA Contracts
- **Verified QNX 6.5 `SCREEN_FORMAT_*` enum values:** `RGBA5551 = 4`, `RGBX5551 = 5`, `RGB565 = 6`, `RGB888 = 7`, `RGBA8888 = 8` (`B8G8R8A8_UNORM` on LE ARMv7), `RGBX8888 = 9` (`B8G8R8X8_UNORM`), `NV12 = 12` (2-plane `R8_UNORM` + `R8G8_UNORM` with `SCREEN_PROPERTY_PLANAR_OFFSETS = 0x21`).
- **Screen pixmap ABI:** Stock `eglsub-screen.so` retains pixmaps with `screen_ref_pixmap()` / `screen_unref_pixmap()`, extracts the backing `screen_buffer_t` via `screen_get_pixmap_property_pv(pixmap, 0x25 /* RENDER_BUFFERS */, &buf)`, and queries buffer `BUFFER_SIZE (0x05)`, `FORMAT (0x0e)`, `PLANAR_OFFSETS (0x21)`, `POINTER (0x22)`, `STRIDE (0x2c)`, `USAGE (0x30)`, and `PHYSICAL_ADDRESS (0x37)` (retrying once on transient non-zero return).
- **Pixmap surface `glFinish()` contract:** Clients rendering into an `eglCreatePixmapSurface()` target often call `glFinish()` (never `eglSwapBuffers()`) before presenting the backing `screen_buffer_t` via `screen_post_window()`. Pixmap surfaces must resolve/flush GMEM directly into the backing physical buffer on `glFinish()` / `glFlush()`.
- **`EGL_NATIVE_PIXMAP_KHR` (`0x30B0`) + `GL_TEXTURE_EXTERNAL_OES` (`0x8D65`):** Clients bind both RGB (`RGBA8888`, `RGBX8888`, `RGB565`) and `NV12` pixmap `EGLImage`s to `GL_TEXTURE_EXTERNAL_OES` with `ctx = EGL_NO_CONTEXT` and `attrib_list = NULL`. Multi-plane linear `NV12` shares a single SMMU-mapped BO across plane 0 (`R8_UNORM`) and plane 1 (`R8G8_UNORM`, offset `planar_offsets[1]`), requiring 16B `pitchalign` relaxation in `fd_layout_resource_for_handle()`.
- **Shared contexts & `glthread`:** Mesa's `glthread` is auto-disabled when `eglCreateContext(..., share_context != EGL_NO_CONTEXT)` is called (overridable via `QFD_GLTHREAD=force`) to prevent cross-context ordering races. `eglInitialize()` / `eglTerminate()` are mutex-refcounted so short-lived vendor probes cannot tear down an active `pipe_screen`.
- **Adreno 320 hardware MSAA (`2×`/`4×`, `QFD_MSAA=1` default, `0` disables):** Implemented in `patches/20-qnx-fd3-a3xx-msaa.patch` (`RB_MSAA_CONTROL`, `GRAS_SC_CONTROL.MSAA_SAMPLES`, `RB_RENDER_CONTROL` alpha-to-coverage/one, GMEM pitch × `samples`, `RB_COPY_CONTROL.MSAA_RESOLVE` / `MODE 5` unresolved store, `TPL1` `MSAATEX`, and `ir3` `txf_ms_with_isaml`). MSAA resources stay linear (bypassing `TILE_4X4`) and default-framebuffer MSAA resolves and invalidates multisample color/depth attachments prior to swap.

---

## 5. On-Target Filesystems & Profiling Constraints

| Path | Filesystem / Behavior | Key Constraints |
| :--- | :--- | :--- |
| `/tmp` | Flat temp namespace | **No `mkdir`** (flat directory only). |
| `/fs/tmpfs` | `tmpfs` (`noexec`) | Cannot execute binaries from here. |
| `/ramdisk` | RAM disk (~20 MB total) | Supports `mkdir`, `exec`, and **symlinks** — ideal for staging unversioned `libEGL.so` / `libGLESv2.so` symlinks pointing to `/fs/sda0`. |
| `/fs/sda0` | FAT32 (`fs-dos.so`) | **No symlinks** (`ln -sf` fails); `flock()` returns `ENOSYS`/`EINVAL`; `MAP_SHARED` writable index files fail (hence Mesa's FAT32-safe `foz_db` shader cache in `patches/13-qnx-shader-disk-cache.patch`); 1970 mtimes clamp to `Jan 01 1980` (sort logs by filename, not `ls -t`); mounts **read-only** after reboot. |

- **Avoid `tracelogger` on live MHI2Q head units:** The kernel trace load spike can trip the hardware watchdog and reboot the unit. Use lightweight userspace sampling profilers and symbolize off-target against `dist/symbols/` / `dist/mesa-freedreno/*.debug`.
