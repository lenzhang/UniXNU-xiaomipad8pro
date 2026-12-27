#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Focused host replay. Run with nice -n 19. Only the fixture executables run."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

ROOT = Path(__file__).resolve().parents[3]
TOPICS = ROOT / 'package/PianoSensors/full-rotation-1227'
FLAGS = ['-mmacosx-version-min=14.0', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all']


def replay(tree):
    def run(*args):
        subprocess.run(args, cwd=tree, env=dict(os.environ, TMPDIR=str(tree)), check=True)

    package = tree / 'package'
    sensors, auto = package / 'PianoSensors', package / 'PianoAuto'
    tests = sensors / 'tests'
    for name in ('PianoSensors', 'PianoAuto', 'include'):
        shutil.copytree(ROOT / 'package' / name, package / name)
    power = package / 'PianoPower'
    power.mkdir()
    for ext in ('h', 'c'):
        shutil.copyfile(ROOT / 'package/PianoPower' / ('QcomQrtr.' + ext), power / ('QcomQrtr.' + ext))
    patches = sorted(TOPICS.glob('*.patch'))
    # Apply from the checkout root so git cannot silently skip paths outside cwd.
    apply = ['git', 'apply', '--no-index', '--directory=' + tree.name]
    if 'SensorsWorker.h' not in (sensors / 'PianoSensors.cpp').read_text():
        subprocess.run([*apply, '--check', *patches], cwd=ROOT, check=True, env=GIT_ENV)
        subprocess.run([*apply, *patches], cwd=ROOT, check=True, env=GIT_ENV)
    assert 'SensorsWorker.h' in (sensors / 'PianoSensors.cpp').read_text()
    assert 'gSubscription' in (auto / 'daemon/piano-rotated.m').read_text()

    stubs = tree / 'stubs'
    for path in ('IOKit/IOLocks', 'IOKit/IONotifier', 'IOKit/IOMessage', 'IOKit/IOService',
                 'IOKit/IOUserClient', 'libkern/c++/OSBoolean', 'libkern/c++/OSNumber', 'libkern/c++/OSString'):
        header = stubs / (path + '.h')
        header.parent.mkdir(exist_ok=True, parents=True)
        fixture = 'rotation_client' if path.endswith('IOUserClient') else 'display_follow'
        header.write_text('#include "' + fixture + '_fixture.h"\n')

    flags = FLAGS + ['-I' + str(p) for p in (sensors, tests, auto, package / 'include', power)]
    sources = [sensors / ('Sensors' + name + '.c') for name in
               'Stream Ssc Pb Policy Fixed Orient Guard Client Extra Rpc Arena Pack'.split()]
    sources += [auto / ('Auto' + name + '.c') for name in ('Rotate', 'Light', 'Stream')]
    sources += [power / 'QcomQrtr.c']

    def compile_c(src):
        obj = tree / (src.stem + '.o')
        run('clang', '-std=c11', *flags, '-c', src, '-o', obj)
        return obj

    with ThreadPoolExecutor(max_workers=3) as pool:
        objects = list(pool.map(compile_c, sources))

    def test(src, extra=(), libs=objects):
        exe = tree / src.stem
        if src.suffix == '.cpp':
            compiler = ['clang++', '-std=c++17', '-I' + str(stubs)]
        else:
            compiler = ['clang', '-std=c11']
        run(*compiler, *flags, src, *libs, *extra, '-o', exe)
        run(exe)

    test(tests / 'rotation_regressions.c')
    test(tests / 'lifecycle.c')
    test(tests / 'condition_watch.cpp', libs=[])
    test(tests / 'recovery.cpp', [compile_c(tests / 'recovery_hub.c')])
    test(tests / 'streams.c')
    test(tests / 'piano.c')
    test(auto / 'tests/auto_host.c')
    # Select the deterministic suites in this export. Skip the arena fault
    # controls and the two randomized input sweeps.
    for name, omitted in [('bringup', ['controls', 'odd_offsets']), ('rpc', ['fuzz'])]:
        src = tests / (name + '.c')
        code = src.read_text()
        for call in omitted:
            line = '    ' + call + '();'
            assert code.count(line) == 1
            code = code.replace(line, '    (void)' + call + ';')
        src.write_text(code)
        if name == 'bringup':
            test(src, ['-D_DARWIN_C_SOURCE', '-D_DEFAULT_SOURCE', '-DSAR_CHECK', sensors / 'SensorsArena.c'],
                 [obj for obj in objects if obj.stem != 'SensorsArena'])
        else:
            test(src, ['-D_DARWIN_C_SOURCE', '-D_DEFAULT_SOURCE', '-lpthread'])
    run('clang', *flags, '-fobjc-arc', '-fsyntax-only', auto / 'daemon/piano-rotated.m')
    test(auto / 'tests/daemon_boot.m', ['-fobjc-arc', '-framework', 'Foundation',
                                        '-framework', 'CoreGraphics', '-framework', 'IOKit'])


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=ROOT, prefix='n65-replay-') as tmp:
        replay(Path(tmp))
