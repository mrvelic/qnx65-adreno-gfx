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
CMAKE_VER="3.28.6"
CMAKE_DIR="$WORK/cmake-${CMAKE_VER}-linux-x86_64"
CTS_TAG="opengl-es-cts-3.2.14.0"

[[ -d "$MESA_INCLUDE/EGL" ]] || { echo "ERROR: missing $MESA_INCLUDE/EGL (run build-mesa-qnx.sh first)" >&2; exit 1; }
[[ -f "$MESA_LIBS/libEGL.so.1" ]] || { echo "ERROR: missing $MESA_LIBS/libEGL.so.1 (run build-mesa-qnx.sh first)" >&2; exit 1; }

mkdir -p "$WORK/deps-src" "$WORK/toolchains"
cp "$HERE/qnx-armv7-mib2q.cmake" "$WORK/toolchains/qnx-armv7-mib2q.cmake"

# 1. CMake >= 3.20 (toolchain container ships 3.18)
if [[ ! -x "$CMAKE_DIR/bin/cmake" ]]; then
   echo ">> fetching CMake $CMAKE_VER..."
   curl -fsSL "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VER}/cmake-${CMAKE_VER}-linux-x86_64.tar.gz" \
      -o "$WORK/cmake-${CMAKE_VER}-linux-x86_64.tar.gz"
   tar -C "$WORK" -xzf "$WORK/cmake-${CMAKE_VER}-linux-x86_64.tar.gz"
fi

# 2. Cross-build zlib + libpng into $WORK/stage
if [[ ! -f "$WORK/stage/lib/libpng18.so.18" && ! -f "$WORK/stage/lib/libpng16.so.16" ]]; then
   [[ -d "$WORK/deps-src/zlib" ]] || git clone --depth 1 https://github.com/madler/zlib.git "$WORK/deps-src/zlib"
   [[ -d "$WORK/deps-src/libpng" ]] || git clone --depth 1 https://github.com/pnggroup/libpng.git "$WORK/deps-src/libpng"

   docker run --rm --platform=linux/amd64 --user "$(id -u):$(id -g)" -e HOME=/tmp \
      -v "$WORK:/work" "$IMAGE" bash -euo pipefail -c "
export PATH=/opt/qnx650/host/linux/x86/usr/bin:\$PATH
CM=/work/cmake-${CMAKE_VER}-linux-x86_64/bin/cmake
TC=/opt/qnx-cross/qnx-armv7.cmake
STAGE=/work/stage
FLAGS='-march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=softfp -Os -ffunction-sections -fdata-sections'
build_dep() {
   local src=\$1 name=\$2
   rm -rf /work/bb-\$name
   \$CM -S \$src -B /work/bb-\$name -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=\$TC \
      -DCMAKE_BUILD_TYPE=MinSizeRel \
      -DCMAKE_C_FLAGS=\"\$FLAGS\" \
      -DCMAKE_INSTALL_PREFIX=\$STAGE \
      -DCMAKE_PREFIX_PATH=\$STAGE \
      -DCMAKE_FIND_ROOT_PATH=\"\$STAGE\" \
      -DZLIB_BUILD_EXAMPLES=OFF -DPNG_TESTS=OFF -DPNG_TOOLS=OFF \
      -DZLIB_ROOT=\$STAGE -DZLIB_INCLUDE_DIR=\$STAGE/include -DZLIB_LIBRARY=\$STAGE/lib/libz.a
   \$CM --build /work/bb-\$name -j\"\$(nproc)\"
   \$CM --install /work/bb-\$name
}
build_dep /work/deps-src/zlib zlib
build_dep /work/deps-src/libpng libpng
"
fi

# 3. Stage VK-GL-CTS 3.2.14.0 from the third_party/vk-gl-cts submodule into $WORK/cts
#    (keeps the submodule tree completely clean while applying the QNX GLES-only patch)
SUBMOD="$ROOT/third_party/vk-gl-cts"
if [[ ! -f "$SUBMOD/CMakeLists.txt" ]]; then
   echo ">> initializing shallow submodule third_party/vk-gl-cts..."
   git -C "$ROOT" submodule update --init --depth 1 third_party/vk-gl-cts
fi
if [[ ! -d "$WORK/cts" ]]; then
   echo ">> staging VK-GL-CTS $CTS_TAG into $WORK/cts and applying patch..."
   mkdir -p "$WORK/cts"
   tar -C "$SUBMOD" --exclude=.git -cf - . | tar -C "$WORK/cts" -xf -
   patch -d "$WORK/cts" -p1 < "$HERE/vk-gl-cts-3.2.14.0-qnx-gles-only.patch"
fi
mkdir -p "$WORK/cts/targets/qnx-mib2q"
cp "$HERE/targets/qnx-mib2q/"* "$WORK/cts/targets/qnx-mib2q/"

# 4. Configure, build, and strip deqp-gles2 & deqp-gles3
docker run --rm --platform=linux/amd64 --user "$(id -u):$(id -g)" -e HOME=/tmp \
   -v "$WORK:/work" \
   -v "$MESA_INCLUDE:/mesa-include:ro" \
   -v "$MESA_LIBS:/mesa-libs:ro" \
   "$IMAGE" bash -euo pipefail -c "
export PATH=\$QNX_HOST/usr/bin:\$PATH
/work/cmake-${CMAKE_VER}-linux-x86_64/bin/cmake -S /work/cts -B /work/build -G Ninja \
   -DCMAKE_TOOLCHAIN_FILE=/work/toolchains/qnx-armv7-mib2q.cmake \
   -DCMAKE_BUILD_TYPE=MinSizeRel \
   -DDEQP_TARGET=qnx-mib2q \
   -DDE_OS=DE_OS_QNX -DDE_CPU=DE_CPU_ARM \
   -DCMAKE_PREFIX_PATH=/work/stage
/work/cmake-${CMAKE_VER}-linux-x86_64/bin/cmake --build /work/build --target deqp-gles2 deqp-gles3 -j\"\$(nproc)\"
cp /work/build/modules/gles2/deqp-gles2 /work/deqp-gles2-stripped
cp /work/build/modules/gles3/deqp-gles3 /work/deqp-gles3-stripped
/opt/qnx650/host/linux/x86/usr/bin/ntoarmv7-strip /work/deqp-gles2-stripped /work/deqp-gles3-stripped
"

# 5. Package deployable HU tarball
"$HERE/package-deqp-qnx.sh" "$WORK"
