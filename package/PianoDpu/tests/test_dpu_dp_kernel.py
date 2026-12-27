#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the actual DPU DP provider with host substitutes for kernel and hardware I/O."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = tests.parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=driver / 'DpuDpKernel.cpp')
parser.add_argument('--sanitize', action='store_true')
parser.add_argument('--case', choices=('session', 'release', 'bandwidth'))
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix='dpu-dp-kernel-') as temporary:
    build = Path(temporary)
    # Replace the platform includes. Keep the provider and its public host-portable
    # declarations verbatim, including the session, the resources and the panel queries.
    source = args.source.read_text()
    body = source[source.index('namespace pianodpu::dp {'):]
    (build / 'DpuDpKernel.inc').write_text(f'#line 1 "{args.source.name}"\n' + body)
    header = (driver / 'DpuDpKernel.h').read_text()
    (build / 'DpuDpKernelApi.inc').write_text(header[header.index('class OSObject;'):])
    flags = ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror']
    if args.sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    binary = build / 'dpu-dp-kernel'
    subprocess.run([*shlex.split(os.environ.get('CXX', 'c++')), *flags, '-I', str(driver), '-I', str(driver.parent), '-I', str(build),
                    str(tests / 'dpu_dp_kernel_fixture.cpp'),
                    '-o', str(binary)], check=True)
    groups = {
        'session': [('session', scenario) for scenario in ('life', 'clock', 'failures')],
        'release': [('release', fault) for fault in ('gate', 'step', 'rpmh-read', 'third-vote')],
        'bandwidth': [('bandwidth', operation) for operation in ('raise', 'panel-vote', 'restore')],
    }
    failed = False
    for name, cases in groups.items():
        if args.case and args.case != name:
            continue
        failures = sum(subprocess.run([str(binary), *case]).returncode != 0 for case in cases)
        print(f'PianoDpu {name}: {len(cases)} scenarios, {failures} failures')
        failed |= bool(failures)
    raise SystemExit(failed)
