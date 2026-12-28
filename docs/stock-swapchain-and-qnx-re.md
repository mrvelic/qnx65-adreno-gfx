# Stock QNX Adreno Swapchain & QNX RE — Evidence Report

Reverse-engineered reference for the **stock QNX 6.5 Adreno GPU driver stack** shipped in
`build/stock-drivers/`, written to (a) explain exactly how the stock swapchain presents frames,
(b) explain the stock GSL memory/upload paths behind the measured bandwidth deltas, and
(c) give an actionable, evidence-backed spec to fix the black-flashing async swap in
`tools/qnx-freedreno/mesa-overlay/gallium/qnx_egl.c`.

## 0. Scope, method, verification legend

| Binary | sha256 (first 16) | Role |
|---|---|---|
| `egl14.so` | `2f44c70685693388` | EGL 1.4 dispatch layer (`eglSwapBuffers` entry) |
| `eglsub-screen.so` | `204df49536c44dd8` | Screen-window sub-driver (surface, swap, updater thread) |
| `libscreen.so.1` | `4fed3e9abea37b36` | Screen client lib (`screen_post_window`, post-flag handshake) |
| `OpenGLES20.so` | `cc89187b21c921f1` | Adreno GLES2 driver (allocator, upload, clear, fences) |
| `GSLKernel-A320.so` | `0841078330da901e` | GSL server (pmem alloc, cache-op handler, `mmap_peer`) |
| `libGSLUser.so` | `3e8d255432e67de7` | GSL client user library |

* **Method:** REA / Ghidra (`provider_id: ghidra`), one binary open at a time. All addresses are
  **image-base-`0x10000`-relative** (Ghidra vaddr). Binaries are stripped; internal names come from
  embedded alog/log strings (`core_*`, `ifd_*`, `shim_*`, `FUN_*`). Cross-references from string
  addresses often do not resolve in the staged ELF, so function identity is established from
  decompiled control flow + log strings, not from symbol tables.
* **Legend:** `[V]` = verified by disassembly/decompilation this session or the prior
  `/tmp/qnx-adreno-re/REPORT.md`. `[I]` = inference from verified facts. `[TBC]` = needs on-target
  confirmation (do **not** treat as fact).
* The prior report's §4.3 post-flag *naming* (`SCREEN_POST_MAJOR_CHANGE` / `NO_SWAPPING`) is
  **superseded** here: the bits are stripped before the server message, so they are purely
  client-side libscreen handshake bits (§2.3).

---

## 1. Executive summary

1. **The stock swapchain is a three-phase post-flag handshake**, not a single `MsgSend`:
   the GL thread posts with flag **`4` = DEFER** (stage the message, return code `0x135`/309), and a
   dedicated **`"GLscrn updater"`** thread (SCHED_FIFO, priority 25) posts with flag **`8` =
   FLUSH-DEFERRED** *only after* the GPU-completion callback fires. Flag **`0` = DIRECT** sends
   immediately. Bits `4`/`8` are masked off (`flags & 0xfffffff3`) before the message reaches the
   Screen server — they never cross the IPC boundary. `[V]`
2. **Presentation is strictly ordered after rendering**: the GL thread never blocks on the GPU; it
   stages a deferred post and returns. The actual `MsgSend` to Screen happens on the updater thread
   after `wait_cb` (the GPU-done callback) returns success. A one-slot gate (`updater+0xb4`) keeps
   at most **one frame in flight** on the GL-thread side. `[V]`
3. **Buffer ownership avoids the scan-out buffer every frame**: `screenGetBuffer` re-queries
   Screen for `RENDER_BUFFERS` (prop `0x25`) **and** `FRONT_BUFFER` (prop `0xf`) and always picks a
   handle that is neither the current render target (`surf+0x14`) nor the front buffer. `[V]`
4. **Every GPU allocation is uncached pmem**: `flags = category_tag | 0x000c0000`
   (UNCACHED + 4 KiB align). The WRITECOMBINE/WRITEBACK distinction that exists in Linux GSL **does
   not exist** in this QNX build — only bit 27 (`0x08000000`) selects cached (`pmem attr 0x410`);
   everything else is `attr 0x10` (uncached). Cache maintenance is `munlock()` +
   `msync(MS_CACHE_ONLY | …)`. `[V]`
5. **Textures upload on a CPU-pinned worker pool** (`OpenGLES20.so FUN_000c9cb4`), gated on
   size > 1 MiB and > 1 online CPU, with a lock-free atomic work queue and a single-thread fallback
   on worker timeout. This is the primary, evidence-backed explanation for the **1556 MB/s vs
   841 MB/s (~1.85×)** upload delta. `[V]` for the mechanism, `[I]` for the causal attribution.
6. **`qnx_egl.c`'s async swap diverges from stock in six specific, fixable ways** (§6). The fix
   spec (§7) reproduces stock's DEFER/FLUSH handshake, front-buffer-avoiding ownership, one-frame
   gate, `munlock`-before-`msync`, and copy-before-post ordering.

---

## 2. Stock swapchain lifecycle

### 2.1 `eglSwapBuffers` → driver dispatch (`egl14.so`) `[V]`

```
eglSwapBuffers  (PLT thunk 0x13b70)
   → _DAT_00031994            (dispatch pointer)
   → qeglDrvAPI_eglSwapBuffers = FUN_0001c6d8
```

`FUN_0001c6d8` branches on the surface type:

* **Type `0x30a0`** = native Screen window (the path that matters here).
* **Type `0x30a1`** = a separate (pixmap/other) branch, out of scope.

For `0x30a0` it:

1. Computes a post **flag word** `local_64`; adds **bit 8** when a buffer-preserved swap condition
   holds (surface attr `*(surf+0x100) == 0x3094` [`EGL_BUFFER_PRESERVED`] plus
   `update_preserve_swap_flag` = `FUN_00016864`). `[V]`
2. Calls the **native window vtable**:
   * `+0x48` → `(window, flags, &idx, &rect)`
   * `+0x90` → post-notify
3. Calls the **GL driver vtable**:
   * `+0x7c` → swap, with `wait_cb = DAT_000315b8` (the GPU-completion callback)
   * `+0x13c` → flush, `+0x134`/`+0x138` → queries, `+0x11c` → set attr `0x3093` (`EGL_SWAP_BEHAVIOR`)
4. **Back-buffer sync / fence pre-wait** gated on `*(*(dpy+0x68)+4) & 0x4000000`
   (`egliSyncBackBuffer` / `eglTimestamp*` = `FUN_00027444` / `FUN_000277dc`).
5. **Tail frame-pacing loop**: sleeps `1000 / *(win+0xcc)` ms via `gfx_os_sleep`, with a deadline at
   `win+0xd0`/`+0xd4`. This is the vsync/swap-interval pacing point. `[V]`

> Note: `egl14.so` is the dispatch/entry layer. The *surface* semantics (defer/flush, updater,
> ownership) live in `eglsub-screen.so`; the *post mechanism* lives in `libscreen.so.1`.

### 2.2 `screenSwapBuffers` (`eglsub-screen.so FUN_00019da4`) `[V]`

Signature: `(ctx, surf, swap_id, wait_cb, cb_arg1, cb_arg2)` (table slot `[0x11]`).

