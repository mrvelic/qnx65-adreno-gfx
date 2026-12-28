# Superbuild for pinned, SHA-256-verified QNX 6.5 ARMv7 dependencies required
# by Khronos dEQP (zlib + libpng). Runs inside qnx65-armv7-toolchain:latest
# using CMake >= 3.22 + Ninja (no host git clone required).
cmake_minimum_required(VERSION 3.22)
project(deqp-qnx-deps LANGUAGES NONE)

include(ExternalProject)

set(DEQP_STAGE_DIR "/work/stage" CACHE PATH "Staging install prefix for dEQP deps")
set(DEQP_DOWNLOAD_DIR "/work/downloads" CACHE PATH "Cache directory for downloaded tarballs")
set(DEQP_TOOLCHAIN_FILE "/opt/qnx-cross/qnx-armv7.cmake" CACHE FILEPATH "QNX ARMv7 CMake toolchain file")

set(_dep_cflags "-march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=softfp -Os -ffunction-sections -fdata-sections")

ExternalProject_Add(zlib
  URL "https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz"
  URL_HASH "SHA256=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
  DOWNLOAD_DIR "${DEQP_DOWNLOAD_DIR}"
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  CMAKE_GENERATOR "Ninja"
  CMAKE_ARGS
    -DCMAKE_TOOLCHAIN_FILE=${DEQP_TOOLCHAIN_FILE}
    -DCMAKE_BUILD_TYPE=MinSizeRel
    -DCMAKE_C_FLAGS=${_dep_cflags}
    -DCMAKE_INSTALL_PREFIX=${DEQP_STAGE_DIR}
    -DZLIB_BUILD_EXAMPLES=OFF
)

ExternalProject_Add(libpng
  DEPENDS zlib
  URL "https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.59.tar.gz"
  URL_HASH "SHA256=2540302a1844ad2b2b501977abecfa850f265f97b78f065a712ab4074a89f5b5"
  DOWNLOAD_DIR "${DEQP_DOWNLOAD_DIR}"
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  CMAKE_GENERATOR "Ninja"
  CMAKE_ARGS
    -DCMAKE_TOOLCHAIN_FILE=${DEQP_TOOLCHAIN_FILE}
    -DCMAKE_BUILD_TYPE=MinSizeRel
    -DCMAKE_C_FLAGS=${_dep_cflags}
    -DCMAKE_INSTALL_PREFIX=${DEQP_STAGE_DIR}
    -DCMAKE_PREFIX_PATH=${DEQP_STAGE_DIR}
    -DCMAKE_FIND_ROOT_PATH=${DEQP_STAGE_DIR}
    -DPNG_TESTS=OFF
    -DPNG_TOOLS=OFF
    -DZLIB_ROOT=${DEQP_STAGE_DIR}
    -DZLIB_INCLUDE_DIR=${DEQP_STAGE_DIR}/include
    -DZLIB_LIBRARY=${DEQP_STAGE_DIR}/lib/libz.a
)
