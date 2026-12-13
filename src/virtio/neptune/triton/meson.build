# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT

triton_src = files(
  'triton.c',
  'winsys/tritonAdapter.c',
  'winsys/tritonAdapter12.c',
  'translate/tritonFormat12.c',
  'translate/tritonCaps12.c',
  'translate/tritonFeatures12.c',
  'translate/tritonDescriptor12.c',
  'winsys/tritonResourceKm12.c',
  'translate/tritonResourceDesc12.c',
  'translate/tritonResourceLayout12.c',
  'winsys/tritonQueueKm12.c',
  'translate/tritonList12.c',
  'translate/tritonPipeline12.c',
  'workaround/tritonShader12.c',
  'winsys/tritonPresent12.c',
  'winsys/tritonShare12.c',
  'winsys/tritonResourceKm.c',
  'translate/tritonResourceOps.c',
  'translate/tritonView.c',
  'translate/tritonState.c',
  'workaround/tritonWaOm.c',
  'workaround/tritonShader.c',
  'translate/tritonInputLayout.c',
  'workaround/tritonDxbc.cpp',
  'workaround/tritonDxil.c',
  'translate/tritonQuery.c',
  'translate/tritonFormat.c',
  'winsys/tritonDxgi.c',
  'winsys/tritonBlt.c',
  'translate/tritonCaps.c',
  'winsys/tritonPresent.c',
  'winsys/tritonKm.c',
  'tritonNeptune.c',
  'translate/tritonHostCaps.c',
)

# The DDI as the generator of the translation layer knows it: gen/ddi.json,
# extracted from the kit's headers by gen/ddi_extract.py and checked in, so
# that the generator runs where there is no kit.  Where there is one, which
# is wherever this is built, the headers are read again and the build fails
# if they no longer say what the file says (the driver depends on the check).
# The headers are read with the defines the driver is compiled with, and the
# check runs again whenever one of the headers it read changes.
triton_ddi_preprocess = meson.get_compiler('c').cmd_array()
triton_ddi_preprocess += meson.get_compiler('c').get_argument_syntax() == 'msvc' ? ['/nologo', '/E'] : ['-E']
triton_ddi_preprocess += pre_args
triton_ddi_check = custom_target(
  'triton_ddi_check',
  input : ['gen/ddi_extract.py', 'gen/ddi.json'],
  output : 'ddi.check',
  depfile : 'ddi.check.d',
  command : [prog_python, '@INPUT0@', '--check', '@INPUT1@', '--stamp', '@OUTPUT@',
             '--depfile', '@DEPFILE@', '--', triton_ddi_preprocess],
)

# The entry points which only convert their arguments and call the host API,
# with the conversions and the unwrapping of handles they use.
triton_ddi_gen = custom_target(
  'triton_ddi_gen',
  input : ['gen/triton_ddi_gen.py', 'gen/ddi.json'],
  output : ['tritonUnwrap.h', 'tritonConvert.h', 'tritonDdiGen.h', 'tritonDdiGen.c',
            'tritonUnwrap12.h', 'tritonConvert12.h', 'tritonDdiGen12.h', 'tritonDdiGen12.c',
            'triton_ddi_coverage.txt'],
  command : [prog_python, '@INPUT0@', '--ddi', '@INPUT1@', '--outdir', '@OUTDIR@'],
)

# DXBC containers, signatures and shader code are read and written by
# dxbc-spirv (subprojects/dxbc-spirv.wrap).
dep_dxbc_spv_bytecode = dependency('dxbc-spirv-bytecode')

triton_incs = [
  npt_incs,
  inc_winddk,
  include_directories('.', 'include', 'translate', 'workaround', 'winsys'),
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
  [npt_common_src, triton_src, triton_ddi_gen, triton_ddi_check, umd_version_rc,
   files('../npt_entry_d3d11.c', '../npt_entry_dxgi.c',
         '../npt_entry_d3d12.c')],
  include_directories : triton_incs,
  dependencies : [npt_deps, dep_dxbc_spv_bytecode],
  c_args : npt_c_args + ['/guard:cf'],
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
