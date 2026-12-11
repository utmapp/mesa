# Copyright 2026 anonymix007
# SPDX-License-Identifier: MIT

if not cc.has_header('d3dkmthk.h', include_directories : inc_winddk)
  subdir_done()
endif

_libmesa_wddm = static_library(
  '_mesa_wddm',
  files('wddm.c'),
  include_directories : [inc_include, inc_util, inc_winddk],
  build_by_default : false,
)

idep_wddm = declare_dependency(
  link_with: _libmesa_wddm,
  include_directories : include_directories('.'),
)
