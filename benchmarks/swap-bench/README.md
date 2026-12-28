# `qnx_swap_bench` — QNX 6.5 Swapchain & Frame-Timing Benchmark

Standalone ARMv7 QNX 6.5 EGL/GLES2 diagnostic tool for comparing swapchain pacing modes (`novsync`, `screen-vsync`, `egl-vsync`, `adaptive`, `paced-60`, `low-30`, `low-30-vsync`, `low-20`) on Audi MHI2Q (`Adreno 320` / Mesa `fd3` / stock `libdisplayinit.so` + `libscreen.so.1`) and diagnosing capture/mirror pipelines such as `flo_dsi_mirror`.

## Building

From the repository root (cross-compiles automatically inside `qnx65-armv7-toolchain:latest`):

```sh
make -C benchmarks/swap-bench
# or:
./build.sh swap-bench
```

Outputs:
- `build/swap-bench/qnx_swap_bench` — unstripped ELF with DWARF symbols
- `dist/benchmarks/qnx_swap_bench` — stripped binary ready to copy to the head unit

## Visual Pattern

Zero external assets are required; everything is drawn with pure GLES2 shaders:
- **Per-mode background tint** so screenshots/video identify the active mode immediately.
- **64 px vertical grid & top/bottom tick marks** across the full width.
- **Primary sweeping bar (white, 12 px)**: steps `(frame * 16) % width` per frame (or `512 px/sec` with `--time-based`).
- **Secondary reference bar (gold, 12 px)**: always moves at `512 px/sec` (`CLOCK_MONOTONIC`) in the lower band so dropped frames and variable pacing stand out immediately against the primary bar.
- **Corner parity blocks (24x24 px)**: toggle bright white/magenta every rendered frame in all 4 corners to expose 60 Hz vs 30 Hz vs dropped/duplicated captures.
- **Built-in 5x7 GLES2 HUD**: renders active `MODE`, live rolling `FPS`, `FRM` counter, and `SWAP` time (`ms`).

## Running Directly on the Tablet (`flo-wifi`) or Head Unit

Both the stripped binary and a self-contained launcher wrapper are deployed directly on `flo-wifi` under `/mnt/app/root/retroarch/`:
- Binary: `/mnt/app/root/retroarch/qnx_swap_bench`
- Turnkey wrapper: `/mnt/app/root/retroarch/run-swap-bench.sh`
- Mesa Freedreno GLES/EGL libs: `/mnt/app/root/retroarch/lib/libEGL.so.1` and `/mnt/app/root/retroarch/lib/libGLESv2.so.1`
- Required `dmdt` working directory: `/mnt/app/root/retroarch` (contains `./config/framework.json`)

### Option A — One-command turnkey wrapper (recommended)

`run-swap-bench.sh` automatically sets `LD_LIBRARY_PATH` (Mesa first), `IPL_CONFIG_DIR`, `GRAPHICS_ROOT`, enters the HMI display context (`127.0.0.1:19850` `enter-nolaunch`), runs `qnx_swap_bench`, and always restores the HMI (`exit`) on completion or `Ctrl-C`:

```sh
# Full 8-mode sweep (5 seconds per mode, ~40s total) with per-frame CSV:
/mnt/app/root/retroarch/run-swap-bench.sh --mode sweep --seconds 5 --csv /tmp/swap_sweep.csv

# Single mode (e.g. 60 Hz software-paced, or screen_wait_vsync, or uncapped novsync):
/mnt/app/root/retroarch/run-swap-bench.sh --mode screen-vsync --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode novsync --seconds 10
/mnt/app/root/retroarch/run-swap-bench.sh --mode paced-60 --seconds 10

# Stress test against Mesa, Android V@127.0 shim, or stock QNX Adreno:
/mnt/app/root/retroarch/run-swap-bench.sh --driver mesa --mode stress --seconds 30
/mnt/app/root/retroarch/run-swap-bench.sh --driver adreno --mode stress --seconds 30 --stress-mb 48
/mnt/app/root/retroarch/run-swap-bench.sh --driver stock --mode stress --seconds 30

# Skip HMI enter/exit if Kanzi/HMI is not running or you already switched context:
/mnt/app/root/retroarch/run-swap-bench.sh --no-hmi --no-route --mode screen-vsync --seconds 10
```