```c
screenSwapBuffers(ctx, surf, swap_id, wait_cb, arg1, arg2):
  if (!surf || !surf->updater)            return 0x3003;          // EGL_BAD_SURFACE class
  if (updater->swap_interval == -1)                                   // lazy prop read
      screen_get_window_property_iv(win, 0x2d /*SWAP_INTERVAL*/, &updater->swap_interval); // x2 retry, fail=>0
  if (wait_cb)
      gsl_device_send_swap_buffer_msg(updater->swap_interval);   // DCVS hint, BEFORE posting (§2.6)

  rect = surf->partial_pending ? {surf+0x68..0x74} : {0,0,surf->w,surf->h};   // clear partial flag

  // ---- ONE-FRAME GATE ----
  lock(updater+0xa4 gate mutex);
  while (updater->swap_in_progress /*+0xb4*/ != 0)
      cond_wait(updater+0xac gate cond);
  updater->swap_in_progress += 1;
  unlock(updater+0xa4);

  screen_post_window(win, surf->current_render_buf /*+0x14*/, 1, &rect, /*flags=*/4);  // DEFER, return ignored

  if (surf->buffer_count /*+0x10*/ < 2) {                       // ---- SYNC MODE ----
      if (wait_cb) wait_cb(arg1, arg2, 0);                       // run GPU-done cb inline (ret ignored)
      ret = screen_post_window(win, buf, 1, &rect, /*flags=*/8); // FLUSH-DEFERRED
      if (ret != 0) retry once;  if (ret != 0) return 0x3003;
      updater_notify_done(updater);                              // FUN_00018dcc: +0xb4=0, signal +0xac
      return 1;
  } else {                                                       // ---- ASYNC MODE (buffer_count>=2) ----
      // push {buf, swap_id, wait_cb, arg1, arg2} onto 5-slot ring under mutex +0x90
      entry = &queue[widx*24];  entry.buf=buf; entry.swap_id=swap_id; entry.wait_cb=wait_cb; ...
      widx = (widx+1) % 5;  pending++;
      if (pending > 5) { pending = 5; ridx = (ridx+1) % 5; log("Oldest entry overwritten"); }
      cond_signal(updater+0x98 queue cond);
      unlock(+0x90);
      return 1;          // gate stays 1 until updater posts & calls updater_notify_done
  }
```

**Key points [V]:**

* The GL thread **posts flag 4 (DEFER) in both sync and async modes** and then returns immediately
  in async mode. It never waits for the GPU.
* The gate `updater+0xb4` guarantees **≤ 1 frame in flight** on the GL-thread side: the next
  `screenSwapBuffers` blocks until the updater has posted the previous frame and cleared the gate.
* Async overflow policy: a 5-deep ring; on overflow the **oldest** entry is dropped
  (`"Oldest entry overwritten"`), i.e. stock prefers freshness over completeness. `[V]`

### 2.3 `screen_post_window` and the `0/4/8` flag handshake (`libscreen.so.1`) — the core decode `[V]`

`screen_post_window` = `0x243bc` (updates `win[0xf]` front-buffer pointer under `win+0x3c` mutex).
The message is built by **`FUN_000218ec(win_ctx, …, flags)`**. The window handle magic is
`0x5f6e696e`.

**The decisive fact:** the message flags word sent to the Screen server is
**`msg_flags = flags & 0xfffffff3`** — bits 2 (`0x4`) and 3 (`0x8`) are **stripped**. They never
cross IPC. They select a *client-side* behaviour inside libscreen:

| Post flag bit | Name | Behaviour in `FUN_000218ec` | Return |
|---|---|---|---|
| `0x4` (bit 2) | **DEFER** | Build msg, flush pending ring (`FUN_00015f9c`), wait for any prior deferred msg to be consumed, **stash** msg at `win+0x50`, record 64-bit timestamp pair at `win+0x40..0x4c`, set `win+0x54` pending. **Does not send.** | **`0x135` (309)** |
| `0x8` (bit 3) | **FLUSH-DEFERRED** | `EINVAL` if `win+0x50 == 0`. Consume stashed msg, stamp **defer-elapsed µs** into `msg+0x24`, clear `win+0x54`, broadcast condvar, **`MsgSend`** to server channel `ctx+0x30`. | server result |
| `0x0` | **DIRECT** | Append to pending ring and **send immediately** (`FUN_00015f9c` MsgSend when `ring[+8] != 0`), after waiting for any pending deferred msg. | server result |

Supporting structure (window-context offsets) `[V]`:

* `win+0x3c` = mutex; `win+0x40/+0x44` and `win+0x48/+0x4c` = 64-bit timestamp pairs (defer-elapsed
  math); `win+0x50` = deferred-msg pointer; `win+0x54` = pending/condvar.
* Per-buffer stash area at `ctx+0x78 + idx*0x800`, running size at `(idx+0x1c)*4`.
* Msg header built inline: type `0xd`, flags word `flags & 0xfffffff3`; buffer-descriptor bit `0x10`
  → `msg_flags |= 2`.
* Tail resets dirty flags `buf+0x90` to 0 then 1..n for the listed buffers (entries with bit
  `0x8000` clear).
* `FUN_00015f9c` = pending-ring flush helper: `MsgSend` to server channel `ctx+0x30` when
  `ring[+8] != 0`, then clears the pending flag.

**Why eglsub posts 4 on the GL thread and 8 on the updater [V]:** the DEFER (4) on the GL thread
*stages* the presentation message at swap time (without sending) and returns 309; the FLUSH-DEFERRED
(8) on the updater thread *actually sends* the staged message **only after** the GPU-completion
callback (`wait_cb`) has run. This is the mechanism that makes presentation strictly-after-rendering
and in-order, and it also supplies backpressure (DEFER waits for the prior deferred msg to be
consumed). The defer-elapsed µs stamped into `msg+0x24` is libscreen's accounting of how long the
frame waited for the GPU.

> **Correction to prior report §4.3:** the names `SCREEN_POST_MAJOR_CHANGE` / `NO_SWAPPING` are not
> supported by the disassembly. Bits 4/8 are client-side handshake bits stripped before IPC; the
> verified mechanism is DEFER / FLUSH-DEFERRED / DIRECT as above.

### 2.4 The `"GLscrn updater"` thread (`eglsub-screen.so FUN_00019880`) `[V]`

Created in `screenCreateWindowSurface` (`FUN_00019064`):

```c
attr: pthread_attr_setinheritsched(EXPLICIT);
      pthread_attr_setschedpolicy(SCHED_FIFO);
      pthread_attr_setschedparam(priority = 0x19 /*25*/);
barrier_init(updater+0xcc, 2 parties);
pthread_create(&updater->tid /*+0xa0*/, attr, screen_updater_thread, updater);
barrier_wait(updater+0xcc);          // creator waits until updater is running
```

`screen_updater_thread` loop:

