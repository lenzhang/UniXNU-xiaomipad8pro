# SPDX-License-Identifier: MIT
render_air = custom_target('DirectRenderTests.air',
  input : 'DirectRenderTests.metal', output : 'DirectRenderTests.air',
  command : [xcrun, '-sdk', 'macosx', 'metal', '-std=metal3.1', '-mmacosx-version-min=14.0',
             '-fno-fast-math', '-c', '@INPUT@', '-o', '@OUTPUT@'])
render_metal = custom_target('DirectRenderTests.metallib',
  input : render_air, output : 'DirectRenderTests.metallib',
  command : [xcrun, '-sdk', 'macosx', 'metallib', '@INPUT@', '-o', '@OUTPUT@'])
scanout_air = custom_target('DirectScanoutKernels.air',
  input : '../present/DirectScanoutKernels.metal', output : 'DirectScanoutKernels.air',
  command : [xcrun, '-sdk', 'macosx', 'metal', '-std=metal3.1', '-mmacosx-version-min=14.0',
             '-fno-fast-math', '-c', '@INPUT@', '-o', '@OUTPUT@'])
render_tests = executable('direct-render-tests',
  ['DirectRenderTests.cpp', 'DirectRenderMock.cpp', 'DirectXRReference.c', 'DirectXRTests.cpp', freedreno_xml_header_files],
  cpp_args : ['-x', 'objective-c++', '-fobjc-arc'],
  include_directories : piano_inc,
  dependencies : [idep_nir, idep_mesautil, idep_libfreedreno_common,
                  dependency('appleframeworks', modules : ['Foundation', 'IOSurface', 'Metal'])],
  link_with : piano_direct_library,
  override_options : piano_cpp)
render_env = environment()
render_env.set('PIANO_METAL_DIRECT_RENDER', '1')
render_env.set('PIANO_DIRECT_RENDER_MODE', 'auto')
foreach scenario : ['textured', 'xr10-srgb', 'xr10', 'hdr', 'mesh', 'vsc-overflow', 'msaa', 'mrt', 'constant-budget', 'warm', 'chunking', 'chunk-retirement', 'gmem-chunking', 'c-abi', 'policy', 'texel-buffer']
  test('direct-render-' + scenario, render_tests, args : [scenario, render_metal, render_air, scanout_air],
    env : render_env, suite : 'piano-direct-render')
endforeach
test('direct-render-no-vulkan', prog_python,
  args : [files('check_render_linkage.py'), piano_direct_library], suite : 'piano-direct-render')
alias_target('piano-direct-render', render_tests, render_metal, scanout_air)
