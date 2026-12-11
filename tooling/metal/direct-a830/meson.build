# SPDX-License-Identifier: MIT
# Included from the pinned Mesa source tree by mesa-build.patch.
piano_headers = include_directories('piano')
piano_inc = [piano_headers, inc_src, inc_include, inc_freedreno, inc_spirv]
piano_rt_inc = include_directories('../freedreno/vulkan', '../vulkan/runtime/bvh')
piano_iokit = dependency('appleframeworks', modules : ['IOKit', 'CoreFoundation'])
piano_cpp = ['cpp_std=c++20']
piano_air_lib = meson.current_build_dir() / 'libpiano_a830_air.a'

piano_direct_library = shared_library('piano_a830_direct',
  ['compiler.c', 'pm4.cpp', 'engine.cpp', 'iokit.cpp', 'mock.cpp', 'NBDirectComputeEngine.cpp',
   'rt/ray_query.c', 'rt/bvh.cpp', 'rt/validate.cpp',
   'piano/tu_nir_lower_ray_query.cc', freedreno_xml_header_files],
  include_directories : piano_inc + [piano_rt_inc],
  dependencies : [idep_vtn, idep_nir, idep_mesautil, idep_libfreedreno_common, idep_libir3decode, piano_iokit],
  link_with : [libfreedreno_ir3, libfreedreno_layout],
  link_args : [piano_air_lib],
  link_depends : [piano_air_lib],
  override_options : piano_cpp)

piano_runner = executable('piano-direct-metal-compute',
  ['runner.cpp', 'input.cpp', 'suite.cpp', 'workloads.cpp'],
  link_with : piano_direct_library,
  override_options : piano_cpp)

piano_fixtures = []
xcrun = find_program('xcrun')
piano_air_fixtures = []
piano_metal_fixtures = []
foreach kernel : ['vector_add', 'matmul_tiled', 'gaussian_blur', 'parallel_reduce', 'phase2_compute']
  air = custom_target(kernel + '.air',
    input : 'kernels/' + kernel + '.metal',
    output : kernel + '.air',
    command : [xcrun, '-sdk', 'macosx', 'metal', '-std=metal3.1', '-mmacosx-version-min=14.0',
               '-fno-fast-math', '-c', '@INPUT@', '-o', '@OUTPUT@'])
  metallib = custom_target(kernel + '.metallib',
    input : air,
    output : kernel + '.metallib',
    command : [xcrun, '-sdk', 'macosx', 'metallib', '@INPUT@', '-o', '@OUTPUT@'])
  piano_air_fixtures += air
  piano_metal_fixtures += metallib
endforeach

piano_rt_air = custom_target('intersector.air',
  input : 'rt/intersector.metal',
  output : 'intersector.air',
  command : [xcrun, '-sdk', 'macosx', 'metal', '-std=metal3.1', '-mmacosx-version-min=14.0',
             '-fno-fast-math', '-c', '@INPUT@', '-o', '@OUTPUT@'])
piano_rt_metal = custom_target('intersector.metallib',
  input : piano_rt_air,
  output : 'intersector.metallib',
  command : [xcrun, '-sdk', 'macosx', 'metallib', '@INPUT@', '-o', '@OUTPUT@'])
piano_rt_runner = executable('piano-direct-metal-rt', ['rt/runner.cpp', 'input.cpp'],
  link_with : piano_direct_library,
  override_options : piano_cpp)
piano_rt_tests = executable('piano-direct-rt-tests', 'rt/host_tests.cpp',
  include_directories : piano_inc + [piano_rt_inc],
  dependencies : idep_libir3decode,
  link_with : piano_direct_library,
  override_options : piano_cpp)
test('rt-bvh-layout', piano_rt_tests, args : ['layout'], suite : 'piano-direct-a830')
test('rt-fuse', piano_rt_tests, args : ['fuse', piano_rt_metal], suite : 'piano-direct-a830')
test('rt-compiler-cat6', piano_rt_tests, args : ['compiler', piano_rt_metal], suite : 'piano-direct-a830')
test('rt-compiler-air', piano_rt_tests, args : ['compiler', piano_rt_air], suite : 'piano-direct-a830')
test('rt-mock', piano_rt_runner, args : ['--mock', '--silicon-verify', '--bench', '--iterations', '8'],
  depends : piano_rt_metal, suite : 'piano-direct-a830')

