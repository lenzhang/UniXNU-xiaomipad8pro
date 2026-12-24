# SPDX-License-Identifier: MIT
# Standalone target staged into the pinned Mesa build.
gfx_arch = meson.get_compiler('cpp').get_define('__arm64e__') == '' ? 'arm64' : 'arm64e'
gfx_air = meson.current_source_dir() / ('libpiano_a830_air-' + gfx_arch + '.a')
gfx_headers = [include_directories('.'), inc_src, inc_include, inc_freedreno, inc_spirv]
gfx_cpp = ['cpp_std=c++20']

gfx_library = shared_library('piano_a830_gfx',
  ['gfx/DirectGraphicsPipeline.cpp', 'gfx/DirectGraphicsCompiler.c', 'gfx/DirectGraphicsTraceStub.cpp',
   'tex/DirectTextureDescriptors.cpp', 'AdrenoPM4.c', freedreno_xml_header_files],
  include_directories : gfx_headers,
  dependencies : [idep_vtn, idep_nir, idep_mesautil, idep_libfreedreno_common, idep_libir3decode],
  link_with : [libfreedreno_ir3, libfreedreno_layout],
  link_args : [gfx_air],
  link_depends : files(gfx_air),
  override_options : gfx_cpp)

gfx_tests = executable('direct-graphics-tests',
  ['gfx/DirectGraphicsTests.cpp', 'tiler/DirectGmemTiler.cpp', 'tiler/DirectGmemPm4.cpp',
   freedreno_xml_header_files],
  include_directories : gfx_headers,
  dependencies : [idep_mesautil, idep_libfreedreno_common, idep_libir3decode],
  link_with : gfx_library,
  override_options : gfx_cpp)
