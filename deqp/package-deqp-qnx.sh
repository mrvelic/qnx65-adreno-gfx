#!/usr/bin/env bash
# Package built QNX dEQP-GLES2 / dEQP-GLES3 artifacts into a deployable tarball.
#
# Usage:
#   ./deqp/package-deqp-qnx.sh [WORK_DIR] [--standalone]
#
# Default WORK_DIR: build/deqp-qnx
# Output: dist/deqp/deqp-qnx-bundle.tar.gz
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
MESA_LIBS="${QFD_MESA_ARTIFACTS:-$ROOT/dist/mesa-freedreno}"

STANDALONE=0
WORK_DIR=""
for arg in "$@"; do
   case "$arg" in
      --standalone) STANDALONE=1 ;;
      *) WORK_DIR="$arg" ;;
   esac
done

WORK_DIR="${WORK_DIR:-${DEQP_WORK_DIR:-$ROOT/build/deqp-qnx}}"
[[ -f "$WORK_DIR/deqp-gles2-stripped" ]] || {
   echo "ERROR: missing $WORK_DIR/deqp-gles2-stripped; run 'make deqp' or pass WORK_DIR" >&2
   exit 1
}

BUILD_SUB="$WORK_DIR/build"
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

# libpng runtime (real file, not symlink, so scp -O -r / tar extraction is self-contained)
PNG_SONAME=""
for cand in libpng16.so.16 libpng18.so.18; do
   if [[ -e "$WORK_DIR/stage/lib/$cand" ]]; then
      PNG_SONAME="$cand"
      break
   fi
done
[[ -n "$PNG_SONAME" ]] || {
   echo "ERROR: could not find libpng16.so.16 or libpng18.so.18 in $WORK_DIR/stage/lib" >&2
   exit 1
}
PNG_REAL="$(readlink -f "$WORK_DIR/stage/lib/$PNG_SONAME")"
cp "$PNG_REAL" "$PKG/lib/$PNG_SONAME"
chmod 0755 "$PKG/lib/$PNG_SONAME"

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
fi

mkdir -p "$(dirname "$OUT_TAR")"
tar -C "$STAGE_TMP" -czf "$OUT_TAR" deqp

echo ">> packaged $OUT_TAR ($(du -h "$OUT_TAR" | awk '{print $1}'), standalone=$STANDALONE, png=$PNG_SONAME)"
echo ">> unpacked scp tree: $OUT_STAGE/deqp (use scp -O -C -r, then ln -sf libEGL.so / libGLESv2.so on HU)"
