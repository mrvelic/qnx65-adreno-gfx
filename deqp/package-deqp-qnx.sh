#!/usr/bin/env bash
# Package built QNX dEQP-GLES2 / dEQP-GLES3 artifacts into a deployable tarball.
#
# Usage:
#   ./deqp/package-deqp-qnx.sh [WORK_DIR] [--standalone]
#
# Default WORK_DIR: build/deqp-qnx (falls back to /tmp/deqp-qnx-investigation if present).
# Output: dist/deqp/deqp-qnx-bundle.tar.gz
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
MESA_LIBS="${QFD_MESA_ARTIFACTS:-$ROOT/dist/mesa-freedreno}"
IMAGE="${QNX_DOCKER_IMAGE:-qnx65-armv7-toolchain:latest}"

STANDALONE=0
WORK_DIR=""
for arg in "$@"; do
   case "$arg" in
      --standalone) STANDALONE=1 ;;
      *) WORK_DIR="$arg" ;;
   esac
done

if [[ -z "$WORK_DIR" ]]; then
   if [[ -f "$ROOT/build/deqp-qnx/deqp-gles2-stripped" ]]; then
      WORK_DIR="$ROOT/build/deqp-qnx"
   elif [[ -f "/tmp/deqp-qnx-investigation/deqp-gles2-stripped" ]]; then
      WORK_DIR="/tmp/deqp-qnx-investigation"
   else
      echo "ERROR: no dEQP build directory found; run build-deqp-qnx.sh or pass WORK_DIR" >&2
      exit 1
   fi
fi

BUILD_SUB="$WORK_DIR/build-b14"
[[ -d "$BUILD_SUB" ]] || BUILD_SUB="$WORK_DIR/build"

OUT_TAR="$ROOT/dist/deqp/deqp-qnx-bundle.tar.gz"
OUT_STAGE="$ROOT/dist/deqp/deqp-stage"
STAGE_TMP="$(mktemp -d)"
trap 'rm -rf "$STAGE_TMP"' EXIT

PKG="$STAGE_TMP/deqp"
mkdir -p "$PKG/bin" "$PKG/lib" "$PKG/logs"

cp "$WORK_DIR/deqp-gles2-stripped" "$PKG/bin/deqp-gles2"
cp "$WORK_DIR/deqp-gles3-stripped" "$PKG/bin/deqp-gles3"
chmod 0755 "$PKG/bin/deqp-gles2" "$PKG/bin/deqp-gles3"

cp -a "$BUILD_SUB/modules/gles2/gles2" "$PKG/bin/gles2"
cp -a "$BUILD_SUB/modules/gles3/gles3" "$PKG/bin/gles3"

# libpng18 runtime (real file, not symlink, so scp -O -r / tar extraction is self-contained)
PNG_REAL="$(readlink -f "$WORK_DIR/stage/lib/libpng18.so.18")"
cp "$PNG_REAL" "$PKG/lib/libpng18.so.18"
chmod 0755 "$PKG/lib/libpng18.so.18"

cp "$HERE/run-deqp.sh" "$PKG/run-deqp.sh"
chmod 0755 "$PKG/run-deqp.sh"

# Save symlink-free unpacked tree for scp -O -C -r (QNX default PATH has no tar)
rm -rf "$OUT_STAGE"
mkdir -p "$OUT_STAGE"
cp -a "$PKG" "$OUT_STAGE/deqp"

if [[ "$STANDALONE" -eq 1 ]]; then
   cp "$MESA_LIBS/libEGL.so.1" "$PKG/lib/libEGL.so.1"
   cp "$MESA_LIBS/libGLESv2.so.1" "$PKG/lib/libGLESv2.so.1"
   ln -s libEGL.so.1 "$PKG/lib/libEGL.so"
   ln -s libGLESv2.so.1 "$PKG/lib/libGLESv2.so"
   cp "$MESA_LIBS/libEGL.so.1" "$OUT_STAGE/deqp/lib/libEGL.so.1"
   cp "$MESA_LIBS/libGLESv2.so.1" "$OUT_STAGE/deqp/lib/libGLESv2.so.1"
else
   # Expect libEGL.so.1 / libGLESv2.so.1 to be supplied via QFD_GL_LIB_DIR
   # (e.g. /ramdisk/mesa_new or /ramdisk/adreno_v127) with unversioned symlinks.
   :
fi

mkdir -p "$(dirname "$OUT_TAR")"
tar -C "$STAGE_TMP" -czf "$OUT_TAR" deqp

echo ">> packaged $OUT_TAR ($(du -h "$OUT_TAR" | awk '{print $1}'), standalone=$STANDALONE)"
echo ">> unpacked scp tree: $OUT_STAGE/deqp (use scp -O -C -r, then ln -sf libEGL.so / libGLESv2.so on HU)"
