# SPDX-License-Identifier: MIT
# The cache packets between the passes of one job, and what the job tells the kernel about its memory.
slim_edges = executable('slim-edges',
  ['edges.cpp', '../../render/DirectRenderMock.cpp', '../../render/DirectPatchModel.cpp', '../../render/DirectXRReference.c',
   '../../render/DirectXRTests.cpp', '../../render/DirectRuntimeTraceTests.cpp', '../../render/DirectGlassReplayTests.cpp',
   freedreno_xml_header_files],
  cpp_args : ['-x', 'objective-c++', '-fobjc-arc'],
  include_directories : piano_inc + [include_directories('../../render')],
  dependencies : [idep_nir, idep_mesautil, idep_libfreedreno_common, idep_libir3decode,
                  dependency('appleframeworks', modules : ['Foundation', 'IOSurface', 'Metal'])],
  link_with : piano_direct_test,
  override_options : piano_cpp + ['optimization=0']) # the render tests' source once more: compiled quickly
test('slim-edges', slim_edges, args : [render_metal], env : render_env, suite : 'piano-direct-a830', timeout : 300)
