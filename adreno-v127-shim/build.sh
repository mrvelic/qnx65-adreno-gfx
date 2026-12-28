#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
OUT="${QFD_SHIM_OUT:-$ROOT/dist/adreno-v127-shim}"
GEN="$ROOT/build/adreno-v127-shim/gen"
ANDROID_DIR="${1:-${QFD_ANDROID_V127_DIR:-$ROOT/build/adreno-v127-blobs}}"
[ -n "$ANDROID_DIR" ] && [ -f "$ANDROID_DIR/libGLESv2_adreno.so" ] || {
   echo "ERROR: Android V@127.0 blobs not found in '$ANDROID_DIR'" >&2
   echo "       Run ./adreno-v127-shim/fetch-blobs.sh or set QFD_ANDROID_V127_DIR" >&2
   exit 1
}
IMAGE="${QFD_TOOLCHAIN_IMAGE:-qnx65-armv7-toolchain:latest}"

mkdir -p "$OUT" "$GEN"

python3 "$HERE/gen_trampolines.py" "$ANDROID_DIR" "$GEN"

CFLAGS="-O2 -Wall -Wextra -Wno-stringop-truncation -march=armv7-a -mtune=cortex-a15 -mfloat-abi=softfp -mfpu=neon-vfpv4"

docker run --rm --platform=linux/amd64 \
   --user "$(id -u):$(id -g)" -e HOME=/tmp \
   -v "$ROOT:/src" -w /src "$IMAGE" \
   sh -c "
   set -e
   # 0. Assemble NEON memcpy/memset as internal symbols for Android driver & GSL shim
   arm-unknown-nto-qnx6.5.0eabi-gcc $CFLAGS -fPIC -c \
      -Dmemcpy=qnx_neon_memcpy -Dmemset=qnx_neon_memset -Dmemmove=qnx_neon_memmove \
      -o /src/build/adreno-v127-shim/qnx_neon_mem.o \
      /src/neon-mem/qnx_neon_mem.S

   # 1. Phase-0 standalone compiler test
   arm-unknown-nto-qnx6.5.0eabi-gcc $CFLAGS \
      -o /src/dist/adreno-v127-shim/phase0_test \
      /src/adreno-v127-shim/android_elf_loader.c \
      /src/adreno-v127-shim/bionic_shim.c \
      /src/adreno-v127-shim/arm_setjmp.S \
      /src/build/adreno-v127-shim/qnx_neon_mem.o \
      /src/adreno-v127-shim/phase0_test.c \
      -lm

   # 2. Phase-1A standalone Pbuffer real GPU render test
   arm-unknown-nto-qnx6.5.0eabi-gcc $CFLAGS \
      -o /src/dist/adreno-v127-shim/phase1a_pbuffer_test \
      /src/adreno-v127-shim/android_elf_loader.c \
      /src/adreno-v127-shim/bionic_shim.c \
      /src/adreno-v127-shim/gsl_shim.c \
      /src/adreno-v127-shim/arm_setjmp.S \
      /src/build/adreno-v127-shim/qnx_neon_mem.o \
      /src/adreno-v127-shim/phase1a_pbuffer_test.c \
      -lm

   # 3. Drop-in libGLESv2.so.1 (Android V@127.0 + QNX Screen zero-copy subdriver)
   arm-unknown-nto-qnx6.5.0eabi-gcc $CFLAGS -fPIC -shared \
      -I/src/build/adreno-v127-shim/gen \
      -Wl,-soname,libGLESv2.so.1 \
      -o /src/dist/adreno-v127-shim/libGLESv2.so.1 \
      /src/adreno-v127-shim/android_elf_loader.c \
      /src/adreno-v127-shim/bionic_shim.c \
      /src/adreno-v127-shim/gsl_shim.c \
      /src/adreno-v127-shim/qnx_eglsub_screen.c \
      /src/adreno-v127-shim/arm_setjmp.S \
      /src/build/adreno-v127-shim/qnx_neon_mem.o \
      /src/build/adreno-v127-shim/gen/adreno_trampolines.S \
      /src/adreno-v127-shim/adreno_wrapper.c \
      -lm

   # 4. Drop-in libEGL.so.1 (forwards all egl* to libGLESv2.so.1)
   arm-unknown-nto-qnx6.5.0eabi-gcc $CFLAGS -fPIC -shared \
      -Wl,-soname,libEGL.so.1 \
      -L/src/dist/adreno-v127-shim \
      -o /src/dist/adreno-v127-shim/libEGL.so.1 \
      /src/build/adreno-v127-shim/gen/libegl_stub.S \
      /src/dist/adreno-v127-shim/libGLESv2.so.1
   "

ln -sf libGLESv2.so.1 "$OUT/libGLESv2.so"
ln -sf libEGL.so.1 "$OUT/libEGL.so"
ls -la "$OUT/libGLESv2.so.1" "$OUT/libEGL.so.1"
