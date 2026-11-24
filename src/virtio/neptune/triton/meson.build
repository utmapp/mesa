# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT

triton_src = files(
  'triton.c',
  'tritonDDI.c',
  'tritonDDI12.c',
  'tritonDescriptor12.c',
  'tritonResource12.c',
  'tritonQueue12.c',
  'tritonList12.c',
  'tritonPipeline12.c',
  'tritonPresent12.c',
  'tritonShare12.c',
  'tritonResource.c',
  'tritonView.c',
  'tritonState.c',
  'tritonShader.c',
  'tritonDxbc.cpp',
  'tritonDxil.c',
  'tritonQuery.c',
  'tritonDxgi.c',
  'tritonPresent.c',
  'tritonKm.c',
  'tritonSharedBridge.c',
  'tritonHostCaps.c',
)

# The entry points which only convert their arguments and call the host API,
# with the conversions and the unwrapping of handles they use.
triton_ddi_gen = custom_target(
  'triton_ddi_gen',
  input : 'gen/triton_ddi_gen.py',
  output : ['tritonUnwrap.h', 'tritonConvert.h', 'tritonDdiGen.h', 'tritonDdiGen.c',
            'tritonUnwrap12.h', 'tritonConvert12.h', 'tritonDdiGen12.h', 'tritonDdiGen12.c'],
  command : [prog_python, '@INPUT@', '--outdir', '@OUTDIR@'],
)

# DXBC containers, signatures and shader code are read and written by
# dxbc-spirv (subprojects/dxbc-spirv.wrap).
dep_dxbc_spv_bytecode = dependency('dxbc-spirv-bytecode')

triton_incs = [
  npt_incs,
  inc_winddk,
  include_directories('.'),
  include_directories('..'),
]

umd_version = get_option('npt_umd_version')
if umd_version.split('.').length() != 4
  error('npt_umd_version must be four dot-separated numbers, got "@0@"'.format(umd_version))
endif
umd_version_rc = import('windows').compile_resources(
  files('neptune_umd.rc'),
  args : ['/dVER=' + umd_version,
          '/dVER_COMMA=' + ','.join(umd_version.split('.')),
          '/dVER_GIT_SHA1_H'],
  include_directories : inc_src,
  depends : sha1_h,
)

libneptune_umd = shared_library(
  'neptune_umd',
  [npt_common_src, triton_src, triton_ddi_gen, umd_version_rc,
   files('../npt_entry_d3d11.c', '../npt_entry_dxgi.c',
         '../npt_entry_d3d12.c')],
  include_directories : triton_incs,
  dependencies : [npt_deps, dep_dxbc_spv_bytecode],
  # The imported translation declares its entry points in the files which
  # fill the DDI tables (tritonDDI.c, tritonDDI12.c), not in headers.
  c_args : npt_c_args + ['/guard:cf'] +
           cc.get_supported_arguments('-Wno-missing-prototypes'),
  cpp_args : ['/guard:cf'],
  # d3d10umddi.h redeclares many D3D10_* numeric constants as file-scope
  # `const UINT` variables on top of the #define forms in d3d10.h.  In C
  # those have external linkage, so every TU that includes the umddi
  # header emits an identical symbol and the linker raises LNK2005.
  # Both definitions agree, so picking the first instance is safe.
  # dxguid.lib provides the IID_ID3D11Device*/IID_ID3D11DeviceContext* GUIDs.
  link_args : ['/FORCE:MULTIPLE', '/IGNORE:4006', 'dxguid.lib',
               '/GUARD:CF'],
  vs_module_defs : 'neptune_umd.def',
  name_prefix : '',
  gnu_symbol_visibility : 'hidden',
  install : true,
)
