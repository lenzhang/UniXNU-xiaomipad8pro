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
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix='dpu-dp-kernel-') as temporary:
    build = Path(temporary)
    # Replace the platform includes. Keep the provider and its public host-portable
    # declarations verbatim, including acquisition, release, and the panel queries.
    source = args.source.read_text()
    body = source[source.index('namespace pianodpu::dp {'):]
    (build / 'DpuDpKernel.inc').write_text(f'#line 1 "{args.source.name}"\n' + body)
    header = (driver / 'DpuDpKernel.h').read_text()
    (build / 'DpuDpKernelApi.inc').write_text(header[header.index('class OSObject;'):])
    flags = ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror']
    if args.sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    binary = build / 'dpu-dp-kernel'
    subprocess.run([*shlex.split(os.environ.get('CXX', 'c++')), *flags, '-I', str(driver), '-I', str(build),
                    str(tests / 'dpu_dp_kernel_fixture.cpp'), str(driver / 'DpuDpScanout.cpp'),
                    '-o', str(binary)], check=True)
    failures = 0
    for phase in ('after-yield', 'online'):
        for fault in ('gate', 'step', 'rpmh-read', 'third-vote'):
            result = subprocess.run([str(binary), phase, fault])
            failures += result.returncode != 0
    if failures:
        raise SystemExit(f'PianoDpu provider release: {failures}/8 scenarios failed')
    print('PianoDpu provider release: 8 scenarios, 0 failures')
