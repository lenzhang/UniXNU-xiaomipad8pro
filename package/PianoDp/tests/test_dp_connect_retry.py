#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run PianoDp's connect pass and worker retry code with a virtual clock."""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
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


methods = section('void PianoDp::connectStream()', 'void PianoDp::handle(')
# The display's mode request, from the stream lock on.
set_mode = section('IOReturn PianoDp::callPlatformFunction(', '\n}\n').rpartition('    return kIOReturnSuccess;\n  }\n')[2]
port_pass = section('void PianoDp::portPass(', 'void PianoDp::runSurvey(')
state = section('  bool fRoute = false, fRefused = false;', '  const char *fLevelWhy')
setup = section('  if (fStreamLock) {\n    fAux = &aux;', '  static const PianoPortClient client')
work = section('    IOSimpleLockLock(fLock);\n    const bool pass = fPassWanted, awake', '    IOSimpleLockLock(fLock);\n    const bool pending = ')

with tempfile.TemporaryDirectory(prefix='dp-connect-retry-') as temporary:
    build = Path(temporary)
    root = driver.parent.parent
    subprocess.run([sys.executable, str(root / 'tooling/dp/dp-phy-tables.py'), 'header', str(root / 'data/dp'),
                    str(build / 'DpQmpTables.h')], check=True)
    (build / 'DpConnectMethods.inc').write_text(port_pass + methods)
    (build / 'DpSetMode.inc').write_text(set_mode + '\n')
    (build / 'DpWorkerSetup.inc').write_text(setup)
    (build / 'DpWorkerTick.inc').write_text(work)
    (build / 'DpWorkerState.inc').write_text(state)
    (build / 'DpConnectConstants.inc').write_text(
        section('const char *scanoutResultName(', '\n}', source) + '\n}\n'
        + '\n'.join(re.findall(r'^constexpr unsigned k(?:ConnectTries|ConnectRetryMs) = [^;]+;', source, re.MULTILINE)) + '\n')
    flags = ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror']
    if args.sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    binary = build / 'dp-connect-retry'
    includes = [driver, build, *(driver.parent / name for name in ('PianoDpu', 'PianoUsbHost', 'PianoDwc3', 'include'))]
    subprocess.run([*shlex.split(os.environ.get('CXX', 'c++')), *flags,
                    *[arg for directory in includes for arg in ('-I', str(directory))],
                    str(tests / 'dp_connect_retry_fixture.cpp'), '-o', str(binary)], check=True)
    cases = ('recovery', 'mixed', 'invalidation', 'new-ticket', 'terminal',
             'passes', 'sleep-pass', 'cut-short', 'late-route', 'live-switch', 'way',
             'observe', 'observe-timeout', 'refusal', 'publish', 'irq-retry', 'mode-switch', 'sound', 'display-sleep', 'display-unplug')
    failures = sum(subprocess.run([str(binary), case]).returncode != 0 for case in cases)
    print(f'PianoDp connect retry: {len(cases)} scenarios, {failures} failures')
    raise SystemExit(bool(failures))
