#!/usr/bin/env bash
# Build, deploy, and run the non-submitting GSL ABI probe on the connected HU.
#
# Usage:
#   SSH_TARGET=root@<hu-ip> ./gsl-abi/run-probe.sh [--no-build] [--out <dir>] [probe-args...]
#   ./gsl-abi/run-probe.sh --target root@<hu-ip> [--no-build] [--out <dir>] [probe-args...]
#   AUDI_SSH=/path/to/helper ./gsl-abi/run-probe.sh [probe-args...]
#
# Optional env:
#   SSH_TARGET  Standard SSH destination (e.g. root@<hu-ip> or ~/.ssh/config alias).
#   SSH_OPTS    Extra flags passed to `ssh` (word-split; e.g. "-o HostKeyAlgorithms=+ssh-rsa").
#   AUDI_SSH    Optional custom SSH wrapper supporting `<helper> exec <cmd>`.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
SSH_SCRIPT="${AUDI_SSH:-}"
TARGET="${SSH_TARGET:-}"
BINARY="$ROOT/build/gsl-abi/qnx_gsl_probe"
REMOTE_BINARY=/tmp/qnx_gsl_probe
OUT_ROOT="$ROOT/build/gsl-abi/runs"
build=1
probe_args=()

usage() {
   sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
   exit "${1:-0}"
}

while [ $# -gt 0 ]; do
   case "$1" in
      -h|--help)
         usage 0 ;;
      --no-build)
         build=0
         shift ;;
      --target)
         [ $# -ge 2 ] || { echo "--target needs an SSH destination (e.g. root@host)" >&2; exit 2; }
         TARGET="$2"
         shift 2 ;;
      --out)
         [ $# -ge 2 ] || { echo "--out needs a directory" >&2; exit 2; }
         OUT_ROOT="$2"
         shift 2 ;;
      *)
         case "$1" in
            *[!A-Za-z0-9_./=:+-]*)
               echo "unsupported character in probe argument: $1" >&2
               exit 2 ;;
         esac
         probe_args+=("$1")
         shift ;;
   esac
done

remote_exec() {
   local cmd="$1"
   if [ -n "$SSH_SCRIPT" ]; then
      "$SSH_SCRIPT" exec "$cmd"
   else
      local -a extra_opts=()
      if [ -n "${SSH_OPTS:-}" ]; then
         # shellcheck disable=SC2206
         extra_opts=($SSH_OPTS)
      fi
      ssh "${extra_opts[@]}" "$TARGET" "$cmd"
   fi
}

if [ -n "$SSH_SCRIPT" ]; then
   [ -x "$SSH_SCRIPT" ] || { echo "SSH helper is not executable: $SSH_SCRIPT" >&2; exit 1; }
elif [ -z "$TARGET" ]; then
   echo "missing target: pass --target root@<hu-ip>, set SSH_TARGET, or set AUDI_SSH=/path/to/helper" >&2
   exit 1
fi

if [ "$build" -eq 1 ]; then
   make -C "$ROOT" gsl-abi
fi
[ -f "$BINARY" ] || { echo "missing probe binary: $BINARY" >&2; exit 1; }

running_ra="$(remote_exec 'pidin -P retroarch 2>/dev/null' || true)"
if printf '%s\n' "$running_ra" | grep -q retroarch; then
   echo "RetroArch is running; close it before probing the GSL device." >&2
   exit 1
fi

echo ">> deploying $REMOTE_BINARY"
remote_exec "cat > $REMOTE_BINARY.tmp" < "$BINARY"
remote_exec "chmod 755 $REMOTE_BINARY.tmp && mv $REMOTE_BINARY.tmp $REMOTE_BINARY"

remote_args=""
for arg in "${probe_args[@]}"; do
   remote_args+=" '$arg'"
done

remote_env='export LD_LIBRARY_PATH=/mnt/app/eso/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/eso/lib:/eso/lib/factories:/armle/lib:/lib:/usr/lib:/proc/boot; export GRAPHICS_ROOT=/proc/boot/; export IPL_CONFIG_DIR=/etc/eso/production;'
remote_command="$remote_env $REMOTE_BINARY$remote_args"

stamp="$(date +%Y%m%d-%H%M%S)"
out="$OUT_ROOT/run-$stamp"
mkdir -p "$out"
printf '%s\n' "$remote_command" > "$out/remote-command.txt"

echo ">> running non-submitting probe"
set +e
remote_exec "$remote_command" > "$out/probe.log" 2> "$out/probe.stderr"
status=$?
set -e

echo ">> exit $status; artifacts: $out"
sed -n '1,120p' "$out/probe.log"
sed -n '1,80p' "$out/probe.stderr" >&2
exit "$status"
