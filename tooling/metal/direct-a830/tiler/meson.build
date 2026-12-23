# SPDX-License-Identifier: MIT
piano_gmem_tests = executable('piano-direct-gmem-tests',
  ['DirectGmemTests.cpp', freedreno_xml_header_files],
  include_directories : piano_inc,
  dependencies : [idep_mesautil, idep_libfreedreno_common],
  link_with : piano_direct_library,
  override_options : piano_cpp)
foreach scenario : ['planner', 'packets', 'simulation', 'invalid', 'partial', 'mutations']
  test('gmem-' + scenario, piano_gmem_tests, args : scenario,
    suite : ['piano-direct-a830', 'piano-direct-gmem'])
endforeach
