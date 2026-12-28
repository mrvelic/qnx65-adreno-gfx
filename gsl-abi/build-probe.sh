#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
QNX="$ROOT/../qnx65-armv7-toolchain/host-scripts/qnx-run.sh"
OUT="$ROOT/build/gsl-abi/qnx_gsl_probe"
SYMBOLS="$ROOT/build/gsl-abi/qnx_gsl_probe.symbols"

mkdir -p "$ROOT/build/gsl-abi"

if [ -x "$QNX" ]; then
   QNX_HOST_UID=1 "$QNX" arm-unknown-nto-qnx6.5.0eabi-gcc \
      -std=c11 -O2 -g -fno-omit-frame-pointer \
      -Wall -Wextra -Wshadow -Wformat=2 \
      -I/src/gsl-abi \
      /src/gsl-abi/qnx_gsl_probe.c \
      -o /src/build/gsl-abi/qnx_gsl_probe.symbols
   cp "$SYMBOLS" "$OUT"
   QNX_HOST_UID=1 "$QNX" arm-unknown-nto-qnx6.5.0eabi-strip /src/build/gsl-abi/qnx_gsl_probe
else
   docker run --rm --platform=linux/amd64 --user "$(id -u):$(id -g)" -e HOME=/tmp \
      -v "$ROOT:/src" -w /src "${QNX_DOCKER_IMAGE:-qnx65-armv7-toolchain:latest}" \
      sh -eu -c '
         arm-unknown-nto-qnx6.5.0eabi-gcc -std=c11 -O2 -g -fno-omit-frame-pointer \
            -Wall -Wextra -Wshadow -Wformat=2 \
            -I/src/gsl-abi /src/gsl-abi/qnx_gsl_probe.c \
            -o /src/build/gsl-abi/qnx_gsl_probe.symbols
         cp /src/build/gsl-abi/qnx_gsl_probe.symbols /src/build/gsl-abi/qnx_gsl_probe
         arm-unknown-nto-qnx6.5.0eabi-strip /src/build/gsl-abi/qnx_gsl_probe
      '
fi

echo ">> built $OUT"
ls -lh "$OUT" "$SYMBOLS"
shasum -a 256 "$OUT" "$SYMBOLS"
