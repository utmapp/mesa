# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT

# The driver in its three layers (translate/, workaround/, winsys/) and what
# joins them to the Neptune client.
triton_translate_src = files(
  'translate/tritonFormat12.c',
  'translate/tritonCaps12.c',
  'translate/tritonFeatures12.c',
  'translate/tritonDescriptor12.c',
  'translate/tritonResourceDesc12.c',
  'translate/tritonResourceLayout12.c',
  'translate/tritonList12.c',
  'translate/tritonPipeline12.c',
  'translate/tritonResourceOps.c',
  'translate/tritonError.c',
  'translate/tritonView.c',
  'translate/tritonState.c',
  'translate/tritonInputLayout.c',
  'translate/tritonQuery.c',
  'translate/tritonFormat.c',
  'translate/tritonCaps.c',
  'translate/tritonHostCaps.c',
  'translate/tritonShader.c',
  'translate/tritonShader12.c',
  'translate/tritonBlt.c',
  'translate/tritonDxbc.cpp',
  'translate/tritonDxil.c',
)

triton_workaround_src = files(
  'workaround/tritonWaShader12.c',
  'workaround/tritonWaOm.c',
  'workaround/tritonWaShader.c',
  'workaround/tritonWaRegistry.c',
  'workaround/tritonWaCaps.c',
)

triton_winsys_src = files(
  'winsys/tritonAdapter.c',
  'winsys/tritonAdapterInfo.c',
  'winsys/tritonAdapter12.c',
  'winsys/tritonResourceKm12.c',
  'winsys/tritonQueueKm12.c',
  'winsys/tritonPresent12.c',
  'winsys/tritonShare12.c',
  'winsys/tritonResourceKm.c',
  'winsys/tritonResourceNpt.c',
  'winsys/tritonDxgi.c',
  'winsys/tritonBltExt.c',
  'winsys/tritonHostCapsList.c',
  'winsys/tritonLog.c',
  'winsys/tritonPresent.c',
  'winsys/tritonSubmit.c',
  'winsys/tritonKm.c',
)

triton_src = files(
  'triton.c',
  'tritonNeptune.c',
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
  output : ['tritonUnwrap.h', 'tritonConvert.h', 'tritonDdiGen.h',
            'tritonDdiGen_translate.c', 'tritonDdiGen_workaround.c', 'tritonDdiGen_winsys.c',
            'tritonUnwrap12.h', 'tritonConvert12.h', 'tritonDdiGen12.h',
            'tritonDdiGen12_translate.c', 'tritonDdiGen12_workaround.c',
            'tritonDdiGen12_winsys.c', 'triton_ddi_coverage.txt'],
  command : [prog_python, '@INPUT0@', '--ddi', '@INPUT1@', '--outdir', '@OUTDIR@'],
)

# DXBC containers, signatures and shader code are read and written by
# dxbc-spirv (subprojects/dxbc-spirv.wrap).
dep_dxbc_spv_bytecode = dependency('dxbc-spirv-bytecode')

# The translation and the workaround code are built with what they may
# include and nothing else: the kit's headers, include/ and each other.  The
# Neptune client's headers, the kernel-call library and winsys/ are not on their
# path, and the winsys headers refuse TRITON_LAYER_NO_WINSYS.
triton_layer_incs = [
  inc_winddk,
  include_directories('include', 'translate', 'workaround'),
]
triton_layer_args = ['-DTRITON_LAYER_NO_WINSYS', '/guard:cf']

# custom_target outputs by position: see triton_ddi_gen above.
triton_gen_headers = [triton_ddi_gen[0], triton_ddi_gen[1], triton_ddi_gen[2],
                      triton_ddi_gen[6], triton_ddi_gen[7], triton_ddi_gen[8]]

libtriton_translate = static_library(
  'triton_translate',
  [triton_translate_src, triton_gen_headers, triton_ddi_gen[3], triton_ddi_gen[9]],
  include_directories : triton_layer_incs,
  dependencies : dep_dxbc_spv_bytecode,
  c_args : triton_layer_args,
  cpp_args : triton_layer_args,
)

libtriton_workaround = static_library(
  'triton_workaround',
  [triton_workaround_src, triton_gen_headers, triton_ddi_gen[4], triton_ddi_gen[10]],
  include_directories : triton_layer_incs,
  dependencies : dep_dxbc_spv_bytecode,
  c_args : triton_layer_args,
  cpp_args : triton_layer_args,
)

triton_incs = [
  npt_incs,
  inc_winddk,
  include_directories('include', 'translate', 'workaround', 'winsys'),
  include_directories('..'),
]

