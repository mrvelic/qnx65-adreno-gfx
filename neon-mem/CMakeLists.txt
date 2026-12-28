if(QFD_BUILD_HOST_TESTS)
  set(_neon_so "${QFD_NEON_OUT}/libqnx_neon_mem.so")
  if(EXISTS "${_neon_so}")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    find_program(UV_EXECUTABLE uv)
    set(_have_unicorn FALSE)
    if(Python3_Interpreter_FOUND)
      execute_process(
        COMMAND "${Python3_EXECUTABLE}" -c "import unicorn"
        RESULT_VARIABLE _unicorn_rc
        OUTPUT_QUIET ERROR_QUIET
      )
      if(_unicorn_rc EQUAL 0)
        set(_have_unicorn TRUE)
      endif()
    endif()

    if(_have_unicorn)
      add_test(
        NAME neon_mem_unicorn
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/verify_unicorn.py" "${_neon_so}"
      )
    elseif(UV_EXECUTABLE)
      add_test(
        NAME neon_mem_unicorn
        COMMAND "${UV_EXECUTABLE}" run --with unicorn python3
                "${CMAKE_CURRENT_SOURCE_DIR}/verify_unicorn.py" "${_neon_so}"
      )
    else()
      message(STATUS "Skipping neon_mem_unicorn test (neither python unicorn nor uv available)")
    endif()
  else()
    message(STATUS "Skipping neon_mem_unicorn test (${_neon_so} not built yet)")
  endif()
  return()
endif()

add_library(qnx_neon_mem SHARED qnx_neon_mem.S)
set_target_properties(qnx_neon_mem PROPERTIES
  LINKER_LANGUAGE C
  PREFIX "lib"
  OUTPUT_NAME "qnx_neon_mem"
)
target_compile_options(qnx_neon_mem PRIVATE
  -march=armv7-a -mfloat-abi=softfp -mfpu=neon -fPIC
)
target_link_options(qnx_neon_mem PRIVATE
  -nostdlib -Wl,-z,noexecstack
)

qnx_stage_artifact(
  TARGET qnx_neon_mem
  OUTPUT "${QFD_NEON_OUT}/libqnx_neon_mem.so"
  GROUP neon-mem
)

add_executable(test_neon_mem test_neon_mem.c qnx_neon_mem.S)
target_compile_definitions(test_neon_mem PRIVATE TEST_DIRECT_SYMBOLS)
target_compile_options(test_neon_mem PRIVATE
  $<$<COMPILE_LANGUAGE:C>:-std=c99 -O2 -Wall -Wextra -Werror>
  -march=armv7-a -mfloat-abi=softfp -mfpu=neon
)

qnx_stage_artifact(
  TARGET test_neon_mem
  OUTPUT "${QFD_NEON_OUT}/test_neon_mem"
  GROUP neon-mem
)