spirv_val = find_program('spirv-val', required : false)
if spirv_val.found()
  test('rt-spirv-validation', prog_python,
    args : [files('rt/test_spirv.py'), piano_runner, spirv_val, piano_rt_metal],
    suite : 'piano-direct-a830')
  foreach shader : [
    ['vector_add', '64', '1', '1', '0'],
    ['matmul_tiled', '8', '8', '1', '32768'],
    ['gaussian_blur', '8', '8', '1', '0'],
    ['parallel_reduce', '64', '1', '1', '256'],
  ]
    test('air-' + shader[0], prog_python,
      args : [files('test_air.py'), 'compile', piano_runner, spirv_val,
              meson.current_build_dir() / (shader[0] + '.metallib')] + shader,
      depends : [piano_runner] + piano_metal_fixtures, suite : 'piano-direct-a830')
  endforeach
  test('msl-source', prog_python,
    args : [files('test_air.py'), 'compile', piano_runner, spirv_val,
            files('kernels/vector_add.metal'), 'vector_add', '128', '1', '1', '0'],
    depends : piano_runner, suite : 'piano-direct-a830')
  test('raw-air', prog_python,
    args : [files('test_air.py'), 'compile', piano_runner, spirv_val,
            piano_air_fixtures[0], 'vector_triad', '64', '1', '1', '0'],
    depends : piano_runner, suite : 'piano-direct-a830')
endif
test('air-refusals', prog_python,
  args : [files('test_air.py'), 'refused', piano_runner, piano_metal_fixtures[0]],
  suite : 'piano-direct-a830')
test('mock-silicon-bench', prog_python,
  args : [files('test_air.py'), 'bench', piano_runner, meson.current_build_dir()],
  depends : [piano_runner] + piano_metal_fixtures, suite : 'piano-direct-a830')

glslang = find_program('glslangValidator', required : false)
if glslang.found()
  piano_compiler_probe = executable('piano-direct-compiler-test', 'compile-probe.c',
    include_directories : piano_headers,
    link_with : piano_direct_library)

  foreach kernel : ['vector-add', 'matrix-multiply', 'blur', 'reduction', 'phase2-atomics']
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

alias_target('piano-direct-a830', [piano_runner, piano_rt_runner, piano_rt_metal] + piano_fixtures + piano_metal_fixtures)

if glslang.found()
  piano_tests = executable('piano-direct-host-tests',
    ['host_tests.cpp', 'piano/AdrenoPM4.c', freedreno_xml_header_files],
    include_directories : piano_inc,
    link_with : piano_direct_library,
    override_options : piano_cpp)

  foreach scenario : ['depth-four', 'backpressure', 'cache', 'concurrent-cache',
                      'allocator-rollback', 'loss', 'ranges', 'pm4', 'frontend-bridge',
                      'shared-host-import', 'indirect']
    test(scenario, piano_tests, args : [scenario, piano_fixtures[0]], suite : 'piano-direct-a830')
  endforeach
  test('air-physical-pm4', piano_tests, args : ['air-pm4', piano_metal_fixtures[1]],
    suite : 'piano-direct-a830')
  test('air-sparse-bindings', piano_tests, args : ['air-sparse-bindings', piano_metal_fixtures[0]],
    suite : 'piano-direct-a830')
  foreach scenario : ['air-dynamic', 'air-remainder']
    test(scenario, piano_tests, args : [scenario, piano_metal_fixtures[4]],
      suite : 'piano-direct-a830')
  endforeach
endif

test('no-vulkan-linkage', prog_python,
  args : [files('check_linkage.py'), piano_direct_library, piano_runner, piano_rt_runner],
  suite : 'piano-direct-a830')
