#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run PianoDp's connect pass and worker retry code with a virtual clock."""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = tests.parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=driver / 'PianoDp.cpp')
parser.add_argument('--sanitize', action='store_true')
args = parser.parse_args()

source = args.source.read_text()


def section(start, end, body=source):
    offset = body.index(start)
    return body[offset:body.index(end, offset + len(start))]


methods = section('void PianoDp::connectStream()', 'bool PianoDp::trainLink(')
setup = section('  if (fStreamLock) {\n    fAux = &aux;', '  static const PianoPortClient client')
work = section('    if (fStreamLock) IOLockLock(fStreamLock);\n    uint32_t lostGeneration;',
               '    if (fSleep.takeAck()) {')
wait = section('    uint64_t wakeDue = restoreDue', '    IOSimpleLockLock(fLock);')

with tempfile.TemporaryDirectory(prefix='dp-connect-retry-') as temporary:
    build = Path(temporary)
    (build / 'DpConnectMethods.inc').write_text(methods)
    (build / 'DpWorkerSetup.inc').write_text(setup)
    (build / 'DpWorkerTick.inc').write_text(work + wait)
    (build / 'DpConnectConstants.inc').write_text(
        section('const char *scanoutResultName(', '\n}', source) + '\n}\n'
        + '\n'.join(re.findall(r'^constexpr unsigned k(?:ConnectTries|ResourceRetries) = [^;]+;', source, re.MULTILINE)) + '\n'
        + re.search(r'^  constexpr unsigned kRestoreRetries = [^;]+;', source, re.MULTILINE)[0] + '\n')
    flags = ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror']
    if args.sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    binary = build / 'dp-connect-retry'
    subprocess.run([*shlex.split(os.environ.get('CXX', 'c++')), *flags,
                    '-I', str(driver), '-I', str(driver.parent / 'PianoDpu'), '-I', str(build),
                    str(tests / 'dp_connect_retry_fixture.cpp'), str(driver.parent / 'PianoDpu' / 'DpuDpScanout.cpp'),
                    '-o', str(binary)], check=True)
    cases = ('recovery', 'exhaustion', 'mixed', 'invalidation', 'new-ticket', 'terminal', 'observe', 'observe-timeout', 'refusal')
    failures = sum(subprocess.run([str(binary), case]).returncode != 0 for case in cases)
    print(f'PianoDp connect retry: {len(cases)} scenarios, {failures} failures')
    raise SystemExit(bool(failures))
