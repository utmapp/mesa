# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT

# The entry points which only convert their arguments and call the host API,
# with the conversions and the unwrapping of handles they use.  The generator
# reads the DDI from the kit's headers with clang, which this tree is compiled
# with, and runs again whenever one of them changes.
if cc.get_id() not in ['clang', 'clang-cl']
  error('Triton needs clang or clang-cl, not ' + cc.get_id())
endif
triton_ddi_gen = custom_target(
  'triton_ddi_gen',
  input : 'gen/triton_ddi_gen.py',
  output : ['triton_unwrap.h', 'triton_convert.h', 'triton_ddi_gen.h',
            'triton_ddi_gen_translate.c', 'triton_ddi_gen_winsys.c',
            'triton_unwrap12.h', 'triton_convert12.h', 'triton_ddi_gen12.h',
            'triton_ddi_gen12_translate.c', 'triton_ddi_gen12_winsys.c',
            'triton_ddi_coverage.txt'],
  depfile : 'triton_ddi_gen.d',
  depend_files : files('gen/ddi_headers.py'),
  command : [prog_python, '@INPUT@', '--outdir', '@OUTDIR@', '--depfile', '@DEPFILE@',
             '--', cc.cmd_array(), pre_args],
)
