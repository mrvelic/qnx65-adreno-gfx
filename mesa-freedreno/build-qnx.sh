#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
OUT="$ROOT/build/mesa-freedreno"

qnx_exec() {
   if [[ -n "${QNX_RUN:-}" ]]; then
      "$QNX_RUN" "$@"
   elif [[ -x "$ROOT/../qnx65-armv7-toolchain/host-scripts/qnx-run.sh" ]]; then
      QNX_HOST_UID=1 "$ROOT/../qnx65-armv7-toolchain/host-scripts/qnx-run.sh" "$@"
   else
      docker run --rm --platform=linux/amd64 \
         --user "$(id -u):$(id -g)" \
         -v "$ROOT:/src" -w /src \
         "${QNX_DOCKER_IMAGE:-qnx65-armv7-toolchain:latest}" "$@"
   fi
}

cd "$ROOT"
mkdir -p "$OUT"

qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
   -std=c11 -O2 -g -fPIC -fno-omit-frame-pointer \
   -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2 \
   -I/src/mesa-freedreno -I/src/gsl-abi \
   -c /src/mesa-freedreno/qfd_winsys.c \
   -o /src/build/mesa-freedreno/qfd_winsys.o

qnx_exec arm-unknown-nto-qnx6.5.0eabi-ar rcs \
   /src/build/mesa-freedreno/libqfd_winsys.a \
   /src/build/mesa-freedreno/qfd_winsys.o

qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
   -std=c11 -O2 -g -fPIC -fno-omit-frame-pointer \
   -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2 \
   -I/src/mesa-freedreno -I/src/gsl-abi \
   -c /src/mesa-freedreno/qfd_drmif_bridge.c \
   -o /src/build/mesa-freedreno/qfd_drmif_bridge.o

qnx_exec arm-unknown-nto-qnx6.5.0eabi-ar rcs \
   /src/build/mesa-freedreno/libqfd_drmif_bridge.a \
   /src/build/mesa-freedreno/qfd_drmif_bridge.o

qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
   -std=c11 -O2 -g -fno-omit-frame-pointer \
   -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2 \
   -I/src/mesa-freedreno -I/src/gsl-abi \
   /src/mesa-freedreno/qfd_winsys.c \
   /src/mesa-freedreno/qfd_winsys_selftest.c \
   -o /src/build/mesa-freedreno/qfd_winsys_selftest.symbols

qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
   -std=c11 -O2 -g -fno-omit-frame-pointer \
   -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2 \
   -I/src/mesa-freedreno -I/src/gsl-abi \
   /src/mesa-freedreno/qfd_winsys.c \
   /src/mesa-freedreno/qfd_info_probe.c \
   -o /src/build/mesa-freedreno/qfd_info_probe.symbols

for probe in qfd_mem_probe qfd_context_probe qfd_submit_probe \
             qfd_memwrite_probe qfd_triangle_probe qfd_screen_import_probe; do
   qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
      -std=c11 -O2 -g -fno-omit-frame-pointer \
      -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2 \
      -I/src/mesa-freedreno -I/src/gsl-abi \
      /src/mesa-freedreno/qfd_winsys.c \
      "/src/mesa-freedreno/$probe.c" \
      -o "/src/build/mesa-freedreno/$probe.symbols"
done

qnx_exec arm-unknown-nto-qnx6.5.0eabi-gcc \
   -std=c11 -O2 -g -fno-omit-frame-pointer \
   -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2 \
   -I/src/mesa-freedreno -I/src/gsl-abi \
   /src/mesa-freedreno/qfd_winsys.c \
   /src/mesa-freedreno/qfd_drmif_bridge.c \
   /src/mesa-freedreno/qfd_drmif_probe.c \
   -o /src/build/mesa-freedreno/qfd_drmif_probe.symbols

cp "$OUT/qfd_winsys_selftest.symbols" "$OUT/qfd_winsys_selftest"
cp "$OUT/qfd_info_probe.symbols" "$OUT/qfd_info_probe"
for probe in qfd_mem_probe qfd_context_probe qfd_submit_probe \
             qfd_memwrite_probe qfd_triangle_probe qfd_screen_import_probe \
             qfd_drmif_probe; do
   cp "$OUT/$probe.symbols" "$OUT/$probe"
done
qnx_exec arm-unknown-nto-qnx6.5.0eabi-strip \
   /src/build/mesa-freedreno/qfd_winsys_selftest \
   /src/build/mesa-freedreno/qfd_info_probe \
   /src/build/mesa-freedreno/qfd_mem_probe \
   /src/build/mesa-freedreno/qfd_context_probe \
   /src/build/mesa-freedreno/qfd_submit_probe \
   /src/build/mesa-freedreno/qfd_memwrite_probe \
   /src/build/mesa-freedreno/qfd_triangle_probe \
   /src/build/mesa-freedreno/qfd_screen_import_probe \
   /src/build/mesa-freedreno/qfd_drmif_probe

echo ">> built QNX Freedreno transport probes"
file "$OUT/qfd_winsys.o" "$OUT/libqfd_winsys.a" \
   "$OUT/qfd_drmif_bridge.o" "$OUT/libqfd_drmif_bridge.a" \
   "$OUT/qfd_winsys_selftest" "$OUT/qfd_info_probe" \
   "$OUT/qfd_mem_probe" "$OUT/qfd_context_probe" \
   "$OUT/qfd_submit_probe" "$OUT/qfd_memwrite_probe" \
   "$OUT/qfd_triangle_probe" "$OUT/qfd_screen_import_probe" \
   "$OUT/qfd_drmif_probe"
(
   cd "$OUT"
   shasum -a 256 libqfd_winsys.a libqfd_drmif_bridge.a \
      qfd_winsys_selftest qfd_info_probe qfd_mem_probe qfd_context_probe \
      qfd_submit_probe qfd_memwrite_probe qfd_triangle_probe \
      qfd_screen_import_probe qfd_drmif_probe \
      > SHA256SUMS
   cat SHA256SUMS
)
