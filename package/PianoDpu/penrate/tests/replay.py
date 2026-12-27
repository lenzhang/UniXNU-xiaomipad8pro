#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the slice transactions unchanged, with simulated IOKit and Piano's two-link model."""
from pathlib import Path
import argparse
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--dpu', type=Path, default=tests.parents[1])
parser.add_argument('--desktop', type=Path, help='paired desktop root')
parser.add_argument('--build', type=Path, required=True, help='private directory with generated PanelTables.h')
args = parser.parse_args()
source = (args.dpu / 'DpuSlices.cpp').read_text()
driver = (args.dpu / 'PianoDpu.cpp').read_text()

def section(start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]

def function(start):
    return section(start, '\n}') + '\n}'

with tempfile.TemporaryDirectory(dir=args.build) as path:
    work = Path(path)
    # The headers normally supply the types declared by the host fixture.
    for name in ['IOKit/IOUserClient.h', 'libkern/c++/OSMetaClass.h']:
        (work / name).parent.mkdir(parents=True, exist_ok=True)
        (work / name).touch()
    client = '#include "penrate/PenClient.h"'
    have = client in driver
    declaration = next((line for line in driver.splitlines() if 'IOReturn newUserClient(' in line), '')
    (work / 'transactions.inc').write_text('\n'.join([
        section('enum class SliceOwner', '// Owned by the worker'),
        'class PianoDpu : public IOService { public:', declaration, '};',
        client if have else '',
        function('bool dpuPenHold(') if have else '',
        function('void milliHz('),
        function('IOReturn doModeSwitch('),
        section('const char *gIdleRefusal =', '// piano-dark-idle bit 0 (include/PianoDarkIdle.h): the slot'),
        function('uint64_t idleStep()'),
        function('void idleRestoreForModeCall()'),
        function('IOReturn requestMode('),
        'refresh::Policy::Decision legacy(uint64_t now) {',
        section('const refresh::Policy::Decision d0 =', '\n'), 'return d0; }',
    ]))
    flags = ['-Wall', '-Wextra', '-Werror', '-O0', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    obj = work / 'worker.o'
    subprocess.run(['clang++', '-std=c++20', *flags, '-I', args.dpu, '-I', args.build, '-I', work,
                    '-c', tests / 'worker.cpp', '-o', obj], check=True)
    exe = work / 'replay'
    subprocess.run(['clang++', *flags, obj, tests / 'cases.cpp', '-o', exe], check=True)
    failures = sum(subprocess.run([exe, name]).returncode != 0
                   for name in ('boundary', 'selected', 'sleep', 'sessions', 'vote', 'content', 'legacy'))
    if args.desktop:
        test = args.desktop / 'tooling/native/piano-pen/tests/replay.c'
        agent = work / 'agent.o'
        subprocess.run(['clang', '-std=c11', *flags, '-c', test, '-o', agent], check=True)
        touch = work / 'touch.o'
        subprocess.run(['clang++', '-std=c++20', *flags, '-I', args.dpu.parent / 'PianoTouch',
                        '-c', tests / 'proximity.cpp', '-o', touch], check=True)
        subprocess.run(['clang++', *flags, obj, agent, touch, '-framework', 'CoreFoundation', '-o', exe], check=True)
        failures += subprocess.run([exe]).returncode != 0
    raise SystemExit(failures)