```c
pthread_setname_np(0, "GLscrn updater");
push TLS cleanup (screen_updater_thread_cleanup = FUN_00019c60);
pthread_barrier_wait(updater+0xcc);
for (;;) {
    lock(+0x90);
    while (pending /*+0x88*/ == 0 && !quit /*+0x7c*/) cond_wait(+0x98);
    if (quit && !pending) break;                     // cleanup, return
    entry = &queue[ridx*24];  buf = entry.buf /*+4*/;
    if (buf) {
        if (entry.wait_cb) {
            rc = entry.wait_cb(entry.arg1, entry.arg2, 0);
            if (rc == 0) { log("wait on timestamp failed"); EXIT THREAD; }   // fatal
        }
        screen_get_buffer_property_iv(buf, 5 /*BUFFER_SIZE*/, {w,h});        // x2, warn only
        screen_post_window(win, buf, 1, {0,0,w,h}, /*flags=*/8);             // FLUSH-DEFERRED, retry once
        updater_notify_done(updater);                 // FUN_00018dcc: +0xb4=0, signal +0xac
    }
    lock(+0x90);
    /* wait pending/quit */
    updater->last_swap_id /*+0x8c*/ = entry.swap_id /*+8*/;   // mark consumed AFTER post
    ridx = (ridx+1) % 5;  pending--;
    unlock(+0x90);
    if (updater->buffer_count /*+0xb8*/ > 1) { lock(+0xbc); cond_signal(+0xc4); unlock(+0xbc); }
}
```

**Protocol summary [V]:**

* **Priority:** SCHED_FIFO **25** (high real-time). Named `"GLscrn updater"` via
  `pthread_setname_np(0, …)`.
* **Condvars:** queue mutex/cond at `+0x90`/`+0x98`; gate mutex/cond at `+0xa4`/`+0xac`;
  swap-id mutex/cond at `+0xbc`/`+0xc4` (`CLOCK_MONOTONIC`).
* **Ordering:** `wait_cb` (GPU-done) runs **before** the flag-8 post; the gate is cleared
  (`updater_notify_done`) only **after** the post, so the GL thread's next swap is serialized behind
  presentation.
