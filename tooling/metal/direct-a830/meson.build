# SPDX-License-Identifier: MIT
# Included from the pinned Mesa source tree by mesa-build.patch.
piano_direct_deps = [idep_vtn, idep_nir, idep_mesautil, idep_libfreedreno_common]
piano_direct_link = [libfreedreno_ir3, libfreedreno_layout]
piano_direct_inc = [inc_src, inc_include, inc_freedreno, inc_spirv]
piano_direct_iokit = dependency('appleframeworks', modules : ['IOKit', 'CoreFoundation'])

piano_compiler_probe = executable('piano-direct-metal-compute', ['compile-probe.c', 'compiler.c', freedreno_xml_header_files],
  include_directories : piano_direct_inc,
  dependencies : [piano_direct_deps, idep_libir3decode],
  link_with : piano_direct_link)

glslang = find_program('glslangValidator', required : false)
piano_shader_fixtures = []
if glslang.found()
  foreach kernel : ['vector-add', 'matrix-multiply', 'blur', 'reduction']
    spv = custom_target(kernel + '.spv',
      input : 'kernels/' + kernel + '.comp',
      output : kernel + '.spv',
      command : [glslang, '-V', '--target-env', 'vulkan1.1', '@INPUT@', '-o', '@OUTPUT@'])
    piano_shader_fixtures += spv
    test('compile-' + kernel, piano_compiler_probe, args : [spv], suite : 'piano-direct-a830')
  endforeach
endif
