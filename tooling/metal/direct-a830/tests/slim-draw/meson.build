# SPDX-License-Identifier: MIT
# scenes.hpp from the Direct driver on a model of the hardware (draw_images), and from this Mac's GPU
# (mac_reference), which says that the expected images are Metal's.
slim_draw_air = custom_target('slim_draw.air',
  input : 'draws.metal', output : 'slim_draw.air',
  command : [xcrun, '-sdk', 'macosx', 'metal', '-std=metal4.0', # a qualified [[barycentric_coord]]
             '-mmacosx-version-min=26.0', '-c', '@INPUT@', '-o', '@OUTPUT@'])
slim_draw_library = custom_target('slim_draw.library', # not .metallib: build.sh ships those
  input : slim_draw_air, output : 'slim_draw.library',
  command : [xcrun, '-sdk', 'macosx', 'metallib', '@INPUT@', '-o', '@OUTPUT@'])
slim_draw_images = executable('slim-draw-images',
  ['draw_images.cpp', '../../render/DirectRenderMock.cpp', '../../render/DirectXRReference.c', '../../render/DirectXRTests.cpp',
   '../../render/DirectRuntimeTraceTests.cpp', '../../render/DirectGlassReplayTests.cpp', freedreno_xml_header_files],
  cpp_args : ['-x', 'objective-c++', '-fobjc-arc'],
  include_directories : piano_inc + [include_directories('../../render', '.')],
  dependencies : [idep_nir, idep_mesautil, idep_libfreedreno_common, idep_libir3decode,
                  dependency('appleframeworks', modules : ['Foundation', 'IOSurface', 'Metal'])],
  link_with : piano_direct_test,
  override_options : piano_cpp + ['optimization=0']) # the render tests' source once more: compiled quickly
test('slim-draw-images', slim_draw_images, args : [slim_draw_library],
  env : render_env, suite : 'piano-direct-a830', timeout : 180)
slim_draw_mac = executable('slim-draw-mac-reference', 'mac_reference.cpp',
  cpp_args : ['-x', 'objective-c++', '-fobjc-arc'],
  dependencies : dependency('appleframeworks', modules : ['Foundation', 'Metal']),
  override_options : piano_cpp)
test('slim-draw-mac-reference', slim_draw_mac, args : [files('draws.metal')], suite : 'piano-direct-a830', timeout : 120)