* **Failure policy:** if `wait_cb` returns 0 the updater thread **exits** ("wait on timestamp
  failed") — a GPU-completion failure is treated as fatal for the surface.

### 2.5 Buffer ownership: `screenGetBuffer` / `screenGetBackBuffer` / `RENDER_BUFFERS` `[V]`

`screenGetBuffer` (`FUN_0001a198`, internal) — window (type 1) path:

```c
render_buffer_count = prop 0x35;  if 0 → buffer_count = prop 4;
if (buffer_count == 0 && buffer_count-1 < 3)  return pv(win, 0xf /*FRONT_BUFFER*/);   // fallback
pv(win, 0x25 /*RENDER_BUFFERS*/, handles[0..rbc-1]);          // re-query EVERY frame
out = handles[0];
if (surf->buffer_count < 3)  return out;                     // always first render buffer
front = pv(win, 0xf /*FRONT_BUFFER*/);                       // re-query scan-out buffer
pick first handle != surf->current /*+0x14*/ && != front;
if (none found)  second pass over surf+0x48 array (count surf+0x54),
                 pick first != out && != front;
```

**The ownership invariant [V]:** stock **re-queries Screen for both `RENDER_BUFFERS` (0x25) and
`FRONT_BUFFER` (0xf) every frame** and never returns the buffer currently being scanned out (front)
nor the buffer currently tagged as the render target (`surf+0x14`) when an alternative exists. This
is what prevents rendering into a buffer the display controller is reading → no tearing/black flash
from buffer-contention.

`screenGetBackBuffer` (`FUN_0001a6ec`, table `[0x34]`):

```c
(ctx, surf, swap_id, &va_out, &da_out /*64-bit*/, &size_out)
1. ust = surf+0xc;  if ust: wait for swap_id to be consumed
     ctx+0x1c==1 ? waitForSwapIdTimedCondvar(ust, swap_id)   // 1s CLOCK_MONOTONIC
                 : waitForSwapIdCondvar(ust, swap_id);
2. screenGetBuffer(&sel, surf);                              // ownership above
3. conflict re-check: if last_swap_id != -1 && buffer_count != 2 &&
   wrap-arithmetic && sel == surf+0x14:
       log("waiting to try again!!"); waitForSwapId(ust, last_swap_id); screenGetBuffer again;
4. surf+0x14 = sel;                                          // update current render target
5. screenGetBufferProperties(sel, &va, &pa, …);
6. descriptor slot cache surf+0x18 (3 slots {va,pa,da,sz});  // gsl_smmu_map(va, sz, 0,0,&da, 0x1600)
7. outputs va/da/size.
```

`waitForSwapIdCondvar` (`FUN_00014714`) / timed (`FUN_000145a4`): block on `+0xc4` until
`updater->last_swap_id (+0x8c) == swap_id` (i.e. the updater has posted/consumed that frame); no-op
when `buffer_count < 2`. `[V]`

**Window/surface property IDs [V]:** `RENDER_BUFFERS 0x25`, `SWAP_INTERVAL 0x2d`, `STRIDE 0x2c`,
`BUFFER_SIZE 5`, `FORMAT 0xe`, `POINTER 0x22`, `PHYSICAL_ADDRESS 0x37`, `USAGE 0x30`,
`FRONT_BUFFER 0xf`, `RENDER_BUFFER_COUNT 0x35`. Buffer size = `stride * align32(height)`.
SMMU map flags = **`0x1600`** (used by eglsub only; `OpenGLES20.so` never imports `gsl_smmu_map`).

### 2.6 `gsl_device_send_swap_buffer_msg` + `swap_interval` (DCVS) `[V]`

* `screenSwapBuffers` lazily reads window prop `0x2d` (`SWAP_INTERVAL`) into `updater+0xe4` (cached,
  init `-1`) and calls **`gsl_device_send_swap_buffer_msg(updater->swap_interval)`** — passing the
  **swap interval as the sole argument** — *before* posting.
* This is a **DCVS (Dynamic Clock & Voltage Scaling) hint** to the GSL device, **not** a fence and
  **not** a vsync wait. It tells the GPU power/clock manager about the upcoming presentation
  cadence. `[V]` (the prior report independently confirms DCVS intent.)
* The actual vsync/pacing is the **tail frame-pacing loop in `egl14.so` §2.1**
  (`1000 / *(win+0xcc)` ms, deadline at `win+0xd0/+0xd4`), not this message.

### 2.7 End-to-end sequence (async, buffer_count ≥ 2)

```
GL thread (eglSwapBuffers):
  egl14 FUN_0001c6d8  → vtable+0x7c swap(wait_cb=DAT_000315b8)
  eglsub screenSwapBuffers:
     gsl_device_send_swap_buffer_msg(swap_interval)        // DCVS hint
     gate: wait swap_in_progress==0; swap_in_progress++
     screen_post_window(win, cur_buf, 1, rect, flags=4)    // DEFER (stage, ret 309)
     push {buf, swap_id, wait_cb} to ring; signal updater
     return EGL_TRUE                                        // GL thread free immediately

"GLscrn updater" (SCHED_FIFO 25):
     wait ring non-empty
     rc = wait_cb(arg1, arg2, 0)                            // GPU-done (syncobj/timestamp)
        if rc==0 → exit thread
     screen_post_window(win, buf, 1, rect, flags=8)         // FLUSH-DEFERRED (MsgSend)
     updater_notify_done → gate=0, signal                   // unblock GL thread
     last_swap_id = swap_id; signal waitForSwapId waiters

libscreen FUN_000218ec:
     flags=4 → stash msg @win+0x50, timestamps @+0x40..0x4c, ret 309 (no send)
     flags=8 → consume stash, stamp defer-elapsed µs @msg+0x24, MsgSend(ctx+0x30)
     (server msg flags = flags & 0xfffffff3 in BOTH cases)
```

---

## 3. GSL memory & upload paths

### 3.1 Allocator and per-buffer-type flags (`OpenGLES20.so`) `[V]`

`rb_alloc_gfx_mem_pure` (`FUN_000bb6d8(ctx, size, out, category, gsl_flags_t extra)`):

```c
if (category > 0xb) local_38 = 0;
if (category < 0xc) local_38 = *(uint*)(&DAT_000e61b8 + category*4);   // table
flags = local_38 | extra;
do { ret = gsl_memory_alloc_pure(size, flags, out);
     if (ret == 0) break;
     gsl_command_freememontimestamp_pure(...);   // deferred free + retry on OOM
} while (...);
```

**Table at `OpenGLES20.so:0xe61b8`** (12 dwords): `0x00000000, 0x00000100, 0x00000200, …
0x00000900, 0x00001100, 0x00001000` — i.e. entry = `0x100 * category`, a tag in **bits [8:15]**.

| Buffer type | Caller | category | Flags actually used |
|---|---|---|---|
| command/mempool chunk | `rb_mempool2_alloc_pure` (`FUN_000bbeec`) | 0 | **`0x000c0000`** |
| dynamic mempool pool A | `rb_mempool_dynamic_alloc_pure` (`FUN_000bbc90`) | 3 | **`0x000c0001`** |
| dynamic mempool pool B | `rb_mempool_dynamic_alloc_pure` (`FUN_000bbc90`) | 6 | **`0x000c0001`** |
| `ctx+0x290`-sized buffer | `FUN_000bd838` | 8 | **`0x000c0000`** |
| texture / image / renderbuffer | `FUN_000bf8b0` | `param_6` (`0xc`=external⇒don't alloc) | **`0x000c0000`** |
| 8-byte status/timestamp buffer | `FUN_000b2f64` | 9 | `0x00060900` (align exp 6, cache bits 0) |

**Conclusion [V]:** the stock driver **never sets cache-mode bits**. Every GPU allocation is
`flags = category_tag | 0x000c0000` = **UNCACHED + 4 KiB alignment**. No buffer type in
`OpenGLES20.so` is allocated WRITECOMBINE or WRITEBACK.

### 3.2 `pmem_malloc_ext` and the cache-mode truth (`GSLKernel-A320.so`) `[V]`

`kgsl_sharedmem_alloc` = `FUN_00044304` (`gsl/kernel/common/gsl_sharedmem.c`):

```c
align_exp = (flags & 0xffffff) >> 16;          /* bits [16:23] = alignment EXPONENT */
if (align_exp < 0xc) align_exp = 0xc;          /* floor 12 = 4 KiB */
size = ((size >> align_exp) + 1) << align_exp; /* round up */
if (flags & 0x0c000000)                        /* bits [26:27] = CACHE MODE */
    log("pmem_malloc cached memory. va:%p, da:%p, size:%d, flags:0x%x");
memdesc->priv = (priv & 0xffff0000) | ((flags & 0x10) ? 1 : 0) | (flags & 0xff00);
```

`kgsl_pers_allocpmem` = `FUN_00040118` (`gsl_personality.c:0x5e4–0x611`):

```c
if (flags & 0x08000000)                      attr = 0x410;   // cached
else if ((flags & 0x0c000000) == 0x0c000000) attr = 0x210;   // unreachable: needs bit27
else                                         attr = 0x10;    // UNCACHED
va = pmem_malloc_ext(size, align_exp, attr, 0xc);
if ((va & 0xfff) != 0) { …free…; "… va %p is not 4K aligned. This shoould have happended"; }
```

**Exact prototypes [V]:**

```c
/* GSL client API (libGSLUser.so → GSLKernel): */
int gsl_memory_alloc_pure(size_t size, gsl_flags_t flags, gsl_memory_ptr *out);

/* pmem (libpmemext), called by GSL server: */
void *pmem_malloc_ext(size_t size, uint32_t align_exp, uint32_t attr, uint32_t type /*0xc*/);
```

**`gsl_flags_t` field map [V]:**

| Bits | Field | Meaning |
|---|---|---|
| `[8:15]` | private type tag | `0x100 * category` (copied to `memdesc->priv`) |
| `[16:23]` | alignment **exponent** | floor 12 (4 KiB). **`0x000c0000` = exp 12, NOT "writeback".** |
| `[26:27]` | cache mode | mask `0x0C000000`; **only bit 27 (`0x08000000`) has any effect** |
| bit 4 (`0x10`) | (priv LSB) | selects `priv` bit 0 |

**The decisive cache-mode fact [V]:** `0` = uncached. `0x04000000` (WRITECOMBINE) and
`0x00000000` (UNCACHED) produce the **identical** pmem attribute `0x10`; `0x08000000` and
`0x0c000000` both produce `0x410` (cached). **The Linux GSL WC/WT/WB three-way distinction does not
exist in this QNX build.** Any prose (including a header comment) calling `0x000c0000`
"writeback" is wrong.

### 3.3 Cache operations — `munlock` + `msync` `[V]`

Server-side handler `gsl_memory_cacheoperation` = `GSLKernel FUN_000404b4`
(`gsl_personality.c:0x54f–0x56d`, strings `"MEM: invalidate cache"`, `"MEM: clean cache"`):

```c
int gsl_memory_cacheoperation(gsl_memory_ptr *m, uint32_t offset, size_t size, uint32_t op) {
    uint32_t f = 0;
    if (op & 0x2) { f = 4; log("MEM: invalidate cache"); }   /* INVALIDATE */
    if (op & 0x1) { f |= 2; log("MEM: clean cache");   }     /* CLEAN      */
    if (f == 0) { log("Cache operation:0x%x not supported"); return -1; }
    munlock(m->kva, size);
    msync(m->kva, size, f | 0x02000000);                     /* MS_CACHE_ONLY */
    return 0;
}
```

Operation codes `[V]`: **CLEAN = 1**, **INVALIDATE = 2**, **FLUSH = 3** (clean+invalidate).
The invariant is always **`munlock()` first, then `msync(MS_CACHE_ONLY ± MS_SYNC/MS_INVALIDATE)`**.
The flag values are SDK-confirmed: `MS_SYNC = 0x2`, `MS_CACHE_ONLY = 0x2000000`
(`qnx65-armv7-toolchain/.../sys/mman.h:117,121`), and `munlock` is `int munlock(const void*, size_t)`
(`mman.h:197`). Client-side mirrors: `OpenGLES20.so FUN_000cf508` (gated on per-buffer header bit
`0x80`), `eglsub-screen.so FUN_00013aec / 0x13d10 / 0x140fc`.

> **Action item already reflected in the repo:** `qfd_winsys.c:487-489` now does
> `munlock()` before `msync(0x02000000 …)`, matching stock. The **copy path in `qnx_egl.c:1206`**
> still calls `msync(..., 0x02000002)` **without a preceding `munlock`** — see §6/§7.

### 3.4 `mmap_peer` — server-side mapping (`GSLKernel-A320.so`) `[V]`

`mmap_peer` is imported by the **GSL server** (`EXTERNAL::mmap_peer` PLT `0x6e`, thunk `0x13a60`)
and called from the giant IPC/memory dispatcher `FUN_0002ff94` (`gsl/kernel/platform/ldd/qnx/
gsl_ldd.c:0x4dd`), in the branch handling a shared-memory descriptor with `type == 2` and a
"cached" bit (`*(desc+0x1c) & 4`). **It is not declared anywhere in the QNX 6.5 SDK** — `sys/mman.h`
and the `qnx65-armv7-toolchain` sysroot contain no prototype and no
`libmmap_peer` header; it is provided by `libmmap_peer.so` and linked without a public declaration,
so the call site is the only authority for its argument convention:

```c
uVar4  = *(uint32_t*)(desc + 0x18);        // device VA (da)
iVar13 = *(int*)(desc + 0x14);             // pmem id
uVar15 = FUN_0003b550(cmd);                // PT index (bounds-checked, "PT index out of bounds")
FUN_0003b568(iVar13, idx, 2, uVar15);      // register with LDD
pmem_get_fd(iVar13, 1, &fd, &offset);      // local_8ec = fd, local_900 = offset
r = mmap_peer(idx, 0, uVar4, /*0xb00*/ 0xb00, /*1*/ 1, fd, offset);
if (r == -1) log("IOCTL_KGSL_DEVICE_GETPROPERTY: mmap_peer Failed ERR=%s", strerror(errno));
// success path logs: "mmap_peer caches. kva:%p, size:%d, flags"  (string @0x67335)
```

**What this establishes [V]:** `mmap_peer` is how the **GSL server obtains a kernel-virtual
address mapping of a pmem buffer** (identified by an fd + offset from `pmem_get_fd`) so the server
can perform `msync`-based cache maintenance on the client's buffer. Observed argument values:
size from the descriptor, a flags word **`0xb00`**, a `1`, the pmem **fd** and **offset**. The
client driver (`OpenGLES20.so`) does **not** call `mmap_peer`; it gets its own kva from
`pmem_malloc_ext`. **There is no public QNX prototype to cross-reference** (verified: absent from
the whole SDK/toolchain), so the observed call is the authoritative record; the exact semantic
meaning of `0xb00`/`1` as prot/flags is `[I]`, and the call site, the `pmem_get_fd` fd/offset
provenance, and the server-side cache-maintenance purpose are `[V]`.

### 3.5 Parallel texture upload — the upload performance story (`OpenGLES20.so`) `[V]`

**Dispatcher `FUN_000c9cb4`** (gated parallel path, paired with `rb_texture_destroy_worker_threads`),
entered from the texImage/subImage upload path `rb_texture_update_hw_subimage` (`FUN_000ca114`) and
the deferred texture-commit path `rb_process_texture_update` (`FUN_000ca804`):

```c
if ((*(int*)(*DAT_000e92fc + 0x34) + 400) != 0 &&        // device config word "+400" enables it
    0xfffff < width*height &&                            // size > 1 MiB (in pixels/bytes)
    *(int*)(ctx + 0x2584) != 2 &&                        // not already disabled
    (n = os_get_online_cpus(mask, 8)) > 1) {             // >1 CPU
    if (*(int*)(ctx + 0x2584) == 0) {                    // lazy init under mutex ctx+0x2df8
        cpu_count = os_get_cpu_count();
        ctx+0x2588 = 0;                 // shutdown flag
        ctx+0x2594 = cpu_count;
        ctx+0x2584 = 1;                 // "parallel mode active"
        for each cpu: create worker (semaphore at ctx + (cpu+0x96e)*4)
    }
    … enqueue job, wake workers …
}
```

**Worker `FUN_000c5eb8`** (one per CPU):

```c
os_set_cpu_affinity(cpu_id);          // PINNED to a specific core
os_free(job_arg);
for (;;) {
    os_waitOnSemaphore(sem[cpu]);                       // wake on job
    if (ctx+0x2588 /*shutdown*/) break;
    for (;;) {
        i = os_interlock_incr(ctx + 0x258c);            // LOCK-FREE atomic work queue
        job = ctx + 0x2598 + (i-1)*0x40;                // 0x40-byte job slots
        if (i-1 >= ctx+0x2590 /*queue depth, ≤8*/) break;
        (**(code**)(ctx + 0x2050))(ctx, job.src…, job.dst…, …);   // per-job copy callback
    }
}
```

**Fallback string [V]:** `"Texture upload Multithreading: Worker Thread timed out. Switching to
single thread"` (xref `0xca044`) — on worker timeout the driver degrades to single-threaded upload.

**Per-buffer cache state machine `FUN_0007de94`** (states `0/1/2` at `hdr+0x3c`, requested
transition at `hdr+0x40`): GPU-side resolve via `FUN_000cef5c` / `FUN_000cf844`, CPU-side via
`FUN_000cf508` (the `munlock`+`msync` wrapper). This keeps each upload buffer's cache state
explicit and transitions it only when needed. `[V]`

**Why this is faster [V mechanism / I attribution]:** stock uploads texture pixels with a
**CPU-pinned, lock-free worker pool directly into uncached pmem**, with explicit per-buffer cache
state transitions and no GPU round-trip to stage the data. Because the destination is **uncached**,
the CPU stores do not require a cache-clean before the GPU can read them. Mesa's QNX path routes
uploads through `pipe_transfer` + (per the prior report) default BO flags and cache-op overhead; the
extra copy/cache maintenance is the most likely cause of the **841 MB/s vs 1556 MB/s** gap. The
mechanism is `[V]`; the exact causal split (copy vs cacheop vs staging) is `[I]`/`[TBC]` and should
be confirmed by counter comparison on target.

### 3.6 Submit path and fences (`OpenGLES20.so`) `[V]`

* **Submit:** `rb_cmdbuffer_issue` = `FUN_000ac8f0` → `gsl_command_issueib_sync`; 16-byte IBs;
  **steady-state submit flags = 0** (the internal context-flag→GSL-flag mapping at
  `rb_context+0xfc` yields no bits on the common path). `[V]`
* **Fences are syncobjs keyed on GPU timestamps, not CPU flush events:**

```c
/* rb_sync_create_syncObj (FUN_000c3118) — create fence for current batch */
gsl_command_readtimestamp(device, ctx, /*id=*/3, &ts);   // id 3 = CPU last-issued / CP-written clock
ts += <queued batch count / rounding>;                    // ctx+0x51c, cfg+0x170
gsl_syncobj_create(&s, device, ctx, ts);

/* rb_sync_get_status / rb_wait_sync (FUN_000c2f78) — wait fence: probe then block */
if (gsl_syncobj_wait(s, 0) == 0) return 1;               // already signalled
if (gsl_syncobj_wait(s, timeout) == 0) return 2;         // -10 == timeout

/* rb_timestamp_wait_on_timestamp (FUN_000ce5ec) — fallback/internal */
gsl_command_waittimestamp(device, ctx, ts, 0xffffffff);
```

* **`gsl_command_readtimestamp` id semantics [V]:** `0` invalid, `1/2` = CP-written hardware clocks,
  **`3` = CPU last-issued**. Stock swap fences use **id 3** via `rb_sync_create_syncObj` (`FUN_000c3118`) → syncobj.
* `gsl_command_insertfence` (thunk `0x24454`, single caller `FUN_000b6848`) is **not** in the swap
  path; it is for external EGLImage/producer fences. `[V]`

> The repo's `qnx_pipe.c` already uses `qfd_pipe_read_timestamp(transport, /*id=*/3, …)` — matching
> stock. `[V]`

---

## 4. GMEM / binning / fast-clear / blend configuration

### 4.1 Verified infrastructure facts `[V]`

The A3xx stock driver has substantial GMEM (on-chip tile memory) and binning infrastructure:

* **`gsl_context_bindgmemshadow`** is imported (string `OpenGLES20.so:0x1be24`) — the driver binds a
  **GMEM shadow** to the context (GMEM state save/restore across context switches).
* **`"Effective GMEM Size: %d KB"`** (string `0xe5cad`, xref → `FUN_000b76ac`) — the driver queries
  / computes the effective GMEM size at runtime.
* **GMEM channel perf counters:** `RB_RBPERF_GMEM_CH0_READ`, `RB_RBPERF_GMEM_CH1_READ`,
  `RB_RBPERF_GMEM_CH0_WRITE`, `RB_RBPERF_GMEM_CH1_WRITE` (`0xe2091–0xe20da`); tile perf counters
  `GRAS_RASPERF_16X16_TILES` / `8X8` / `4X4` (`0xe1681–0xe16b1`). `[V]`
* **Binning config extension:** `core_glExtGetBinningConfigParamivQCOM` / `ifd_` / `shim_`
  (`0x18da9`/`0x1a68a`/`0xd2657`), plus `"Invalid binning configuration - incrementing the number of
  b…"` (`0xd8738`, xrefs → `FUN_00088c00`). The driver implements
  `GL_QCOM_binning_control` / `glExtGetBinningConfigParamivQCOM`. `[V]`
* **`glDiscardFramebufferEXT`:** `core_glDiscardFramebufferEXT` / `ifd_` / `shim_` plus the string
  **`"DEFERRED_DISCARD_FRAMEBUFFER_EXT"`** (`0xd4781`) — discard is implemented with a *deferred*
  mechanism. `[V]`
* **Context-create flags** (`rb_context_create` = `FUN_000aecb8`): `[V]`

```c
uVar3  = (devflags & 0x40)  ? 0x10 : 0;   /* PREAMBLE    */
uVar3 |= caller_flags;                     /* param_4     */
uVar3 |= (cfg & 0x40000)    ? 0x20 : 0;    /* TRASH_STATE */
if (!(devflags & 0x80)) uVar3 |= 0x2;      /* NO_GMEM_ALLOC — DEFAULT ON */
if (rb_ctx[0x80c] & 0x400) uVar3 |= 0x80;  /* USER_GENERATED_TS */
ctx = gsl_context_create(device, /*priority=*/2, uVar3);
```

  Recognised GPU ids include `0x1f9`, `0x212` ("Adreno (TM) 530"), `0xcb`, `0xcd`, `200`; A3xx
  (`0x1f9`/`0x212`) is the first branch. `[V]`

### 4.2 Honest assessment of the clear/readback (1.85×) and blend (1.77×) deltas `[I]`/`[TBC]`

The bench harness (`tools/qnx-bench/qnx_gles2_bench.c`) defines the measured scenarios:

* **clear** = single `glClear(COLOR)` + `glFinish`.
* **readback** = `glClear` + full-RT `glReadPixels` + `glFinish`.
* **fill / fill_discard** = blend-enabled (`SRC_ALPHA`/`ONE_MINUS_SRC_ALPHA`) full-RT fills,
  optional `GL_EXT_discard_framebuffer`.
* `--binning cpu|gpu|direct` → `glHint(GL_BINNING_CONTROL_HINT_QCOM=0x8FB0,
  GL_CPU_OPTIMIZED_QCOM=0x8FB1 | GL_GPU_OPTIMIZED_QCOM | GL_RENDER_DIRECT_TO_FRAMEBUFFER_QCOM)`
  (requires `GL_QCOM_binning_control`); `--writeonly` → `GL_QCOM_writeonly_rendering`.

**What is verified [V] (including `gles20_a320_gmem_clear_blend.c` + Android `V@127.0` cross-check):**
* **Deferred hardware fast-clear:** `core_glClear` (`FUN_000b39f4`) records deferred clear state via
  `rb_set_deferred_clear_state` (`FUN_000bde04`), and `oxili_primitive_clear` (`FUN_000967dc` →
  clear-reg helper `FUN_00094e8c` mode 1) emits hardware clear registers (`RB_CLEAR_COLOR_DW0..3`,
  `RB_DEPTH_CLEAR`, `RB_STENCIL_CLEAR`, `RB_COPY_CONTROL`), with shader-draw fallback (mode 0) when
  gated out.
* **Incremental MRT/blend state:** A3xx **does** have per-attachment `RB_MRT_BLEND_CONTROL(i)` at
  `0x20c7 + 4*i` (`oxili_set_hw_rb_blend_control_reg`) alongside `RB_MRT_CONTROL(i)` (`0x20c4 + 4*i`)
  and `RB_BLEND_{R,G,B,A}` (`0x20e4..0x20e7`), emitted incrementally on state change via
  `oxili_state_change_procs_table` (`rb_execute_state_change_procs` `FUN_000b5418`, dirty bit `0x1`).
* **FlexRender (per-FBO GMEM vs Direct/Sysmem):** Qualcomm selects GMEM binning vs direct/sysmem
  rendering per FBO via `oxili_binning_determine_mode` (backed by `oxili_binconfigs` and
  `oxili_binning_grow_vis_stream_buffer` `FUN_000889e4`), plus default 4×2/4×4 micro-tiling, UCHE
  2048-byte stride padding, `DEFERRED_DISCARD_FRAMEBUFFER`, and **uncached** pmem allocations so
  full-RT CPU/GPU traffic needs no per-frame cache clean. Stock's context is created with
  **`NO_GMEM_ALLOC = 0x2` ON by default** (unless `devflags & 0x80`), because the GSL server owns
  the single 512 KiB GMEM pool (`GSLKernel-A320.so FUN_00026e1c`) rather than allocating per-context
  GMEM shadow memory.

**What still needs on-target counter isolation [TBC]:** the exact causal split between uncached
pmem, FlexRender direct-vs-GMEM mode selection, hardware fast-clear, and cmdstream/WFI overhead for
each microbenchmark scenario.

**Leading hypotheses [I], to settle on target:**

1. **Uncached-direct vs cacheop-overhead.** Stock's full-RT paths write uncached pmem with no
   per-frame cache-clean; Mesa's QNX path pays `msync`-based cache maintenance and (per the prior
   report) default-BO-flag overhead. For pixel-bound clear/fill/readback this is a direct bandwidth
   tax. Consistent with ~1.8×.
2. **FlexRender / HW fast-clear & GMEM resolve.** `oxili_primitive_clear` HW fast-clear plus
   `oxili_binning_determine_mode` (choosing direct/sysmem vs GMEM binning per workload) and
   `DEFERRED_DISCARD_FRAMEBUFFER` reduce redundant system-memory traffic. Reading
   `RB_RBPERF_GMEM_CH*_READ/WRITE` counters confirms which mode fires per bench case.
3. **Parallel upload does not apply to clear/fill** (those are GPU-side), so the 1.85×/1.77× deltas
   are *not* the upload-worker story; they are memory-traffic / FlexRender / clear-path stories.

**On-target verification steps [TBC]:** (a) run the bench with `--binning cpu/gpu/direct` and
`--writeonly` and compare stock vs Mesa; (b) read `RB_RBPERF_GMEM_CH0/1_READ/WRITE` and
`GRAS_RASPERF_*_TILES` counters around a clear/fill; (c) print the driver's "Effective GMEM Size"
and compare A/B against Mesa's `FD_MESA_DEBUG=nobin` / `ttile`. Until measured on target, keep the
relative weights of these causes marked `[I]`.

---

## 5. Why stock beats Mesa on bandwidth — consolidated

| Scenario | Stock vs Mesa | Primary evidence-backed cause | Confidence |
|---|---|---|---|
| **upload_4mb** | **1556 vs 841 MB/s (~1.85×)** | CPU-pinned worker-pool upload (`FUN_000c9cb4`/`FUN_000c5eb8`, from `rb_texture_update_hw_subimage` `FUN_000ca114`) directly into **uncached** pmem; explicit per-buffer cache state machine (`FUN_0007de94`); no GPU staging round-trip; single-thread fallback on timeout. | mechanism `[V]`, attribution `[I]` |
| **clear / readback** | **~1.85×** | Uncached-direct full-RT paths (no per-frame cache-clean) **plus** deferred HW fast-clear (`oxili_primitive_clear` `FUN_000967dc` → `FUN_00094e8c` mode 1) and FlexRender (`oxili_binning_determine_mode`). | mechanism `[V]`, split `[I]`/`[TBC]` (§4.2) |
| **blend / fill** | **~1.77×** | Uncached-direct + FlexRender/GMEM resolve + incremental `RB_MRT_BLEND_CONTROL` (`oxili_set_hw_rb_blend_control_reg`) + lower per-draw WFI overhead; `DEFERRED_DISCARD_FRAMEBUFFER` avoids redundant reads on `fill_discard`. | mechanism `[V]`, split `[I]`/`[TBC]` (§4.2) |

The **one number with a fully verified mechanism is the upload delta** (parallel worker pool +
uncached pmem). The clear/readback/blend deltas are memory-traffic stories whose exact GMEM/binning
attribution must be confirmed on target (§4.2). Do not over-claim.

---

## 6. Current `qnx_egl.c` async swap — divergences from stock

Reference: `qnx_egl_SwapBuffers` (`qnx_egl.c:1105-1257`), `qnx_swap_updater_main`
(`qnx_egl.c:580-630`), `qnx_swap_updater_stop` (`qnx_egl.c:632-645`).

| # | Aspect | Stock (verified) | Current `qnx_egl.c` | Divergence / risk |
|---|---|---|---|---|
| D1 | **Post flags** | GL thread posts **4 (DEFER)**; updater posts **8 (FLUSH-DEFERRED)**; libscreen masks to `&0xfffffff3` | Updater posts with `QFD_POST_FLAGS`, **default `0` (DIRECT)** (`qnx_egl.c:586-587, 614`); sync path also `0` (`qnx_egl.c:1213-1217`) | No DEFER/FLUSH handshake ⇒ no libscreen backpressure, no defer-elapsed accounting. `QNX_SCREEN_POST_FLAG = 8` constant exists (`qnx_egl.c:84`) but is **not used** on the post call. |
| D2 | **Front-buffer avoidance** | `screenGetBuffer` re-queries `FRONT_BUFFER (0xf)` **and** `RENDER_BUFFERS (0x25)` every frame; never returns front or current | `next_idx = (idx+1) % buf_count`, cross-checked against `RENDER_BUFFERS` only (`qnx_egl.c:1225-1240`); **`FRONT_BUFFER` (0xf) is never read** | Can render into / post the buffer Screen is scanning out → tearing/black flash. **Leading flash suspect.** |
| D3 | **One-frame gate** | `updater+0xb4` gate: GL thread blocks until updater posts previous frame (`≤1` in flight) | Throttle: `while (buf_pending[next_idx] \|\| (buf_count>=3 && last_posted_idx==next_idx))` (`qnx_egl.c:1158-1160`) | Similar intent, but stock's gate is a hard single-slot serialization tied to the *post*, not to a pending bitmap. Equivalent only if `buf_pending`/`last_posted_idx` are airtight under all rotation cases. |
| D4 | **GPU-completion signal** | `wait_cb` (syncobj on timestamp **id 3**) runs on updater **before** the flag-8 post; `rc==0` ⇒ updater exits | `fence_finish(fence, 5s)` on updater before post (`qnx_egl.c:605-608`); fence from `st_context_flush` | Fence id matches (3). But if `st_context_flush`'s fence signals *submission* rather than *GPU-done*, the post races GPU writes. `[TBC]` — confirm the freedreno QNX fence is a true GPU-timestamp syncobj. |
| D5 | **`munlock` before `msync` (copy path)** | Always `munlock()` then `msync(MS_CACHE_ONLY…)` (`GSLKernel FUN_000404b4`) | `qfd_bo_cache` does `munlock` (`qfd_winsys.c:487-489`) ✅, **but** the inline copy path in `qnx_egl.c:1206` calls `msync(..., 0x02000002)` **with no `munlock`** | On a locked/cached mapping this `msync` can fail or be a no-op ⇒ stale back-buffer content posted ⇒ flash. |
| D6 | **Copy-before-post ordering / zero-copy** | Updater posts the *rendered* buffer after GPU-done; no CPU copy in the fast path | Non-zero-copy path: `pipe_texture_map(READ)` + per-row `memcpy` + `msync` (`qnx_egl.c:1191-1209`) **then** post | The CPU copy must complete **and** be cache-cleaned (`munlock`+`msync`) **before** the post; currently the `msync` lacks `munlock` (D5) and the copy is not ordered against the updater's post in the async path. |

**Observed behaviour (from prior on-target runs, not in repo):** async swap with default
`QFD_POST_FLAGS=0` → constant black flashing at 30 FPS in WipEout Pure; `QFD_SYNC_SWAP=1` (sync) →
zero flashing. `[TBC]` root-cause ranking: **D2 (front-buffer) and D5 (missing `munlock`) are the
highest-confidence flash causes**; D1 (no defer/flush) removes the backpressure/ordering guarantees
that make stock robust; D4/D6 are correctness risks to verify.

---

## 7. Fix spec for `qnx_egl.c` (step-by-step pseudocode)

Goal: reproduce stock's DEFER/FLUSH handshake, front-buffer-avoiding ownership, one-frame gate, and
cache-correct copy ordering. This is a **spec**, not a patch — apply only after confirming each step
on target.

### 7.1 Use the stock post-flag handshake (D1)

```c
#define QNX_SCREEN_POST_DEFER   4   /* stage msg, libscreen returns 309, does NOT send */
#define QNX_SCREEN_POST_FLUSH   8   /* consume staged msg, stamp defer-elapsed, MsgSend  */
#define QNX_SCREEN_POST_DIRECT  0   /* send immediately                                  */

/* GL thread, at swap time (both sync & async): stage the presentation. */
pret = screen_post_window(native_win, screen_bufs[idx], 1, rect, QNX_SCREEN_POST_DEFER);
/* pret == 309 (0x135) is SUCCESS-for-deferred, not an error. Do not treat as failure. */

/* Updater thread, AFTER fence_finish (GPU-done): flush the staged message. */
pret = screen_post_window(native_win, screen_bufs[idx], 1, rect, QNX_SCREEN_POST_FLUSH);
/* retry once on failure (stock does); if still failing, fall back to DIRECT once. */
```

Rationale [V §2.3]: bits 4/8 are stripped before IPC, so this changes **only client-side libscreen
behaviour** — it adds the DEFER staging + FLUSH send ordering and the defer-elapsed accounting that
stock relies on. It cannot corrupt the server message.

### 7.2 Avoid the front/scan-out buffer every frame (D2) — **highest priority**

```c
/* Mirror screenGetBuffer's ownership rule (eglsub FUN_0001a198): */
qnx_screen_buffer_t renders[QNX_EGL_MAX_BUFFERS] = {0};
int front_handle = 0;

get_window_pv(native_win, QNX_SCREEN_PROPERTY_RENDER_BUFFERS /*0x25*/, (void**)renders);
get_window_pv(native_win, QNX_SCREEN_PROPERTY_FRONT_BUFFER   /*0xf */, &front_handle);

/* Pick the next render target: first handle that is != current AND != front. */
unsigned pick_next(void) {
    for (i in 0..buf_count)
        if (screen_bufs[i] != screen_bufs[cur_idx] && screen_bufs[i] != (handle)front_handle)
            return i;
    /* second pass over the cached render-handle array if needed (stock does this) */
    return (cur_idx + 1) % buf_count;   /* last resort */
}
```

Rationale [V §2.5]: stock **never** renders into or posts the buffer Screen is scanning out. Reading
`FRONT_BUFFER (0xf)` each frame is the single most likely fix for the black flash, because the
current code only cross-checks `RENDER_BUFFERS` and can collide with the scan-out buffer.

### 7.3 Keep a hard one-frame gate (D3)

```c
/* GL thread: */
lock(gate_mtx);
while (swap_in_progress) cond_wait(gate_cond, gate_mtx);
swap_in_progress = 1;
unlock(gate_mtx);
… stage DEFER, enqueue {idx, fence} to ring (cap 5, drop-oldest on overflow) …
signal(queue_cond);
/* GL thread returns without waiting for GPU. */

/* Updater thread: */
… fence_finish(fence);  post FLUSH;
lock(gate_mtx); swap_in_progress = 0; cond_signal(gate_cond, gate_mtx); unlock(gate_mtx);
last_posted_idx = idx;  broadcast(swap_cond);   /* release any GL-thread throttle waiters */
```

This matches stock's `updater+0xb4` gate exactly: the GL thread is serialized behind the *previous*
frame's presentation, guaranteeing ≤ 1 frame in flight.

### 7.4 Make the fence a true GPU-done signal (D4)

```c
/* Confirm (on target) that st_context_flush's fence is backed by a GPU timestamp syncobj
   (readtimestamp id 3), exactly like stock `rb_sync_create_syncObj` (`FUN_000c3118`). If the freedreno QNX transport's fence
   only signals submission, the updater's fence_finish can return before the GPU has written the
   buffer — which would post a partial/black frame even with correct ordering. */
/* Stock parity: qnx_pipe.c already uses qfd_pipe_read_timestamp(transport, 3, …). [V] */
```

If the fence is not a true GPU-done syncobj, fix the transport fence before tuning anything else.

### 7.5 Cache-correct copy path (D5, D6)

```c
/* In the non-zero-copy path (qnx_egl.c:1191-1209), before posting: */
src = pipe_texture_map(pipe, color_rsc, 0,0, PIPE_MAP_READ, 0,0, w, h, &xfer);
for (y = 0; y < h; y++)
    memcpy(dst + y*screen_stride, src + y*xfer->stride, w*4);
pipe_texture_unmap(pipe, xfer);

#ifdef __QNXNTO__
   munlock(aligned_dst, len);                                  /* ADD THIS — stock invariant */
   msync(aligned_dst, len, 0x02000000 /*MS_CACHE_ONLY*/ | 0x2 /*MS_SYNC*/);
#endif
/* Only AFTER the copy is cache-cleaned may the buffer be posted. In the async path the copy must
   happen on the GL thread (or be fenced) BEFORE the updater posts; do not let the updater post a
   buffer whose CPU copy is still in flight or still dirty in cache. */
```

Rationale [V §3.3]: stock's cache-op invariant is **always `munlock()` then
`msync(MS_CACHE_ONLY…)`**. `qfd_bo_cache` already does this; the inline copy path at
`qnx_egl.c:1206` does **not** and must be brought to parity.

### 7.6 Preferred: zero-copy with correct ordering

Stock's fast path is **zero-copy** — the rendered buffer *is* the posted buffer (no CPU
`memcpy`). Prefer `zero_copy` whenever `buf_count >= 2` and the Screen buffer is directly
renderable; reserve the copy path (§7.5) for the fallback. This removes D5/D6 entirely and matches
stock's bandwidth profile.

