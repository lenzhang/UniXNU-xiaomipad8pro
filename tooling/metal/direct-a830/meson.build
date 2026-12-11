# SPDX-License-Identifier: MIT
# Included from the pinned Mesa source tree by mesa-build.patch.
piano_inc = [inc_src, inc_include, inc_freedreno, inc_spirv]
piano_iokit = dependency('appleframeworks', modules : ['IOKit', 'CoreFoundation'])
piano_cpp = ['cpp_std=c++20']

piano_direct_library = shared_library('piano_a830_direct',
  ['compiler.c', 'pm4.cpp', 'engine.cpp', 'iokit.cpp', 'mock.cpp', 'NBDirectComputeEngine.cpp',
   freedreno_xml_header_files],
  include_directories : piano_inc,
  dependencies : [idep_vtn, idep_nir, idep_mesautil, idep_libfreedreno_common, idep_libir3decode, piano_iokit],
  link_with : [libfreedreno_ir3, libfreedreno_layout],
  override_options : piano_cpp)

piano_runner = executable('piano-direct-metal-compute', 'runner.cpp',
  link_with : piano_direct_library,
  override_options : piano_cpp)

piano_fixtures = []
glslang = find_program('glslangValidator', required : false)
if glslang.found()
  piano_compiler_probe = executable('piano-direct-compiler-test', 'compile-probe.c',
    link_with : piano_direct_library)

  foreach kernel : ['vector-add', 'matrix-multiply', 'blur', 'reduction']
    spv = custom_target(kernel + '.spv',
      input : 'kernels/' + kernel + '.comp',
      output : kernel + '.spv',
      command : [glslang, '-V', '--target-env', 'vulkan1.1', '@INPUT@', '-o', '@OUTPUT@'])
    piano_fixtures += spv
    test('compile-' + kernel, piano_compiler_probe, args : [spv], suite : 'piano-direct-a830')
  endforeach

  test('mock-runner', piano_runner, args : ['--mock', meson.current_build_dir()],
    depends : piano_fixtures,
    suite : 'piano-direct-a830')
endif

alias_target('piano-direct-a830', [piano_runner] + piano_fixtures)
