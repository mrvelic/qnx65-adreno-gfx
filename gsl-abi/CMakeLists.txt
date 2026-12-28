add_executable(qnx_gsl_probe qnx_gsl_probe.c)
target_include_directories(qnx_gsl_probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(qnx_gsl_probe PRIVATE
  -std=c11 -O2 -g -fno-omit-frame-pointer
  -Wall -Wextra -Wshadow -Wformat=2
)

qnx_stage_artifact(
  TARGET qnx_gsl_probe
  OUTPUT "${CMAKE_SOURCE_DIR}/build/gsl-abi/qnx_gsl_probe"
  SYMBOLS "${CMAKE_SOURCE_DIR}/build/gsl-abi/qnx_gsl_probe.symbols"
  STRIP
  GROUP gsl-abi
)

add_dependencies(probes gsl-abi)