### Option B — Manual invocation (no wrapper)

1. **Hide Kanzi / claim display context 90** via the HMI hook (`RaControlServer` listening on TCP `127.0.0.1:19850` — ensure the HMI is on MainWizard, not inside CarPlay):
   ```sh
   printf 'enter-nolaunch\nquit\n' | nc 127.0.0.1 19850
   sleep 2
   printf 'status\nquit\n' | nc 127.0.0.1 19850   # expect: OK raRunning=true ...
   ```
2. **Run `qnx_swap_bench` from `/mnt/app/root/retroarch`** (so `dmdt` finds `./config/framework.json`) with Mesa ahead of stock libs in `LD_LIBRARY_PATH`:
   ```sh
   cd /mnt/app/root/retroarch
   IPL_CONFIG_DIR=/etc/eso/production \
   GRAPHICS_ROOT=/proc/boot/ \
   LD_LIBRARY_PATH=/mnt/app/root/retroarch/lib:/mnt/app/eso/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/lib:/usr/lib:/proc/boot \
   ./qnx_swap_bench --mode sweep --seconds 5 --csv /tmp/swap_sweep.csv
   ```
   *(To compare against stock QNX Adreno libs instead of Mesa, drop `/mnt/app/root/retroarch/lib:` from `LD_LIBRARY_PATH`.)*
3. **Restore the HMI** afterward:
   ```sh
   printf 'exit\nquit\n' | nc 127.0.0.1 19850
   ```
4. **Safety rules:** Never `kill -9` a running `qnx_swap_bench` (always use `kill -TERM` or `Ctrl-C` so EGL/GSL/Screen tear down cleanly). Never pass `--buffers 4` (only `2` or `3`). `/ramdisk` has only 20 MB total; `/tmp` is flat (no `mkdir`).

## CLI Options

- `--mode <name>`: `novsync`, `screen-vsync`, `egl-vsync`, `adaptive`, `paced-60`, `low-30`, `low-30-vsync`, `low-20`, `stress`, or `sweep` (default: `screen-vsync`; `sweep` excludes `stress`).
- `--seconds <N>`: duration per mode in seconds (default: `8`).
- `--buffers <2|3>`: Screen render buffer count (default: `3`; `4` is disallowed).
- `--width <W> --height <H>`: window dimensions (default: `1024x480`).
- `--displayable <ID>`: `libdisplayinit` displayable ID (default: `43`).
- `--context <ID>`: `dmdt` display context ID (default: `90`).
- `--no-route`: skip `dmdt` context routing.
- `--gpu-passes <N>`: fragment passes per frame (default: `1`; `12` in `stress` mode).
- `--stress-mb <N>`: rotating `512x512` RGBA texture + VBO working set in MiB for `stress` mode (default: `32`, clamped `4..128`).
- `--stress-churn` / `--stress-churn-every <K>`: delete and recreate 1 texture + 1 VBO slot every `K` frames in `stress` mode (default: `15`; `0` disables).
- `--time-based`: move primary bar at `512 px/sec` instead of `16 px/frame`.
- `--vsync`: also call `screen_wait_vsync()` in `paced-60` / `low-30` / `low-20` / `stress`.
- `--csv <path>`: write per-frame `mode,frame,t_ms,draw_ms,swap_ms,vsync_ms,total_ms`.
- `--driver <mesa|adreno|stock>` (`run-swap-bench.sh` only): select Mesa Freedreno (`$RA_DIR/lib`, default), Android `V@127.0` shim (`$RA_DIR/lib/adreno_v127` + `QFD_ADRENO_DIR=/fs/sda0/retroarch/adreno_v127`), or stock QNX Adreno (`/mnt/app/eso/lib`).
- `--help`: show CLI usage.

## Summary Output

For each mode, `qnx_swap_bench` reports `frames`, `elapsed_s`, `eff_fps`, `vsync_timeouts`, and `avg / p50 / p95 / p99 / max` (ms) for `draw_ms`, `swap_ms`, `vsync_ms`, and `total_ms`. If `/dev/shmem/flo_fps` is present, it also reads start/end values and reports the delta/rate.
