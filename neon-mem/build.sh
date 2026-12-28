#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
OUT="${QFD_NEON_OUT:-$ROOT/dist/neon-mem}"
SO_OUT="$OUT/libqnx_neon_mem.so"
TEST_QNX_OUT="$OUT/test_neon_mem"

qnx_exec() {
   if [[ -n "${QNX_RUN:-}" ]]; then
      "$QNX_RUN" "$@"
   elif [[ -x "$ROOT/../qnx65-armv7-toolchain/host-scripts/qnx-run.sh" ]]; then
      QNX_HOST_UID=1 "$ROOT/../qnx65-armv7-toolchain/host-scripts/qnx-run.sh" "$@"
   else
      docker run --rm --platform=linux/amd64 \
         --user "$(id -u):$(id -g)" \
         -e HOME=/tmp \
         -v "$ROOT:/src" -w /src \
         "${QNX_DOCKER_IMAGE:-qnx65-armv7-toolchain:latest}" "$@"
   fi
}

mkdir -p "$OUT"

echo ">> building QNX 6.5 ARMv7 NEON LD_PRELOAD library: $SO_OUT"
qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
   -march=armv7-a -mfloat-abi=softfp -mfpu=neon \
   -fPIC -nostdlib -shared \
   -Wl,-soname,libqnx_neon_mem.so \
   -Wl,-z,noexecstack \
   /src/neon-mem/qnx_neon_mem.S \
   -o /src/dist/neon-mem/libqnx_neon_mem.so

echo ">> building QNX 6.5 ARMv7 test harness: $TEST_QNX_OUT"
qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
   -std=c99 -O2 -Wall -Wextra -Werror \
   -march=armv7-a -mfloat-abi=softfp -mfpu=neon \
   -DTEST_DIRECT_SYMBOLS \
   /src/neon-mem/test_neon_mem.c \
   /src/neon-mem/qnx_neon_mem.S \
   -o /src/dist/neon-mem/test_neon_mem

echo ">> ELF verification:"
qnx_exec ntoarmv7-readelf -h -d -s -A /src/dist/neon-mem/libqnx_neon_mem.so
qnx_exec ntoarmv7-objdump -d /src/dist/neon-mem/libqnx_neon_mem.so

# Run exhaustive test suite on host if qemu-arm + Linux ARM cross-compiler exist.
if command -v qemu-arm >/dev/null 2>&1 && \
   (command -v arm-linux-gnueabihf-gcc >/dev/null 2>&1 || command -v arm-linux-gnueabi-gcc >/dev/null 2>&1); then
   ARM_CC="$(command -v arm-linux-gnueabi-gcc || command -v arm-linux-gnueabihf-gcc)"
   FLOAT_ABI="softfp"
   if [[ "$ARM_CC" == *gnueabihf* ]]; then
      FLOAT_ABI="hard"
   fi
   TMP_TEST="$(mktemp /tmp/test_neon_mem.XXXXXX)"
   trap 'rm -f "$TMP_TEST"' EXIT
   echo ">> building & running test_neon_mem under qemu-arm ($ARM_CC, -mfloat-abi=$FLOAT_ABI)"
   "$ARM_CC" -O2 -Wall -Wextra -Werror -static \
      -march=armv7-a -mfloat-abi="$FLOAT_ABI" -mfpu=neon \
      -DTEST_DIRECT_SYMBOLS \
      "$HERE/test_neon_mem.c" "$HERE/qnx_neon_mem.S" \
      -o "$TMP_TEST"
   qemu-arm "$TMP_TEST"
elif python3 -c "import unicorn" >/dev/null 2>&1; then
   echo ">> running Unicorn ARMv7-A NEON + Strongly-Ordered verification on $SO_OUT"
   python3 "$HERE/verify_unicorn.py" "$SO_OUT"
elif command -v uv >/dev/null 2>&1; then
   echo ">> running Unicorn ARMv7-A NEON + Strongly-Ordered verification via uv on $SO_OUT"
   uv run --with unicorn python3 "$HERE/verify_unicorn.py" "$SO_OUT"
else
   echo "NOTE: neither qemu-arm+arm-linux-gnueabi*-gcc nor unicorn found on host; run $TEST_QNX_OUT on target HU."
fi

echo ">> SHA-256:"
sha256sum "$SO_OUT" "$TEST_QNX_OUT"
