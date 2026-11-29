# Copyright © Microsoft Corporation
# SPDX-License-Identifier: MIT

gallium_wgl_link_args = []
gallium_wgl_c_args = []
if cc.get_argument_syntax() == 'msvc'
  # Strict-CFG processes refuse to load images without Control Flow Guard,
  # and an OpenGL ICD is loaded into whatever process uses OpenGL. This marks
  # the image as CFG-aware so such processes can load it, as the Venus ICD
  # does; the static libraries linked into it are not instrumented, which
  # keeps the per-call dispatch of immediate-mode GL free of CFG checks.
  gallium_wgl_c_args += '/guard:cf'
  gallium_wgl_link_args += '/GUARD:CF'
endif

wgl_def = custom_target(
  'gallium_wgl.def',
  input: 'gallium_wgl.def.in',
  output : 'gallium_wgl.def',
  command : gen_vs_module_defs_normal_command,
)

gallium_wgl_name = get_option('gallium-wgl-dll-name')
libgallium_wgl = shared_library(
  gallium_wgl_name,
  ['wgl.c'],
  c_args : gallium_wgl_c_args,
  vs_module_defs : wgl_def,
  include_directories : [
    inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_wgl, inc_gallium_winsys, inc_gallium_winsys_sw, inc_gallium_drivers,
  ],
  link_whole : [libwgl],
  link_with : [
    libgallium, libglsl, libmesa, libwsgdi, libglapi_bridge, libglapi, libgalliumvl_stub,
  ],
  dependencies : [
    dep_ws2_32, idep_nir, idep_mesautil, driver_swrast,
    driver_d3d12, driver_zink, winsys_d3d12_wgl
  ],
  link_args : gallium_wgl_link_args,
  name_prefix : '',
  install : true,
)
libgallium_wgl_build_dir = meson.current_build_dir()

shared_glapi_lib = libgallium_wgl
