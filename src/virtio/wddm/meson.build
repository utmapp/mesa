# Copyright 2026 Turing Software, LLC
# SPDX-License-Identifier: MIT

libwddm_virtgpu = static_library(
  'wddm_virtgpu',
  files('wddm_virtgpu.c'),
  include_directories : [inc_include, inc_src, inc_winddk],
  dependencies : idep_wddm,
  gnu_symbol_visibility : 'hidden',
)

idep_wddm_virtgpu = declare_dependency(
  link_with : libwddm_virtgpu,
  include_directories : [inc_include, inc_src, inc_winddk],
  dependencies : idep_wddm,
)
