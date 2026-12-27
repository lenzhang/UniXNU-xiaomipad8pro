# SPDX-License-Identifier: MIT
# What the draws of a pass share, and that each finds what it would find alone (packets.cpp).
slim_packets = executable('slim-packets',
  ['packets.cpp', '../../render/DirectRenderMock.cpp', '../../render/DirectPatchModel.cpp', '../../render/DirectXRReference.c',
   '../../render/DirectXRTests.cpp', '../../render/DirectRuntimeTraceTests.cpp', '../../render/DirectGlassReplayTests.cpp',
   freedreno_xml_header_files],
  cpp_args : ['-x', 'objective-c++', '-fobjc-arc'],
  include_directories : piano_inc + [include_directories('../../render')],
  dependencies : [idep_nir, idep_mesautil, idep_libfreedreno_common, idep_libir3decode,
                  dependency('appleframeworks', modules : ['Foundation', 'IOSurface', 'Metal'])],
  link_with : piano_direct_test,
  override_options : piano_cpp + ['optimization=0']) # the render tests' source once more: compiled quickly
foreach scene : ['repeated', 'alternating', 'changes', 'indirect', 'binning', 'chunks', 'feedback', 'moved-attachment', 'scratch']
  test('slim-packets-' + scene, slim_packets, args : [render_metal, scene], env : render_env, suite : 'piano-direct-a830')
endforeach
