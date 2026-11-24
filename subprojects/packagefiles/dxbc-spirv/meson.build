# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT

# The part of dxbc-spirv which reads and writes DXBC containers, signature
# chunks and shader code.  Its compiler (the IR passes and the SPIR-V
# backend) is not built, and neither is the SPIRV-Headers submodule fetched.

project(
  'dxbc-spirv',
  ['cpp'],
  version : '0.1.0',
  license : 'MIT',
  meson_version : '>= 1.0',
  default_options : ['cpp_std=c++17', 'cpp_eh=none', 'warning_level=0'],
)

dxbc_spv_bytecode_args = []
if meson.get_compiler('cpp').get_argument_syntax() == 'msvc'
  # As the code it is linked into: no exceptions in the C++ library, and
  # control flow guard.
  dxbc_spv_bytecode_args += ['-D_HAS_EXCEPTIONS=0', '/guard:cf']
endif

lib_dxbc_spv_bytecode = static_library(
  'dxbc_spv_bytecode',
  files(
    'dxbc/dxbc_container.cpp',
    'dxbc/dxbc_parser.cpp',
    'dxbc/dxbc_signature.cpp',
    'dxbc/dxbc_types.cpp',
    'ir/ir.cpp',
    'util/util_log.cpp',
    'util/util_md5.cpp',
    'util/util_swizzle.cpp',
  ),
  cpp_args : dxbc_spv_bytecode_args,
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

dxbc_spv_bytecode_dep = declare_dependency(
  include_directories : include_directories('.'),
  link_with : lib_dxbc_spv_bytecode,
)

meson.override_dependency('dxbc-spirv-bytecode', dxbc_spv_bytecode_dep)
