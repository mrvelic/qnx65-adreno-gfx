cmake_minimum_required(VERSION 3.22)

project(qnx65-adreno-gfx LANGUAGES C ASM)

option(QFD_BUILD_HOST_TESTS "Build native Linux host regression tests (CTest)" OFF)

set(QFD_ANDROID_V127_DIR "${CMAKE_SOURCE_DIR}/build/adreno-v127-blobs"
    CACHE PATH "Directory containing the 4 Android Adreno 320 V@127.0 .so blobs")
set(QFD_MESA_ARTIFACTS "${CMAKE_SOURCE_DIR}/dist/mesa-freedreno"
    CACHE PATH "Directory containing built Mesa Freedreno libEGL/libGLESv2")
set(QFD_MESA_SRC "${CMAKE_SOURCE_DIR}/build/mesa-freedreno-src"
    CACHE PATH "Checked-out Mesa source tree (for EGL/GLES3 headers)")
set(QFD_SHIM_OUT "${CMAKE_SOURCE_DIR}/dist/adreno-v127-shim"
    CACHE PATH "Output directory for Android V@127.0 shim artifacts")
set(QFD_NEON_OUT "${CMAKE_SOURCE_DIR}/dist/neon-mem"
    CACHE PATH "Output directory for standalone NEON memcpy/memset artifacts")
set(QFD_BENCH_OUT "${CMAKE_SOURCE_DIR}/dist/benchmarks"
    CACHE PATH "Output directory for QNX benchmark binaries")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
include(qnx-adreno-helpers)

if(QFD_BUILD_HOST_TESTS)
  enable_testing()
  add_subdirectory(mesa-freedreno)
  add_subdirectory(adreno-v127-shim)
  add_subdirectory(neon-mem)
else()
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "QNX")
    message(FATAL_ERROR
      "Cross-build requires QNX toolchain (use --preset qnx-armv7) "
      "or enable -DQFD_BUILD_HOST_TESTS=ON (use --preset host-test).")
  endif()

  add_custom_target(probes)

  add_subdirectory(gsl-abi)
  add_subdirectory(neon-mem)
  add_subdirectory(mesa-freedreno)
  add_subdirectory(adreno-v127-shim)
  add_subdirectory(benchmarks/swap-bench)
endif()
