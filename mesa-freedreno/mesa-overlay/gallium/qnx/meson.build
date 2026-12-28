# QNX GSL transport targets for the freedreno A3xx (Adreno 320) Gallium
# driver.  Included from the parent freedreno meson.build via subdir('qnx')
# under `if with_qnx_gsl`, so every variable referenced here (freedreno_includes,
# inc_mesa, libgallium, libmesa, libglapi_bridge, libglapi, driver_freedreno,
# idep_mesautil) is in scope from the parent.
#
# These produce the static-driver front ends shipped to the HU:
#   - qnx-freedreno-screen-probe : headless screen/device probe
#   - qnx-freedreno-gles2-bench  : GLES2 smoke/bench executable
#   - libGLESv2.so.1             : EGL+GLESv2 shared library (qnx_egl_*.c)
#   - libEGL.so.1                : thin EGL stub linking libGLESv2.so.1

# Source files live in the parent freedreno/ directory (installed flat there by
# build-mesa-qnx.sh); subdir('qnx') makes paths resolve relative to qnx/, so
# each source is prefixed with ../.
qnx_freedreno_screen_probe = executable(
  'qnx-freedreno-screen-probe',
  '../qnx_screen_probe.c',
  include_directories : freedreno_includes,
  link_with : [libgallium],
  dependencies : [driver_freedreno, idep_mesautil],
  link_args : ['-Wl,--gc-sections', '-static-libstdc++', '-static-libgcc'],
  build_by_default : false,
  install : false,
)
qnx_neon_mem_lib = static_library(
  'qnx_neon_mem_wrap',
  '../qnx_neon_mem.S',
  '../qnx_mesa_mem.S',
  c_args : ['-Dmemcpy=__qfd_neon_memcpy', '-Dmemset=__qfd_neon_memset', '-Dmemmove=__qfd_neon_memmove'],
  build_by_default : false,
  install : false,
)
qnx_freedreno_gles2_bench = executable(
  'qnx-freedreno-gles2-bench',
  '../qnx_gles2_bench.c',
  include_directories : [freedreno_includes, inc_mesa],
  link_with : [libgallium, libmesa, libglapi_bridge, libglapi, qnx_neon_mem_lib],
  dependencies : [driver_freedreno, idep_mesautil],
  link_args : [
    '-Wl,--gc-sections', '-Wl,--wrap=memcpy', '-Wl,--wrap=memset', '-Wl,--wrap=memmove', '-Wl,--wrap=memcmp',
    '-static-libstdc++', '-static-libgcc',
  ],
  build_by_default : false,
  install : false,
)
qnx_glesv2_map = join_paths(meson.current_source_dir(), 'qnx_glesv2.map')
qnx_freedreno_gles2_so = shared_library(
  'GLESv2',
  '../qnx_egl.c',
  '../qnx_egl_internal.h',
  '../qnx_egl_screen.c',
  '../qnx_egl_surface.c',
  '../qnx_egl_swap.c',
  '../qnx_egl_context.c',
  '../qnx_egl_image.c',
  '../qnx_egl_sync.c',
  '../qnx_egl_stub.c',
  include_directories : [freedreno_includes, inc_mesa],
  link_whole : [libglapi_bridge, qnx_neon_mem_lib],
  link_with : [libgallium, libmesa, libglapi],
  dependencies : [driver_freedreno, idep_mesautil],
  link_depends : files('qnx_glesv2.map'),
  link_args : [
    '-Wl,--gc-sections', '-Wl,-Bsymbolic-functions',
    '-Wl,--wrap=memcpy', '-Wl,--wrap=memset', '-Wl,--wrap=memmove', '-Wl,--wrap=memcmp',
    '-static-libstdc++', '-static-libgcc',
    '-Wl,--exclude-libs,libstdc++.a:libgcc.a:libgcc_eh.a',
    '-Wl,--version-script=' + qnx_glesv2_map,
    '-Wl,-z,nodelete', '-lc',
  ],
  soversion : '1',
  build_by_default : false,
  install : false,
)
qnx_freedreno_egl_so = shared_library(
  'EGL',
  '../qnx_egl_stub.c',
  include_directories : [freedreno_includes],
  c_args : ['-fno-unwind-tables', '-fno-asynchronous-unwind-tables'],
  link_language : 'c',
  link_with : [qnx_freedreno_gles2_so],
  link_args : ['-Wl,--no-as-needed', '-lc'],
  soversion : '1',
  build_by_default : false,
  install : false,
)
