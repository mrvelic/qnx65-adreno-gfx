if(QFD_BUILD_HOST_TESTS)
  find_package(Threads REQUIRED)

  add_executable(adreno_shim_host_logic test_host_logic.c)
  target_include_directories(adreno_shim_host_logic PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_options(adreno_shim_host_logic PRIVATE
    -O2 -g -UNDEBUG -Wall -Wextra
    -Wno-unused-function -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast
    -fsanitize=address,undefined -fno-sanitize-recover=all
  )
  target_link_options(adreno_shim_host_logic PRIVATE
    -fsanitize=address,undefined -fno-sanitize-recover=all
  )
  target_link_libraries(adreno_shim_host_logic PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  add_test(NAME adreno_shim_host_logic COMMAND adreno_shim_host_logic)

  if(EXISTS "${QFD_SHIM_OUT}/libGLESv2.so.1" AND EXISTS "${QFD_SHIM_OUT}/libEGL.so.1")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(
      NAME adreno_shim_abi
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_shim_abi.py"
    )
    set_tests_properties(adreno_shim_abi PROPERTIES
      ENVIRONMENT "QFD_SHIM_OUT=${QFD_SHIM_OUT};QFD_ANDROID_V127_DIR=${QFD_ANDROID_V127_DIR}"
    )
  else()
    message(STATUS "Skipping adreno_shim_abi test (${QFD_SHIM_OUT}/libGLESv2.so.1 not built yet)")
  endif()
  return()
endif()

set(_blob_gles "${QFD_ANDROID_V127_DIR}/libGLESv2_adreno.so")
set(_blob_egl "${QFD_ANDROID_V127_DIR}/libEGL_adreno.so")
if(NOT EXISTS "${_blob_gles}" OR NOT EXISTS "${_blob_egl}")
  message(STATUS "Skipping adreno-v127-shim (run 'make fetch-blobs' or set QFD_ANDROID_V127_DIR)")
  return()
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
set(_gen_tramp_s "${_gen_dir}/adreno_trampolines.S")
set(_gen_tramp_h "${_gen_dir}/adreno_trampolines_table.h")
set(_gen_egl_s "${_gen_dir}/libegl_stub.S")

add_custom_command(
  OUTPUT "${_gen_tramp_s}" "${_gen_tramp_h}" "${_gen_egl_s}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/gen_trampolines.py"
          "${QFD_ANDROID_V127_DIR}" "${_gen_dir}"
  DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/gen_trampolines.py"
    "${_blob_gles}"
    "${_blob_egl}"
  COMMENT "Generating Android V@127.0 ARM32 trampolines"
  VERBATIM
)

set(_shim_flags
  -O2 -Wall -Wextra -Wno-stringop-truncation
  -march=armv7-a -mtune=cortex-a15 -mfloat-abi=softfp -mfpu=neon-vfpv4
)

# Shared PIC object libraries compiled once and reused across tests + libGLESv2.so.1
add_library(adreno_neon_mem_obj OBJECT "${CMAKE_SOURCE_DIR}/neon-mem/qnx_neon_mem.S")
set_target_properties(adreno_neon_mem_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(adreno_neon_mem_obj PRIVATE
  memcpy=qnx_neon_memcpy
  memset=qnx_neon_memset
  memmove=qnx_neon_memmove
)
target_compile_options(adreno_neon_mem_obj PRIVATE ${_shim_flags})

add_library(adreno_core_obj OBJECT
  android_elf_loader.c
  bionic_shim.c
  arm_setjmp.S
)
set_target_properties(adreno_core_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(adreno_core_obj PRIVATE ${_shim_flags})

add_library(adreno_gsl_obj OBJECT gsl_shim.c)
set_target_properties(adreno_gsl_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(adreno_gsl_obj PRIVATE ${_shim_flags})

# 1. Phase-0 standalone compiler test
add_executable(phase0_test
  phase0_test.c
  $<TARGET_OBJECTS:adreno_core_obj>
  $<TARGET_OBJECTS:adreno_neon_mem_obj>
)
target_compile_options(phase0_test PRIVATE ${_shim_flags})
target_link_libraries(phase0_test PRIVATE m)
qnx_stage_artifact(
  TARGET phase0_test
  OUTPUT "${QFD_SHIM_OUT}/phase0_test"
  GROUP adreno-shim
)

# 2. Phase-1A standalone Pbuffer real GPU render test
add_executable(phase1a_pbuffer_test
  phase1a_pbuffer_test.c
  $<TARGET_OBJECTS:adreno_core_obj>
  $<TARGET_OBJECTS:adreno_gsl_obj>
  $<TARGET_OBJECTS:adreno_neon_mem_obj>
)
target_compile_options(phase1a_pbuffer_test PRIVATE ${_shim_flags})
target_link_libraries(phase1a_pbuffer_test PRIVATE m)
qnx_stage_artifact(
  TARGET phase1a_pbuffer_test
  OUTPUT "${QFD_SHIM_OUT}/phase1a_pbuffer_test"
  GROUP adreno-shim
)

# 3. Drop-in libGLESv2.so.1 (Android V@127.0 + QNX Screen zero-copy subdriver)
add_library(adreno_glesv2 SHARED
  qnx_eglsub_screen.c
  adreno_wrapper.c
  "${_gen_tramp_s}"
  "${_gen_tramp_h}"
  $<TARGET_OBJECTS:adreno_core_obj>
  $<TARGET_OBJECTS:adreno_gsl_obj>
  $<TARGET_OBJECTS:adreno_neon_mem_obj>
)
set_target_properties(adreno_glesv2 PROPERTIES
  OUTPUT_NAME "GLESv2"
  SOVERSION 1
)
target_include_directories(adreno_glesv2 PRIVATE "${_gen_dir}")
target_compile_options(adreno_glesv2 PRIVATE ${_shim_flags})
target_link_libraries(adreno_glesv2 PRIVATE m)

qnx_stage_artifact(
  TARGET adreno_glesv2
  OUTPUT "${QFD_SHIM_OUT}/libGLESv2.so.1"
  SYMLINK "libGLESv2.so"
  GROUP adreno-shim
)

# 4. Drop-in libEGL.so.1 (forwards all egl* to libGLESv2.so.1)
add_library(adreno_egl SHARED "${_gen_egl_s}")
set_target_properties(adreno_egl PROPERTIES
  LINKER_LANGUAGE C
  OUTPUT_NAME "EGL"
  SOVERSION 1
)
target_compile_options(adreno_egl PRIVATE ${_shim_flags})
target_link_libraries(adreno_egl PRIVATE adreno_glesv2)

qnx_stage_artifact(
  TARGET adreno_egl
  OUTPUT "${QFD_SHIM_OUT}/libEGL.so.1"
  SYMLINK "libEGL.so"
  GROUP adreno-shim
)
