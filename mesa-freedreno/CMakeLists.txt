if(QFD_BUILD_HOST_TESTS)
  find_package(Threads REQUIRED)

  add_executable(qfd_winsys_selftest qfd_winsys.c qfd_winsys_selftest.c)
  target_include_directories(qfd_winsys_selftest PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/gsl-abi"
  )
  target_compile_options(qfd_winsys_selftest PRIVATE
    -std=c11 -O2 -g -UNDEBUG
    -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2
  )
  target_link_libraries(qfd_winsys_selftest PRIVATE Threads::Threads)
  add_test(NAME qfd_winsys_selftest COMMAND qfd_winsys_selftest)

  add_executable(test_tile4x4_host
    test_tile4x4.c
    mesa-overlay/gallium/a3xx/fd3_tile_neon.c
  )
  target_include_directories(test_tile4x4_host PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/mesa-overlay/gallium/a3xx"
  )
  target_compile_options(test_tile4x4_host PRIVATE
    -std=c11 -O2 -g -UNDEBUG -Wall -Wextra
  )
  add_test(NAME test_tile4x4_host COMMAND test_tile4x4_host)

  add_executable(test_egl_host
    test_egl_host.c
    mesa-overlay/gallium/qnx_egl.c
    mesa-overlay/gallium/qnx_egl_screen.c
    mesa-overlay/gallium/qnx_egl_surface.c
    mesa-overlay/gallium/qnx_egl_image.c
    mesa-overlay/gallium/qnx_egl_sync.c
    mesa-overlay/gallium/qnx_egl_context.c
    mesa-overlay/gallium/qnx_egl_stub.c
  )
  target_compile_definitions(test_egl_host PRIVATE
    QFD_HOST_TEST
    _DEFAULT_SOURCE
  )
  target_include_directories(test_egl_host PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/mesa-overlay/gallium"
    "${QFD_MESA_SRC}/include"
  )
  target_compile_options(test_egl_host PRIVATE
    -std=c11 -O2 -g -UNDEBUG
    -Wall -Wextra -Werror
  )
  target_link_libraries(test_egl_host PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  add_test(NAME test_egl_host COMMAND test_egl_host)
  return()
endif()

set(_qfd_cflags
  -std=c11 -O2 -g -fno-omit-frame-pointer
  -Wall -Wextra -Werror -Wshadow -Wconversion -Wformat=2
)
set(_qfd_out "${CMAKE_SOURCE_DIR}/build/mesa-freedreno")

add_library(qfd_winsys STATIC qfd_winsys.c)
set_target_properties(qfd_winsys PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(qfd_winsys PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/gsl-abi"
)
target_compile_options(qfd_winsys PRIVATE ${_qfd_cflags})

qnx_stage_artifact(
  TARGET qfd_winsys
  OUTPUT "${_qfd_out}/libqfd_winsys.a"
  GROUP probes
)

add_library(qfd_drmif_bridge STATIC qfd_drmif_bridge.c)
set_target_properties(qfd_drmif_bridge PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(qfd_drmif_bridge PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(qfd_drmif_bridge PRIVATE ${_qfd_cflags})
target_link_libraries(qfd_drmif_bridge PUBLIC qfd_winsys)

qnx_stage_artifact(
  TARGET qfd_drmif_bridge
  OUTPUT "${_qfd_out}/libqfd_drmif_bridge.a"
  GROUP probes
)

foreach(_probe
  qfd_winsys_selftest
  qfd_info_probe
  qfd_mem_probe
  qfd_context_probe
  qfd_submit_probe
  qfd_memwrite_probe
  qfd_triangle_probe
  qfd_screen_import_probe
)
  add_executable(${_probe} "${_probe}.c")
  target_compile_options(${_probe} PRIVATE ${_qfd_cflags})
  target_link_libraries(${_probe} PRIVATE qfd_winsys)
  qnx_stage_artifact(
    TARGET ${_probe}
    OUTPUT "${_qfd_out}/${_probe}"
    SYMBOLS "${_qfd_out}/${_probe}.symbols"
    STRIP
    GROUP probes
  )
endforeach()

add_executable(qfd_drmif_probe qfd_drmif_probe.c)
target_compile_options(qfd_drmif_probe PRIVATE ${_qfd_cflags})
target_link_libraries(qfd_drmif_probe PRIVATE qfd_drmif_bridge qfd_winsys)
qnx_stage_artifact(
  TARGET qfd_drmif_probe
  OUTPUT "${_qfd_out}/qfd_drmif_probe"
  SYMBOLS "${_qfd_out}/qfd_drmif_probe.symbols"
  STRIP
  GROUP probes
)

add_executable(test_tile4x4
  test_tile4x4.c
  mesa-overlay/gallium/a3xx/fd3_tile_neon.c
)
target_include_directories(test_tile4x4 PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/mesa-overlay/gallium/a3xx"
)
target_compile_options(test_tile4x4 PRIVATE
  -std=c11 -O2 -g -UNDEBUG
  -march=armv7-a -mtune=cortex-a15 -mfloat-abi=softfp -mfpu=neon-vfpv4
  -Wall -Wextra
)
qnx_stage_artifact(
  TARGET test_tile4x4
  OUTPUT "${_qfd_out}/test_tile4x4"
  SYMBOLS "${_qfd_out}/test_tile4x4.symbols"
  STRIP
  GROUP probes
)

if(EXISTS "${QFD_MESA_ARTIFACTS}/libEGL.so"
   AND EXISTS "${QFD_MESA_ARTIFACTS}/libGLESv2.so"
   AND EXISTS "${QFD_MESA_SRC}/include/GLES3/gl3.h")
  foreach(_demo qfd_egl_selftest qfd_mesa_demo)
    add_executable(${_demo} "${_demo}.c")
    target_include_directories(${_demo} PRIVATE "${QFD_MESA_SRC}/include")
    target_compile_options(${_demo} PRIVATE
      -std=c11 -O2 -g -fno-omit-frame-pointer
      -march=armv7-a -mtune=cortex-a15 -mfloat-abi=softfp -mfpu=neon-vfpv4
      -Wall -Wextra
    )
    target_link_directories(${_demo} PRIVATE "${QFD_MESA_ARTIFACTS}")
    target_link_options(${_demo} PRIVATE -Wl,--as-needed)
    target_link_libraries(${_demo} PRIVATE EGL GLESv2 m)
    set_property(TARGET ${_demo} APPEND PROPERTY LINK_DEPENDS
      "${QFD_MESA_ARTIFACTS}/libEGL.so.1"
      "${QFD_MESA_ARTIFACTS}/libGLESv2.so.1"
    )
    qnx_stage_artifact(
      TARGET ${_demo}
      OUTPUT "${_qfd_out}/${_demo}"
      SYMBOLS "${_qfd_out}/${_demo}.symbols"
      STRIP
      GROUP mesa-demos
    )
  endforeach()
else()
  message(STATUS "Skipping mesa-demos (build Mesa first to populate ${QFD_MESA_ARTIFACTS} and ${QFD_MESA_SRC}/include)")
endif()
