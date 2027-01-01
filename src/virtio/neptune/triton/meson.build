# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT

# The driver in its three layers (translate/, workaround/, winsys/) and what
# joins them to the Neptune client.
triton_translate_src = files(
  'translate/triton_format12.c',
  'translate/triton_caps12.c',
  'translate/triton_features12.c',
  'translate/triton_descriptor12.c',
  'translate/triton_resource_desc12.c',
  'translate/triton_resource_layout12.c',
  'translate/triton_list12.c',
  'translate/triton_pipeline12.c',
  'translate/triton_resource_ops.c',
  'translate/triton_error.c',
  'translate/triton_view.c',
  'translate/triton_state.c',
  'translate/triton_query.c',
  'translate/triton_format.c',
  'translate/triton_caps.c',
  'translate/triton_host_caps.c',
  'translate/triton_shader.c',
  'translate/triton_shader12.c',
  'translate/triton_blt.c',
  'translate/triton_dxgi.c',
  'translate/triton_dxbc.cpp',
  'translate/triton_container.cpp',
  'translate/triton_dxil.c',
)

triton_workaround_src = files(
  'workaround/triton_wa_shader12.c',
  'workaround/triton_wa_draw.c',
  'workaround/triton_wa_passes.cpp',
  'workaround/triton_wa_registry.c',
  'workaround/triton_wa_caps.c',
)

triton_winsys_src = files(
  'winsys/triton_adapter.c',
  'winsys/triton_adapter_info.c',
  'winsys/triton_adapter12.c',
  'winsys/triton_resource_km12.c',
  'winsys/triton_queue_km12.c',
  'winsys/triton_present12.c',
  'winsys/triton_share12.c',
  'winsys/triton_resource_km.c',
  'winsys/triton_resource_npt.c',
  'winsys/triton_blt_ext.c',
  'winsys/triton_host_caps_list.c',
  'winsys/triton_log.c',
  'winsys/triton_present.c',
  'winsys/triton_submit.c',
  'winsys/triton_km.c',
)

triton_src = files(
  'triton.c',
  'triton_neptune.c',
)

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

# DXBC containers, signatures and shader code are read and written by
# dxbc-spirv (subprojects/dxbc-spirv.wrap).
dep_dxbc_spv_bytecode = dependency('dxbc-spirv-bytecode')

# The translation and the workaround code are built with what they may
# include: Mesa's util, the kit's headers, include/ and each other.  The
# Neptune client's headers and winsys/ are not on their path, and the winsys
# headers refuse TRITON_LAYER_NO_WINSYS.  A header of src/virtio would be found
# through src/, which gen/check_layers.py refuses.
triton_layer_incs = [
  inc_include,
  inc_src,
  inc_winddk,
  include_directories('include', 'translate', 'workaround'),
]
triton_layer_args = ['-DTRITON_LAYER_NO_WINSYS', '/guard:cf']

# custom_target outputs by position: see triton_ddi_gen above.
triton_gen_headers = [triton_ddi_gen[0], triton_ddi_gen[1], triton_ddi_gen[2],
                      triton_ddi_gen[5], triton_ddi_gen[6], triton_ddi_gen[7]]

libtriton_translate = static_library(
  'triton_translate',
  [triton_translate_src, triton_gen_headers, triton_ddi_gen[3], triton_ddi_gen[8]],
  include_directories : triton_layer_incs,
  dependencies : [idep_mesautil, dep_dxbc_spv_bytecode],
  c_args : triton_layer_args,
  cpp_args : triton_layer_args,
)

libtriton_workaround = static_library(
  'triton_workaround',
  [triton_workaround_src, triton_gen_headers],
  include_directories : triton_layer_incs,
  dependencies : [idep_mesautil, dep_dxbc_spv_bytecode],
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
  [triton_winsys_src, triton_gen_headers, triton_ddi_gen[4], triton_ddi_gen[9]],
  include_directories : triton_incs,
  dependencies : [npt_deps, dep_dxbc_spv_bytecode],
  c_args : npt_c_args + ['/guard:cf'],
)

if with_tests
  # Link the translation and workaround libraries with test-provided logging
  # and workaround flags. Use d3dcompiler_47.dll as a reference for container
  # digests and for reconstruction from token streams and signatures.
  test(
    'triton-dxbc',
    executable(
      'triton_dxbc_test',
      [files('translate/tests/triton_dxbc_test.c'), triton_gen_headers],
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
      [files('translate/tests/triton_dxil_test.cpp'), triton_gen_headers],
      include_directories : triton_layer_incs,
      cpp_args : triton_layer_args,
      link_with : [libtriton_translate, libtriton_workaround],
      dependencies : dep_dxbc_spv_bytecode,
      link_args : ['ole32.lib', '/FORCE:MULTIPLE', '/IGNORE:4006'],
    ),
    suite : ['neptune'],
  )
  # Link both libraries in full against a stub winsys. An unexpected driver
  # dependency should fail the link. Exercise capability overrides,
  # multisample queries, resource creation and opening, and blits to
  # non-renderable destinations.
  test(
    'triton-stub-winsys',
    executable(
      'triton_stub_winsys',
      [files('translate/tests/triton_stub_winsys.c'), triton_gen_headers],
      include_directories : triton_layer_incs,
      c_args : triton_layer_args,
      link_whole : [libtriton_translate, libtriton_workaround],
      dependencies : dep_dxbc_spv_bytecode,
      link_args : ['dxguid.lib', '/FORCE:MULTIPLE', '/IGNORE:4006'],
    ),
    suite : ['neptune'],
  )
endif

# Check source and generated includes for dependencies on the kernel driver or
# Neptune client.
test(
  'triton-layers',
  prog_python,
  args : [files('gen/check_layers.py'), meson.current_source_dir(),
          triton_ddi_gen[3], triton_ddi_gen[8]],
  depends : triton_ddi_gen,
  suite : ['neptune'],
)

# Reject unresolved Neptune symbols and Triton references outside the winsys
# interface in gen/check_symbols.py.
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
  [npt_core_src, triton_src, triton_gen_headers, umd_version_rc,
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
