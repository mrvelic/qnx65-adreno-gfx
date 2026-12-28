#!/bin/sh
# Self-contained on-unit launcher for qnx_swap_bench (QNX 6.5 / MHI2Q / flo-wifi).
# Handles Mesa LD_LIBRARY_PATH, dmdt working dir, and RaControlServer (127.0.0.1:19850)
# HMI enter-nolaunch / exit transitions automatically.
#
# Usage (directly on QNX via SSH):
#   /mnt/app/root/retroarch/run-swap-bench.sh --mode sweep --seconds 5
#   /mnt/app/root/retroarch/run-swap-bench.sh --mode stress --seconds 30 --driver mesa
#   /mnt/app/root/retroarch/run-swap-bench.sh --driver adreno --mode stress --seconds 30
#   /mnt/app/root/retroarch/run-swap-bench.sh --driver stock --mode novsync --seconds 5
#   /mnt/app/root/retroarch/run-swap-bench.sh --no-hmi --mode novsync --seconds 5
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
WORK_DIR="${QFD_SWAP_BENCH_WORKDIR:-$SCRIPT_DIR}"
BIN="${QFD_SWAP_BENCH_BIN:-$WORK_DIR/qnx_swap_bench}"
MESA_LIB_DIR="${QFD_MESA_LIB_DIR:-$WORK_DIR/lib}"
CTL_PORT="${MMI_CTL_PORT:-19850}"
USE_HMI=1
DRIVER="mesa"

_nargs=$#
while [ "$_nargs" -gt 0 ]; do
   arg="$1"
   shift
   _nargs=$((_nargs - 1))
   case "$arg" in
      --no-hmi)
         USE_HMI=0
         ;;
      --driver)
         if [ "$_nargs" -eq 0 ]; then
            echo "ERROR: --driver requires an argument (mesa|adreno|stock)" >&2
            exit 2
         fi
         DRIVER="$1"
         shift
         _nargs=$((_nargs - 1))
         ;;
      --driver=*)
         DRIVER="${arg#--driver=}"
         ;;
      *)
         set -- "$@" "$arg"
         ;;
   esac
done

if [ ! -x "$BIN" ]; then
   echo "ERROR: $BIN not found or not executable" >&2
   exit 1
fi

# Ensure M.I.B. / QNX utilities (nc/telnet/pidin/etc.) are in PATH
export PATH="/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/bin:/mnt/app/armle/usr/sbin:$PATH"
export IPL_CONFIG_DIR="/etc/eso/production"
export GRAPHICS_ROOT="/proc/boot/"
BASE_LD_PATH="/mnt/app/eso/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/lib:/usr/lib:/proc/boot"

case "$DRIVER" in
   mesa)
      export LD_LIBRARY_PATH="$MESA_LIB_DIR:$BASE_LD_PATH"
      ;;
   adreno)
      ADRENO_SHIM_DIR=""
      for _cand in "${QFD_ADRENO_DIR:-}" "$WORK_DIR/lib/adreno_v127" "/ramdisk/adreno_v127"; do
         [ -n "$_cand" ] || continue
         if [ -f "$_cand/libGLESv2.so.1" ] && [ -f "$_cand/libEGL.so.1" ]; then
            ADRENO_SHIM_DIR="$_cand"
            break
         fi
      done
      if [ -z "$ADRENO_SHIM_DIR" ]; then
         echo "ERROR: --driver adreno requires libGLESv2.so.1 and libEGL.so.1 in QFD_ADRENO_DIR, $WORK_DIR/lib/adreno_v127, or /ramdisk/adreno_v127" >&2
         exit 1
      fi
      export LD_LIBRARY_PATH="$ADRENO_SHIM_DIR:$BASE_LD_PATH"
      if [ -z "${QFD_ADRENO_DIR:-}" ]; then
         if [ -f "$ADRENO_SHIM_DIR/libGLESv2_adreno.so" ]; then
            export QFD_ADRENO_DIR="$ADRENO_SHIM_DIR"
         elif [ -f "/ramdisk/adreno_v127/libGLESv2_adreno.so" ]; then
            export QFD_ADRENO_DIR="/ramdisk/adreno_v127"
         fi
      fi
      ;;
   stock)
      export LD_LIBRARY_PATH="$BASE_LD_PATH"
      ;;
   *)
      echo "ERROR: unknown --driver '$DRIVER' (expected mesa|adreno|stock)" >&2
      exit 2
      ;;
esac

hmi_ctl() {
   _cmd="$1"
   if command -v nc >/dev/null 2>&1; then
      printf '%s\nquit\n' "$_cmd" | nc 127.0.0.1 "$CTL_PORT" 2>/dev/null
   elif command -v telnet >/dev/null 2>&1; then
      ( printf '%s\nquit\n' "$_cmd"; sleep 1 ) | telnet 127.0.0.1 "$CTL_PORT" 2>/dev/null | grep -E '^(OK|ERR) ' || true
   else
      echo "WARN: neither nc nor telnet found; skipping HMI ctl '$_cmd'" >&2
      return 1
   fi
}

HMI_ENTERED=0
cleanup() {
   if [ "$HMI_ENTERED" = "1" ]; then
      echo ">> Exiting HMI Games context (127.0.0.1:$CTL_PORT)..."
      hmi_ctl "exit" || true
      HMI_ENTERED=0
   fi
}
trap cleanup EXIT INT TERM

if [ "$USE_HMI" = "1" ]; then
   echo ">> Entering HMI Games context via RaControlServer (127.0.0.1:$CTL_PORT)..."
   if hmi_ctl "enter-nolaunch" | grep -q "^OK"; then
      HMI_ENTERED=1
      sleep 2
      # Signal pcm-ready so RaControlServer does not time out after ~10s on long sweeps
      hmi_ctl "pcm-ready" >/dev/null 2>&1 || true
      hmi_ctl "status" || true
   else
      echo "WARN: RaControlServer enter-nolaunch did not return OK (continuing anyway; pass --no-hmi if HMI is not on MainWizard)" >&2
   fi
fi

# Run from WORK_DIR (must contain ./config/framework.json when using dmdt routing)
cd "$WORK_DIR"
exec_rc=0
"$BIN" "$@" || exec_rc=$?
exit "$exec_rc"