### 7.7 Fix checklist (ordered by expected impact)

1. **D2** — read `FRONT_BUFFER (0xf)` and never post/render it. *(highest-confidence flash fix)*
2. **D5** — add `munlock()` before the copy-path `msync` (`qnx_egl.c:1206`).
3. **D1** — switch GL-thread post to `4` (DEFER) and updater post to `8` (FLUSH-DEFERRED); treat
   `309` as success; retry-once then DIRECT fallback.
4. **D3** — hard one-frame gate tied to the post (not just a pending bitmap).
5. **D4** — confirm the fence is a GPU-timestamp syncobj (id 3); fix transport if not.
6. **D6/§7.6** — prefer zero-copy; if copying, order copy+cache-clean strictly before post.
7. Keep `QFD_POST_FLAGS`/`QFD_SYNC_SWAP`/`QFD_ASYNC_SWAP` as debug overrides, but make the
   **default** the stock-parity path above.

---

## 8. Verification checklist / open items

* `[TBC]` **Front-buffer collision (D2):** confirm on target that the current code ever selects the
  `FRONT_BUFFER` handle; instrument `pick_next` vs stock `screenGetBuffer`.
* `[TBC]` **Fence semantics (D4):** confirm `st_context_flush` fence == GPU timestamp syncobj (id 3).
* `[TBC]` **GMEM/binning attribution (§4.2):** run bench with `--binning cpu/gpu/direct` and
  `--writeonly`; read `RB_RBPERF_GMEM_CH*_READ/WRITE` + `GRAS_RASPERF_*_TILES`; print "Effective
  GMEM Size"; capture the CP clear packet.
* `[V]` **`mmap_peer` has no public QNX prototype (§3.4):** verified absent from `sys/mman.h` and the
  entire QNX 6.5 toolchain (no `libmmap_peer` header); it is provided by `libmmap_peer.so` and linked
  by GSLKernel without a declaration, so the `GSLKernel FUN_0002ff94` call site is authoritative. The
  call site, `pmem_get_fd` fd/offset provenance, and server-side cache-maintenance purpose are `[V]`;
  the semantic meaning of `0xb00`/`1` is `[I]`.
* `[V]` **Already-correct items:** `munlock` in `qfd_bo_cache` (`qfd_winsys.c:487-489`); fence id 3
  in `qnx_pipe.c`; submit flags = 0.
* **Do not** modify C sources or deploy to the HU from this document — it is a reference/spec only.

---

*Addresses are image-base-`0x10000`-relative Ghidra vaddrs in the binaries listed in §0. This report
consolidates and supersedes the post-flag naming in `/tmp/qnx-adreno-re/REPORT.md` §4.3 and the
scratch notes in `/tmp/opencode/rea-notes/eglsub-screen.md`.*