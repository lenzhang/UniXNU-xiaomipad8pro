# SPDX-License-Identifier: MIT
piano_texture_tests = executable('piano-direct-texture-tests',
  ['DirectTextureTests.cpp', freedreno_xml_header_files],
  include_directories : piano_inc,
  dependencies : [idep_mesautil, idep_libfreedreno_common],
  link_with : [piano_direct_library, libfreedreno_layout],
  override_options : piano_cpp)
foreach scenario : ['formats', 'blocks', 'transfers', 'layouts', 'views', 'typed-buffer', 'samplers', 'compute-bindless', 'graphics-bindless', 'invalid']
  test('tex-' + scenario, piano_texture_tests, args : scenario,
    suite : ['piano-direct-a830', 'piano-direct-tex'])
endforeach
