# SPDX-License-Identifier: MIT
piano_gmem_tests = executable('piano-direct-gmem-tests',
  ['DirectGmemTests.cpp', freedreno_xml_header_files],
  include_directories : piano_inc,
  dependencies : [idep_mesautil, idep_libfreedreno_common],
  link_with : piano_direct_library,
  override_options : piano_cpp)
foreach scenario : ['planner', 'packets', 'simulation', 'invalid', 'partial', 'preempt', 'mutations']
  test('gmem-' + scenario, piano_gmem_tests, args : scenario,
    suite : ['piano-direct-a830', 'piano-direct-gmem'])
endforeach

if glslang.found()
  # The kernel's software CP runs these streams; its copy of them has to be this tree's.
  piano_preempt_tests = executable('piano-direct-preempt-tests',
    ['DirectPreemptTests.cpp', freedreno_xml_header_files],
    include_directories : piano_inc + [piano_rt_inc, include_directories('..')],
    dependencies : [idep_mesautil, idep_libfreedreno_common],
    link_with : piano_direct_test,
    override_options : piano_cpp)
  foreach scenario : ['stream', 'fixture']
    test('preempt-' + scenario, piano_preempt_tests,
      args : [scenario, piano_fixtures[0], files('DirectStreams.h')],
      suite : ['piano-direct-a830', 'piano-direct-gmem'])
  endforeach
endif
