# Copyright 2026 Turing Software, LLC
# SPDX-License-Identifier: MIT

test(
  'wddm-d3dddi',
  executable(
    'wddm_d3dddi_test',
    files('wddm_d3dddi_test.c'),
    include_directories : [inc_include, inc_util, inc_winddk],
    dependencies : [idep_wddm, idep_mesautil],
  ),
  suite : ['wddm'],
)
