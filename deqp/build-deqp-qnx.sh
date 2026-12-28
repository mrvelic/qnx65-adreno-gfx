#!/usr/bin/env bash
# Reproducibly cross-compile Khronos dEQP (VK-GL-CTS 3.2.14.0) deqp-gles2 & deqp-gles3
# for QNX 6.5 armle-v7 (MIB2Q / Adreno 320 / Mesa Freedreno shim) and package the HU tarball.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
WORK="${DEQP_WORK_DIR:-$ROOT/build/deqp-qnx}"
IMAGE="${QNX_DOCKER_IMAGE:-qnx65-armv7-toolchain:latest}"
MESA_INCLUDE="${QFD_MESA_SRC:-$ROOT/build/mesa-freedreno-src}/include"
MESA_LIBS="${QFD_MESA_ARTIFACTS:-$ROOT/dist/mesa-freedreno}"

[[ -d "$MESA_INCLUDE/EGL" ]] || { echo "ERROR: missing $MESA_INCLUDE/EGL (run 'make mesa' first)" >&2; exit 1; }
[[ -f "$MESA_LIBS/libEGL.so.1" ]] || { echo "ERROR: missing $MESA_LIBS/libEGL.so.1 (run 'make mesa' first)" >&2; exit 1; }

mkdir -p "$WORK/toolchains"
cp "$HERE/qnx-armv7-mib2q.cmake" "$WORK/toolchains/qnx-armv7-mib2q.cmake"

# 1. Fetch pinned VK-GL-CTS 3.2.14.0 source via fetch-cts.sh and apply QNX GLES-only patch
CTS_DIR="$WORK/cts"
"$HERE/fetch-cts.sh" "$CTS_DIR"
PATCH="$HERE/vk-gl-cts-3.2.14.0-qnx-gles-only.patch"
if git -C "$CTS_DIR" apply --reverse --check "$PATCH" >/dev/null 2>&1; then
   echo ">> QNX GLES-only patch already applied in $CTS_DIR"
elif git -C "$CTS_DIR" diff --quiet; then
   echo ">> applying QNX GLES-only patch to $CTS_DIR..."
   git -C "$CTS_DIR" apply "$PATCH"
else
   echo "ERROR: $CTS_DIR has unexpected local modifications; inspect or remove $CTS_DIR" >&2
   exit 1
fi
mkdir -p "$CTS_DIR/targets/qnx-mib2q"
cp "$HERE/targets/qnx-mib2q/"* "$CTS_DIR/targets/qnx-mib2q/"

# 2. Cross-build pinned zlib + libpng (CMake ExternalProject, SHA-256 verified)
#    and configure/build/strip deqp-gles2 & deqp-gles3 in one container invocation
#    using the container's native CMake (>= 3.31) + Ninja.
docker run --rm --platform=linux/amd64 --user "$(id -u):$(id -g)" -e HOME=/tmp \
   -v "$WORK:/work" \
   -v "$HERE/deps:/deqp-deps:ro" \
   -v "$MESA_INCLUDE:/mesa-include:ro" \
   -v "$MESA_LIBS:/mesa-libs:ro" \
   "$IMAGE" bash -euo pipefail -c '
export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH

if [[ ! -f /work/stage/lib/libpng16.so.16 && ! -f /work/stage/lib/libpng18.so.18 ]]; then
   echo ">> building pinned zlib + libpng via CMake ExternalProject..."
   cmake -S /deqp-deps -B /work/deps-build -G Ninja \
      -DDEQP_STAGE_DIR=/work/stage \
      -DDEQP_DOWNLOAD_DIR=/work/downloads
   cmake --build /work/deps-build -j"$(nproc)"
fi

if [[ ! -f /work/build/build.ninja ]]; then
   cmake -S /work/cts -B /work/build -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=/work/toolchains/qnx-armv7-mib2q.cmake \
      -DCMAKE_BUILD_TYPE=MinSizeRel \
      -DDEQP_TARGET=qnx-mib2q \
      -DDE_OS=DE_OS_QNX -DDE_CPU=DE_CPU_ARM \
      -DCMAKE_PREFIX_PATH=/work/stage
fi

cmake --build /work/build --target deqp-gles2 deqp-gles3 -j"$(nproc)"
cp /work/build/modules/gles2/deqp-gles2 /work/deqp-gles2-stripped
cp /work/build/modules/gles3/deqp-gles3 /work/deqp-gles3-stripped
/opt/qnx650/host/linux/x86/usr/bin/ntoarmv7-strip \
   /work/deqp-gles2-stripped /work/deqp-gles3-stripped
'

# 3. Package deployable HU tarball
"$HERE/package-deqp-qnx.sh" "$WORK"
