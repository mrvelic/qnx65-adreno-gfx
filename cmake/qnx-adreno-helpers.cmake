# Shared staging helpers for QNX 6.5 ARMv7 build outputs.
#
# qnx_stage_artifact(
#   TARGET <cmake-target>
#   OUTPUT <staged-file>
#   [SYMBOLS <unstripped-copy>]
#   [STRIP]
#   [SYMLINK <relative-link-name-in-output-dir>]
#   [GROUP <umbrella-custom-target>]
# )
#
# Uses add_custom_command(OUTPUT ...) rather than POST_BUILD so Ninja tracks
# staged files in dist/ and build/ directly: deleting dist/ re-stages without
# relinking, and up-to-date artifacts trigger zero work.

function(qnx_stage_artifact)
  set(options STRIP)
  set(oneValueArgs TARGET OUTPUT SYMBOLS SYMLINK GROUP)
  cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "" ${ARGN})

  if(NOT ARG_TARGET OR NOT ARG_OUTPUT)
    message(FATAL_ERROR "qnx_stage_artifact requires TARGET and OUTPUT")
  endif()

  get_filename_component(_out_dir "${ARG_OUTPUT}" DIRECTORY)
  get_filename_component(_out_name "${ARG_OUTPUT}" NAME)

  set(_outputs "${ARG_OUTPUT}")
  set(_cmds
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_out_dir}"
  )

  if(ARG_SYMBOLS)
    get_filename_component(_sym_dir "${ARG_SYMBOLS}" DIRECTORY)
    list(APPEND _outputs "${ARG_SYMBOLS}")
    list(APPEND _cmds
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_sym_dir}"
      COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:${ARG_TARGET}>" "${ARG_SYMBOLS}"
    )
  endif()

  list(APPEND _cmds
    COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:${ARG_TARGET}>" "${ARG_OUTPUT}"
  )

  if(ARG_STRIP)
    if(NOT CMAKE_STRIP)
      message(FATAL_ERROR "qnx_stage_artifact(STRIP) requires CMAKE_STRIP")
    endif()
    list(APPEND _cmds
      COMMAND "${CMAKE_STRIP}" "${ARG_OUTPUT}"
    )
  endif()

  if(ARG_SYMLINK)
    set(_link_path "${_out_dir}/${ARG_SYMLINK}")
    list(APPEND _outputs "${_link_path}")
    list(APPEND _cmds
      COMMAND "${CMAKE_COMMAND}" -E create_symlink "${_out_name}" "${_link_path}"
    )
  endif()

  add_custom_command(
    OUTPUT ${_outputs}
    DEPENDS "${ARG_TARGET}"
    ${_cmds}
    COMMENT "Staging ${_out_name}"
    VERBATIM
  )

  set(_stage_tgt "${ARG_TARGET}_stage")
  add_custom_target("${_stage_tgt}" ALL DEPENDS ${_outputs})

  if(ARG_GROUP)
    if(NOT TARGET "${ARG_GROUP}")
      add_custom_target("${ARG_GROUP}")
    endif()
    add_dependencies("${ARG_GROUP}" "${_stage_tgt}")
  endif()
endfunction()
