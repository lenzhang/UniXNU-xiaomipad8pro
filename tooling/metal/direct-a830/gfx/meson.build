# SPDX-License-Identifier: MIT
# Standalone target staged into the pinned Mesa build.
gfx_air = meson.current_build_dir() / 'libpiano_a830_air.a'
gfx_tests = executable('direct-graphics-tests',
  ['gfx/DirectGraphicsTests.cpp', 'gfx/DirectGraphicsPipeline.cpp', 'gfx/DirectGraphicsCompiler.c',
   'tex/DirectTextureDescriptors.cpp',
   'AdrenoPM4.c', freedreno_xml_header_files],
  include_directories : [include_directories('.'), inc_src, inc_include, inc_freedreno, inc_spirv],
  dependencies : [idep_vtn, idep_nir, idep_mesautil, idep_libfreedreno_common, idep_libir3decode],
  link_with : [libfreedreno_ir3, libfreedreno_layout],
  link_args : [gfx_air],
  link_depends : gfx_air,
  override_options : ['cpp_std=c++20'])
