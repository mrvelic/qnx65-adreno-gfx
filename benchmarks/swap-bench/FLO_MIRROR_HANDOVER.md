# Handover: `flo_dsi_mirror` / `dpy-4` Swapchain Bottleneck Investigation

This handover documents the swapchain and frame-pacing issues observed under RetroArch on the Nexus 7 2013 (`flo-wifi`, ported MHI2Q QNX 6.5.0) and provides a standalone, zero-dependency Mesa EGL/GLES2 benchmark (`qnx_swap_bench`) already deployed on the tablet for isolating and optimizing the `flo_dsi_mirror` / `libhaldisplay_asic_AF.so` display pipeline.

---

## 1. Issues Observed Under RetroArch on `flo-wifi`

On the real Audi MHI2Q head unit, `dpy-4` (`1024×480`) ticks `screen_wait_vsync()` at **58.99 Hz (~16.95 ms)**. On `flo-wifi` (`/proc/boot/flo_dsi_mirror` mirroring `dpy-4` via `MSM_ROTATOR + MDP4 OVERLAY0` with `/proc/boot/flo_lib/libhaldisplay_asic_AF.so`), even ultra-light 60 Hz RetroArch cores (e.g. Zelda ALttP at 480×224, <2% CPU and <1% GPU) appear visibly choppy with choppy audio:

1. **`screen_wait_vsync()` blocks ~18–24 ms instead of ~16.95 ms (52 Hz cold → 40–42 Hz thermally throttled):**
   - RetroArch's default `video_vsync = "true"` (adaptive vsync cutoff = 16.0 ms) calls `eglSwapBuffers()` (`screen_post_window` `DEFER(4)` + async `FLUSH(8)`) followed by `screen_wait_vsync()` on `dpy-4`.
   - On `flo-wifi`, `screen_wait_vsync()` does **not** time out (returns `0`, `vsync_timeouts=0`), but blocks **18–19 ms** right after a cold boot (~52 FPS) and **~20–24 ms** once the Krait cores settle at ~941 MHz (~40–42 FPS).
   - Locking 60 Hz cores to ~40–52 FPS starves QSA's 48 kHz audio ring buffer (`conceal=100`, `reserve=0/16` empty), causing choppy audio across **all** cores.
   - Disabling `video_vsync = "false"` in RetroArch immediately restores smooth 60 Hz audio-synced execution (`zelda3`: **60.0 FPS**, `conceal=0`, `swap=1.5–2.1 ms`; native GLES `wipeout`: **174–220 FPS**, `conceal=0`), **yet `/dev/shmem/flo_fps` still drops to ~38–42 FPS**.
2. **Uncapped `screen_post_window()` hits ~31 ms stalls and drags `flo_dsi_mirror` down to 26–35 Hz:**
   - Hammering `eglSwapBuffers()` without vsync (`novsync` / `eglSwapInterval(0)`) causes `swap_ms` spikes up to **31.1 ms** (`p95 = 30.2 ms`) and cuts `flo_dsi_mirror` throughput down to **26.7–34.6 Hz** (`frames` and `posts` deltas in `/dev/shmem/flo_fps`).
   - Conversely, when the GL client posts smoothly at 30–60 Hz without hammering `screen_post_window()`, `flo_dsi_mirror` climbs to **52–59 Hz** — though it still fluctuates down to 36–46 Hz depending on pacing/contention.
3. **`SCREEN_PROPERTY_SWAP_INTERVAL=1` (`egl-vsync`) does not pace to 60 Hz:**
   - Setting `eglSwapInterval(1)` / `SCREEN_PROPERTY_SWAP_INTERVAL=1` without a separate `screen_wait_vsync()` still runs at **~116 FPS** with **31.6 ms** max stalls while `flo_dsi_mirror` runs at **41.2 Hz**.

---

## 2. How `qnx_swap_bench` Represents RetroArch's Workload

`qnx_swap_bench` reproduces RetroArch's exact EGL/Mesa/QNX Screen presentation pipeline without RetroArch, QSA audio, or emulator CPU overhead:

- **Exact graphics stack:** Creates a 3-buffer `1024×480` `SCREEN_FORMAT_RGBA8888` window via `libdisplayinit.so` (`display_create_window_nbuffers`, displayable `43`), routes physical display `0` to context `90` via `/eso/bin/apps/dmdt`, and renders via **Mesa Freedreno `FD320`** (`zero_copy=1`, `async_updater=1`, `screen_post_window` `DEFER(4)` + async `FLUSH(8)`).
- **Exact timing telemetry:** Measures `draw_ms`, `swap_ms` (`eglSwapBuffers`), `vsync_ms` (`screen_wait_vsync` or pacing sleep), and `total_ms` using **sub-microsecond QNX `ClockCycles()`** (Q32-normalized against `SYSPAGE_ENTRY(qtime)->cycles_per_sec`), printing `avg / p50 / p95 / p99 / max` per mode plus optional per-frame CSV (`--csv`).
- **Built-in `/dev/shmem/flo_fps` correlation:** Reads `/dev/shmem/flo_fps` before and after each mode and reports exact `frames`, `posts`, `reprog`, and `to` deltas and effective mirror Hz alongside GL swap FPS.
- **Unambiguous visual test pattern (pure GLES2, zero external assets):**
  - **Primary white vertical bar:** steps `16 px/frame` across the 1024 px width (or constant `512 px/sec` with `--time-based`).
  - **Secondary gold reference bar:** always moves at constant `512 px/sec` (`CLOCK_MONOTONIC`) in the lower band so dropped frames and variable cadence stand out immediately against the primary bar.
  - **64 px grid + tick marks** and **4 corner parity blocks** toggling white/magenta every rendered frame (exposes 60 Hz vs 40 Hz vs 30 Hz capture/duplication on camera or visually).
  - **Built-in 5×7 GLES2 HUD:** shows `MODE`, rolling `FPS`, `FRM` counter, and `SWAP` ms, with a distinct background tint per mode.

### Swapchain Modes (`--mode`)

| Mode | What It Tests | RetroArch Equivalence |
| :--- | :--- | :--- |
| `novsync` | `eglSwapInterval(0)`, `SCREEN_PROPERTY_SWAP_INTERVAL=0`, no `screen_wait_vsync` | Uncapped GL / `video_vsync = "false"` stress |
| `screen-vsync` | `eglSwapInterval(0)` + `screen_wait_vsync()` after `eglSwapBuffers` (25 ms `TimerTimeout`) | Exact RetroArch `video_vsync = "true"` path |
| `egl-vsync` | `eglSwapInterval(1)` (`SCREEN_PROPERTY_SWAP_INTERVAL=1`), no `screen_wait_vsync` | Tests QNX Screen native swap-interval pacing |
| `adaptive` | Calls `screen_wait_vsync()` only when pre-swap work < 16.0 ms | Exact RetroArch adaptive vsync path |
| `paced-60` | Software-paced 60.0 Hz via `CLOCK_MONOTONIC` `clock_nanosleep`, no `screen_wait_vsync` | RetroArch audio-paced 60 Hz with `video_vsync = "false"` |
| `low-30` | Software-paced 30.0 Hz, no `screen_wait_vsync` | 30 FPS game (e.g. PPSSPP / N64) without vsync |
| `low-30-vsync` | Software-paced 30.0 Hz + `screen_wait_vsync()` | 30 FPS game with vsync |
| `low-20` | Software-paced 20.0 Hz, no `screen_wait_vsync` | Heavy game under CPU throttle |
| `sweep` | Runs all 8 modes back-to-back for `--seconds N` each | Full automated diagnostic sweep |

---

## 3. Where Everything Lives on `flo-wifi`

Everything is already installed and ready to run directly over `ssh root@flo-wifi`:

- **Turnkey launcher:** `/mnt/app/root/retroarch/run-swap-bench.sh`
- **Stripped binary:** `/mnt/app/root/retroarch/qnx_swap_bench` (32 KB)
- **Mesa Freedreno libs:** `/mnt/app/root/retroarch/lib/libEGL.so.1` and `/mnt/app/root/retroarch/lib/libGLESv2.so.1`
- **Required `dmdt` working dir:** `/mnt/app/root/retroarch` (contains `./config/framework.json` required by `libdisplayinit`/`dmdt`)
- **HMI control hook (`RaControlServer`):** TCP `127.0.0.1:19850` (text commands: `enter-nolaunch`, `status`, `exit`, `quit`). Note `nc` is not installed on `flo-wifi`; use `/mnt/app/armle/usr/bin/telnet`.
- **Host source repo:** `tools/qnx-swap-bench/` (rebuild via `make -C tools/qnx-swap-bench`).

---

## 4. Full Instructions to Run on `flo-wifi`

### Option A — One-Command Turnkey Wrapper (Recommended)

`run-swap-bench.sh` automatically sets `PATH`, `IPL_CONFIG_DIR`, `GRAPHICS_ROOT`, and `LD_LIBRARY_PATH` (Mesa first), `cd`s to `/mnt/app/root/retroarch`, sends `enter-nolaunch` to `127.0.0.1:19850` to hide Kanzi and claim context `90`, runs `qnx_swap_bench`, and installs an `EXIT`/`INT`/`TERM` trap that always sends `exit` to restore the HMI:

```sh
# Full 8-mode sweep (5s per mode, ~40s total) with per-frame CSV:
/mnt/app/root/retroarch/run-swap-bench.sh --mode sweep --seconds 5 --csv /tmp/swap_sweep.csv

# Individual modes:
/mnt/app/root/retroarch/run-swap-bench.sh --mode screen-vsync --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode novsync --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode egl-vsync --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode adaptive --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode paced-60 --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode low-30 --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode low-30-vsync --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode low-20 --seconds 10

# Useful diagnostic flags:
#   --buffers 2            Compare double vs default triple buffering (NEVER pass 4)
#   --gpu-passes 8         Add Adreno 320 fragment load per frame
#   --time-based           Move primary white bar at 512 px/sec instead of 16 px/frame
#   --no-hmi --no-route    Skip HMI 19850 control + dmdt (if HMI/Kanzi isn't running)
```

### Option B — Manual Invocation (No Wrapper)

```sh
# 1. Hide Kanzi & claim display context 90 (HMI must be on MainWizard, not CarPlay):
( printf 'enter-nolaunch\nquit\n'; sleep 1 ) | /mnt/app/armle/usr/bin/telnet 127.0.0.1 19850
sleep 2
( printf 'status\nquit\n'; sleep 1 ) | /mnt/app/armle/usr/bin/telnet 127.0.0.1 19850
# Expect: OK raRunning=true ...

# 2. Run from /mnt/app/root/retroarch with Mesa libs ahead of stock QNX libs:
cd /mnt/app/root/retroarch
IPL_CONFIG_DIR=/etc/eso/production \
GRAPHICS_ROOT=/proc/boot/ \
LD_LIBRARY_PATH=/mnt/app/root/retroarch/lib:/mnt/app/eso/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/lib:/usr/lib:/proc/boot \
./qnx_swap_bench --mode sweep --seconds 5 --csv /tmp/swap_sweep.csv
# Tip: drop "/mnt/app/root/retroarch/lib:" from LD_LIBRARY_PATH to A/B against stock QNX Adreno EGL/GLES2.

# 3. Always restore the HMI when finished:
( printf 'exit\nquit\n'; sleep 1 ) | /mnt/app/armle/usr/bin/telnet 127.0.0.1 19850
```

### Operational Safety Rules on QNX 6.5
- **Never `kill -9`** `qnx_swap_bench` (always `Ctrl-C` or `kill -TERM` + `wait` so Screen/GSL tear down cleanly).
- **Never pass `--buffers 4`** (only `2` or `3`).
- `/tmp` is flat (no subdirectories); `/ramdisk` is 20 MB total; `/fs/tmpfs` is `noexec`.

---

