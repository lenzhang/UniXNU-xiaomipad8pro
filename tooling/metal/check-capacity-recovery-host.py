#!/usr/bin/env python3
"""Fault-test actual patched Turnip allocation functions, without a GPU/tablet.

Only three source files are copied from the existing staged Mesa tree. The new
patch is applied to those copies. Tests extract the actual functions, replacing
only the kernel/VA/retirement peer. This is not WindowServer/capture validation.
"""
import argparse
import json
import os
import re
import shlex
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def run(command, **kwargs):
    result = subprocess.run(command, capture_output=True, text=True, timeout=60, **kwargs)
    if result.returncode:
        raise SystemExit(result.stdout + result.stderr)
    return result.stdout


def function(source, name):
    match = re.search(r'(?m)^(?:static )?(?:VkResult|bool|void|kern_return_t|darwin_cache_put_result|uint32_t|uint64_t|unsigned)\n'
                      + re.escape(name) + r'\(', source)
    if not match:
        raise SystemExit(f'missing actual function: {name}')
    end = source.index('\n}\n', match.end()) + 3
    return source[match.start():end]


def retire_bounds(backend):
    """0028's queue caps (the #defines and the functions that read them), when the staged series has them."""
    return re.findall(r'(?m)^#define DARWIN_RETIRE_\w+ .*$', backend)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mesa', type=Path, default=ROOT / 'out/turnip-a830/mesa')
    parser.add_argument('--out', type=Path, default=ROOT / 'out/ws-oom2-capacity-test')
    parser.add_argument('--syntax', action='store_true', help='also compile both full translation units using staged build flags')
    args = parser.parse_args()
    output = args.out.resolve()
    if output == args.mesa.resolve() or args.mesa.resolve() in output.parents:
        raise SystemExit('test output must be separate from staged Mesa')
    source = output / 'src/freedreno/vulkan'
    source.mkdir(parents=True, exist_ok=True)
    for name in ['tu_knl.h', 'tu_knl_darwin.cc', 'tu_device.cc']:
        shutil.copyfile(args.mesa / 'src/freedreno/vulkan' / name, source / name)
    patch = ROOT / 'tooling/metal/turnip-a830/mesa/0012-turnip-darwin-capacity-recovery.patch'
    if 'tu_darwin_capacity_retry' not in (source / 'tu_knl.h').read_text():
        run(['patch', '-s', '-p1', '-d', str(output), '-i', str(patch)])
    backend = (source / 'tu_knl_darwin.cc').read_text()
    device = (source / 'tu_device.cc').read_text()
    generated = 'static uint64_t darwin_retry_failed_ns;\n'
    if '\ndw_connection_failed(' in backend:
        generated += '#define TEST_NATIVE_TRANSPORT_FAILURES\n' + function(backend, 'dw_connection_failed') + '\n'
    if '\ndarwin_map_bo(' in backend:
        generated += function(backend, 'darwin_map_bo') + '\n'
    # 0028 (bounded deferral): the first pass of a capacity retry drains the deferred queue through these.
    if '\ndarwin_retire_drain(' in backend:
        generated += '\n'.join(retire_bounds(backend)) + '\n'
        generated += function(backend, 'darwin_retire_wait_fence') + '\n'
        generated += function(backend, 'darwin_retire_drain') + '\n'
    for name in ['tu_darwin_capacity_retry', 'tu_darwin_capacity_result', 'tu_darwin_capacity_done', 'darwin_map_failure',
                 'darwin_bo_init', 'darwin_bo_init_host']:
        generated += function(backend, name) + '\n'
    generated += function(device, 'tu_add_to_heap')
    generated += function(device, 'tu_allocate_lazy_memory')
    (output / 'capacity_backend.inc').write_text(generated)
    executable = output / 'capacity_recovery_host'
    test = ROOT / 'tooling/metal/turnip-a830/capacity_recovery_host.cpp'
    executables = [executable]
    flags = ['-DTEST_NATIVE_PURGEABLE'] if '\ntu_darwin_purgeable_available(' in backend else []
    async_cache = '\ndarwin_cache_evict_unlocked(' in backend
    resident_cache = '\ndarwin_cache_get(struct darwin_retire_state *retire,' in backend and async_cache
    if async_cache:
        flags.append('-DTEST_NATIVE_ASYNC_CACHE')
    if resident_cache:
        flags.append('-DTEST_NATIVE_RESIDENT_CACHE')
    run(['xcrun', 'clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *flags,
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-Wno-c99-designator', '-I', str(output), str(test), '-o', str(executable)])
    if async_cache:
        cs_retirement = '\ndarwin_cs_evict(' in backend
        structs = ['darwin_retired_bo', 'darwin_cached_bo', 'darwin_bo_cache_stats']
        if cs_retirement:
            structs.append('darwin_cs_stats')
        declarations = [
            re.search(r'(?m)^struct ' + name + r' \{[\s\S]*?^\};', backend)[0]
            for name in structs
        ]
        result = re.search(r'(?m)^enum class darwin_cache_put_result \{[^}]*\};', backend)
        if result:
            declarations.append(result[0])
        (output / 'cache_declarations.inc').write_text('\n'.join(declarations) + '\n')
        # 0037: a cached BO that crosses a multiple of 4 GiB is not a command buffer's.
        names = ['darwin_va_spans_4g', 'darwin_cache_evict', 'darwin_cache_evict_unlocked', 'darwin_cache_put',
                 'darwin_cache_get', 'darwin_reap_locked']
        if cs_retirement:
            names[3:3] = ['darwin_cs_evict', 'darwin_cs_put', 'darwin_cs_get', 'darwin_cs_reclaim',
                         'darwin_cache_flush', 'darwin_cache_age_ns', 'darwin_cache_age']
        # 0028 (bounded deferral): the queue's caps, its bounded wait and its admission, with the sweep they call. The caps and the
        # fence helpers come first: the sweep remembers a kept BO's fence through them.
        prefix = []
        if '\ndarwin_retire_push(' in backend:
            prefix = ['darwin_retire_cap', 'darwin_retire_pending_budget', 'darwin_last_fence', 'darwin_retire_over',
                      'darwin_retire_wait_fence']
            names += ['darwin_retire_backpressure', 'darwin_retire_push', 'darwin_retire_drain']
        (output / 'cache_backend.inc').write_text('\n'.join(retire_bounds(backend)) + '\n' +
                                                  '\n'.join(function(backend, name) for name in prefix + names))
        executable = output / 'cache_retirement_host'
        executables.append(executable)
        test = test.with_name('cache_retirement_host.cpp')
        run(['xcrun', 'clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
             *(['-DTEST_NATIVE_RESIDENT_CACHE'] if resident_cache else []),
             *(['-DTEST_NATIVE_CS_RETIREMENT'] if cs_retirement else []),
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
             '-I', str(output), str(test), '-o', str(executable)])
    # 0037: the GPU address allocator as it is, from its first function to the one that gives an address back.
    start = backend.index('static int\ndarwin_va_cmp_address(')
    (output / 'tu_va_slice.inc').write_text(backend[start:backend.index('\nstatic void\ndarwin_free_iova(', start)])
    executable = output / 'va_host'
    executables.append(executable)
    run(['xcrun', 'clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
         '-fno-sanitize-recover=all', '-I', str(output), str(ROOT / 'tooling/metal/turnip-a830/va_host.cpp'), '-o', str(executable)])
    failed = False
    runs = [(executable, None) for executable in executables]
    if async_cache:
        # 0028 (bounded deferral): the caps switched off is the cache test's second run (the growth of before, opted out).
        runs.append((output / 'cache_retirement_host', {'TU_DARWIN_RETIRE_CAP': '0', 'TU_DARWIN_RETIRE_PENDING_MB': '0'}))
    for executable, extra in runs:
        command = [str(executable)] + (['nocaps'] if extra else [])
        result = subprocess.run(command, env=dict(os.environ, **extra) if extra else None, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=180)
        print(result.stdout, end='')
        failed |= result.returncode != 0
    if args.syntax:
        build = args.mesa.parent / 'build'
        commands = json.loads((build / 'compile_commands.json').read_text())
        for name in ['tu_knl_darwin.cc', 'tu_device.cc']:
            entry = next(e for e in commands if e['file'].endswith('/' + name))
            command = shlex.split(entry['command'])
            for i, arg in enumerate(command):
                if arg == entry['file']:
                    command[i] = str(source / name)
                elif arg == '-o':
                    command[i + 1] = str(output / (name + '.o'))
            for flag in ['-MD', '-MMD']:
                if flag in command:
                    command.remove(flag)
            for flag in ['-MF', '-MQ', '-MT']:
                if flag in command:
                    i = command.index(flag)
                    del command[i:i + 2]
            # Staged command databases can name an unplugged build worktree's
            # ABI directory. Use the same staged ABI here, without restaging it.
            command[1:1] = ['-I' + str((args.mesa.parent / 'abi').resolve()),
                            '-include', str(source / 'tu_knl.h')]
            run(command, cwd=entry['directory'])
            print(f'PASS full translation unit: {name}')
    return failed


if __name__ == '__main__':
    raise SystemExit(main())