libtriton_winsys = static_library(
  'triton_winsys',
  [triton_winsys_src, triton_gen_headers, triton_ddi_gen[5], triton_ddi_gen[11]],
  include_directories : triton_incs,
  dependencies : [npt_deps, dep_dxbc_spv_bytecode],
  c_args : npt_c_args + ['/guard:cf'],
)

if with_tests
  # The shader code by itself: the tests link the translation and the
  # workaround libraries and nothing else of the driver, say what the back
  # end asks to be worked around themselves (struct triton_wa_config), and
  # are the winsys of what they link (triton_log_raw).
  #
  # d3dcompiler_47.dll, loaded at run time, is the reference: its
  # containers check the digest, and its signature parts, fed back with its
  # own token stream, check the containers built here part for part.
  test(
    'triton-dxbc',
    executable(
      'triton_dxbc_test',
      files('translate/tests/tritonDxbcTest.c'),
      include_directories : triton_layer_incs,
      c_args : triton_layer_args,
      link_with : [libtriton_translate, libtriton_workaround],
      dependencies : dep_dxbc_spv_bytecode,
      # Each C file which includes the SDK's d3d10umddi.h defines its
      # constants, as the driver's link takes (neptune_umd below).
      link_args : ['/FORCE:MULTIPLE', '/IGNORE:4006'],
    ),
    suite : ['neptune'],
  )
  # The DXIL input signature reader against DXC's reflection and the
  # containers' ISG1 parts; loads dxcompiler.dll (beside the test or on
  # PATH), dxilconv.dll and d3dcompiler_47.dll at run time.
  test(
    'triton-dxil',
    executable(
      'triton_dxil_test',
      files('translate/tests/tritonDxilTest.cpp'),
      include_directories : triton_layer_incs,
      cpp_args : triton_layer_args,
      link_with : [libtriton_translate, libtriton_workaround],
      dependencies : dep_dxbc_spv_bytecode,
      link_args : ['ole32.lib', '/FORCE:MULTIPLE', '/IGNORE:4006'],
    ),
    suite : ['neptune'],
  )
  # The two libraries linked whole against a winsys of their seams alone
  # (gen/check_symbols.py SEAMS): an object of either which needed more of
  # the driver would not link.  It also asks them what a winsys would: the
  # caps with and without the Neptune hosts' workaround keys, a family's
  # multisample answers, a create's description and an open's fields, a
  # blit to a destination which is no render target.
  test(
    'triton-stub-winsys',
    executable(
      'triton_stub_winsys',
      [files('translate/tests/tritonStubWinsys.c'), triton_gen_headers],
      include_directories : triton_layer_incs,
      c_args : triton_layer_args,
      link_whole : [libtriton_translate, libtriton_workaround],
      dependencies : dep_dxbc_spv_bytecode,
      link_args : ['dxguid.lib', '/FORCE:MULTIPLE', '/IGNORE:4006'],
    ),
    suite : ['neptune'],
  )
endif

# What the two upper layers include, followed from their sources and their
# generated ones: fails on a header of the kernel side or of the Neptune
# client, or on a name of Neptune in their code.
test(
  'triton-layers',
  prog_python,
  args : [files('gen/check_layers.py'), meson.current_source_dir(),
          triton_ddi_gen[3], triton_ddi_gen[4], triton_ddi_gen[9], triton_ddi_gen[10]],
  depends : triton_ddi_gen,
  suite : ['neptune'],
)

# The same of what they link: the two libraries leave no symbol of the
# Neptune client unresolved, and of Triton's only the seams a winsys
# supplies (gen/check_symbols.py SEAMS), so that another winsys can link
# them as they are.
prog_dumpbin = find_program('dumpbin', required : false)
if prog_dumpbin.found()
  test(
    'triton-generic',
    prog_python,
    args : [files('gen/check_symbols.py'), prog_dumpbin.full_path(),
            libtriton_translate, libtriton_workaround],
    suite : ['neptune'],
  )
endif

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
  # The client without what makes it a DXGI implementation: the runtime
  # above the driver is that.
  [npt_core_src, triton_src, triton_gen_headers, triton_ddi_check, umd_version_rc,
   files('../npt_entry_d3d11.c', '../npt_entry_d3d12.c')],
  include_directories : triton_incs,
  dependencies : [npt_deps, dep_dxbc_spv_bytecode],
  c_args : npt_c_args + ['/guard:cf', '-DNPT_CLIENT_NO_DXGI'],
  cpp_args : ['/guard:cf'],
  # Whole: the three refer to each other, and the runtime reaches the entry
  # points through tables only.
  link_whole : [libtriton_winsys, libtriton_translate, libtriton_workaround],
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
