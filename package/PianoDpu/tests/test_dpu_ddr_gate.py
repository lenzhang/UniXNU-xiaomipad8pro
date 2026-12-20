#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the slice bandwidth ordering with a failing host voter."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=tests.parent / 'DpuSlices.cpp')
args = parser.parse_args()
source = args.source.read_text()


def function(signature):
    start = source.rfind('\n', 0, source.index(signature)) + 1
    end = source.index('\n}', start) + 2
    return source[start:end]


def before_transaction(signature, end, result):
    body = function(signature).split(end, 1)[0].rstrip()
    # The surrounding timing and panel MMIO transactions have their own timed models.
    return f'{body}\n  changeTiming(hz);\n  return {result};\n}}'


with tempfile.TemporaryDirectory(prefix='dpu-ddr-gate-') as temporary:
    build = Path(temporary)
    (build / 'DpuDdrGate.inc').write_text('\n\n'.join([
        function(' voteScanoutDdr(unsigned hz)'),
        function('bool panelWake()'),
        before_transaction('bool doSwitch(unsigned hz, const char *why)', 'const uint64_t t0', 'true'),
        before_transaction('IOReturn doModeSwitch(unsigned hz, unsigned previousHz, bool preparePair, bool nativeModes)',
                           'const modes::Options', 'kIOReturnSuccess'),
        before_transaction('IdleOutcome doIdleSwitch(unsigned hz, idle::Reason why)',
                           'const modes::Options', 'IdleOutcome::switched'),
    ]))
    binary = build / 'dpu-ddr-gate'
    subprocess.run([*shlex.split(os.environ.get('CXX', 'c++')), '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-parameter', '-Wno-unused-variable', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-I', str(build), '-x', 'c++', str(tests / 'dpu_ddr_gate_fixture.cpp.in'),
                    '-o', str(binary)], check=True)
    cases = ('wake-busy', 'wake-timeout', 'wake-retry', 'wake-scanning',
             'legacy-refresh', 'initial-mode', 'runtime-mode', 'idle-refresh')
    failures = sum(subprocess.run([str(binary), case]).returncode != 0 for case in cases)
    print(f'PianoDpu DDR gate: {len(cases)} scenarios, {failures} failures')
    raise SystemExit(bool(failures))