## 5. Baseline Measurements on `flo-wifi` (`--mode sweep --seconds 3`)

| Mode | GL Eff FPS | `draw_ms` avg/p50/max | `swap_ms` avg/p50/max | `vsync_ms` avg/p50/max | `total_ms` avg/p50/max | `flo_mirror` (`/dev/shmem/flo_fps`) |
| :--- | ---: | :--- | :--- | :--- | :--- | :--- |
| `novsync` | 72.28 | 0.061 / 0.068 / 0.233 | 13.768 / 2.655 / **31.074** | 0.002 / 0.001 / 0.007 | 13.831 / 2.683 / 31.107 | +81f (**26.74 Hz**), +81p, reprog+0, to+0 |
| `screen-vsync` | **52.05** | 0.087 / 0.090 / 0.190 | 1.095 / 1.055 / 4.348 | **18.023 / 17.932 / 20.372** | 19.205 / 19.125 / 22.127 | +119f (**39.45 Hz**), +118p, reprog+0, to+0 |
| `egl-vsync` | 116.29 | 0.055 / 0.038 / 0.247 | 8.540 / 3.875 / **31.604** | 0.002 / 0.001 / 0.006 | 8.597 / 3.960 / 31.640 | +124f (**41.20 Hz**), +125p, reprog+0, to+0 |
| `adaptive` | **51.00** | 0.117 / 0.096 / 0.240 | 1.346 / 1.229 / 6.064 | **18.137 / 17.953 / 22.279** | 19.600 / 19.156 / 24.047 | +177f (**59.00 Hz**), +182p, reprog+0, to+0 |
| `paced-60` | 59.97 | 0.108 / 0.093 / 0.237 | 1.329 / 1.147 / 6.029 | 15.230 / 15.372 / 18.353 | 16.667 / 17.056 / 18.936 | +158f (**52.35 Hz**), +161p, reprog+0, to+0 |
| `low-30` | 29.99 | 0.108 / 0.093 / 0.247 | 1.243 / 1.158 / 4.263 | 31.984 / 32.022 / 33.473 | 33.335 / 33.229 / 34.720 | +138f (**45.99 Hz**), +138p, reprog+0, to+0 |
| `low-30-vsync` | 30.01 | 0.110 / 0.088 / 1.102 | 1.246 / 1.130 / 3.683 | 31.960 / 32.003 / 34.666 | 33.316 / 33.232 / 35.702 | +109f (**35.94 Hz**), +109p, reprog+0, to+0 |
| `low-20` | 20.00 | 0.098 / 0.093 / 0.207 | 1.195 / 1.093 / 3.318 | 48.700 / 49.030 / 49.308 | 49.994 / 50.318 / 50.635 | +117f (**39.00 Hz**), +119p, reprog+0, to+0 |

### Specific Questions to Investigate in `flo_dsi_mirror` / `libhaldisplay_asic_AF.so`
1. **Why does `screen_wait_vsync()` on `dpy-4` tick every ~19–24 ms (40–52 Hz) instead of 16.67 ms (60 Hz)?** (And why does it degrade further from ~52 Hz right after boot to ~40–42 Hz once Krait throttles to 941 MHz?)
2. **Why does uncapped `novsync` / `egl-vsync` stall `screen_post_window` up to ~31 ms and starve `flo_dsi_mirror` down to 26–41 Hz**, whereas `adaptive` / `paced-60` can reach 52–59 Hz? (Buffer-lock contention between Screen `FLUSH(8)` and `flo_dsi_mirror`'s `MSM_ROTATOR` readback, priority inversion, or synchronous wait?)
3. **Why does `SCREEN_PROPERTY_SWAP_INTERVAL=1` (`egl-vsync`) run at ~116 FPS** instead of pacing to 60 Hz?
4. **Target success criteria:** `screen-vsync` and `adaptive` running at **~59–60 FPS** (`vsync_ms <= 16.7 ms`), `paced-60` sustaining **~59–60 Hz** in `flo_mirror` with zero visible bar stutter, and `novsync` not collapsing `flo_mirror` below ~55–60 Hz.
