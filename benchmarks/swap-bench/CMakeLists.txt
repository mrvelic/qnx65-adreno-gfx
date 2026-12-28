if(NOT EXISTS "${QFD_MESA_ARTIFACTS}/libEGL.so" OR NOT EXISTS "${QFD_MESA_ARTIFACTS}/libGLESv2.so")
  message(STATUS "Skipping swap-bench (build Mesa first to populate ${QFD_MESA_ARTIFACTS})")
  return()
endif()

add_executable(qnx_swap_bench qnx_swap_bench.c)
target_compile_options(qnx_swap_bench PRIVATE
  -std=gnu99 -O2 -g -fno-omit-frame-pointer
  -march=armv7-a -mtune=cortex-a15 -mfloat-abi=softfp -mfpu=neon-vfpv4
  -Wall -Wextra -Wshadow -Wformat=2
)
target_link_directories(qnx_swap_bench PRIVATE "${QFD_MESA_ARTIFACTS}")
target_link_options(qnx_swap_bench PRIVATE -Wl,--as-needed)
target_link_libraries(qnx_swap_bench PRIVATE EGL GLESv2 m)
set_property(TARGET qnx_swap_bench APPEND PROPERTY LINK_DEPENDS
  "${QFD_MESA_ARTIFACTS}/libEGL.so.1"
  "${QFD_MESA_ARTIFACTS}/libGLESv2.so.1"
)

qnx_stage_artifact(
  TARGET qnx_swap_bench
  OUTPUT "${QFD_BENCH_OUT}/qnx_swap_bench"
  SYMBOLS "${CMAKE_SOURCE_DIR}/build/swap-bench/qnx_swap_bench"
  STRIP
  GROUP swap-bench
)
