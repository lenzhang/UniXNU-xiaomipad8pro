#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the production worker and driver methods with host-only I/O stand-ins."""
import re
import subprocess
import sys
from pathlib import Path


def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


def extract(pkg, out):
    driver = (pkg / 'PianoTouch.cpp').read_text()
    model = (pkg / 'tests/touch_host.cpp').read_text()
    (out / 'chip.inc').write_text(section(model, 'struct ChipModel {', '// The whole-transfer bus') +
                                  section(model, 'std::vector<uint8_t> syntheticImage(', 'struct Rig {'))
    # Keep all fields, signatures and bodies verbatim. Host access replaces only
    # the OS metaclass boilerplate and the public IOKit override declarations.
    fields = section(driver, '  enum class BusKind', '\npublic:')
    (out / 'fields.inc').write_text(fields)
    (out / 'wait.inc').write_text(section(driver, 'void seDelay(', 'uint32_t smmuRead('))
    (out / 'args.inc').write_text(section(driver, 'struct Args {', 'uint32_t bootArg('))
    current = '#include "TouchWorker.inc"' in driver
    names = ['step', 'busXfer', 'identify', 'firmware', 'startScanning', 'frame', 'contacts',
             'touches', 'lost', 'cancelTouches', 'penCalibrate', 'penStep', 'penFrame', 'penHere', 'penPass', 'penGone', 'penRestart',
             'flushReleases', 'waitParked', 'deliverNative', 'deliverTrackpad', 'publishTrackpad',
             'switchTouchModeLocked', 'publishTouchMode', 'setTouchMode', 'nativeSwitch',
             'nativeCheck', 'touchAccepting', 'inputQuiescing', 'wakeWorker', 'park', 'burst',
             'stats', 'watchEventServices', 'eventServicePublished', 'publishNative', 'freeFrameBuffers']
    methods = [section(driver, 'TrackConfig trackConfig()', 'void note('),
               section(driver, 'static const char *command(', 'bool PianoTouch::startScanning()')]
    if current:
        names += ['halfRate', 'takeNumbers']
        methods += ['#include "TouchDisplay.inc"', '#include "TouchWorker.inc"', '#include "TouchRelease.inc"']
    else:
        names += ['run', 'latchIrq', 'clearLatch', 'armIrq', 'serve', 'displayKick', 'displayState',
                  'nativeDeferred', 'restart', 'powerStep']
        methods += [section(driver, 'bool panelDisplayUuid(', '}  // namespace')]
    for name in names:
        matches = re.findall(r'^[\w:]+ PianoTouch::' + name + r'\([^\n]*\n\{\n.*?^\}', driver, re.S | re.M)
        if len(matches) != 1:
            raise ValueError(name)
        methods.append(matches[0])
    (out / 'caller.inc').write_text('\n'.join(methods) + '\n')
    return current


def main():
    tests = Path(__file__).resolve().parent
    pkg = Path(sys.argv[1]).resolve()
    out = Path(sys.argv[2]).resolve()
    out.mkdir(exist_ok=True, parents=True)
    current = extract(pkg, out)
    for header in ['IOKit/IOService', 'IOKit/IOLib', 'IOKit/IOLocks', 'IOKit/IOMessage',
                   'libkern/c++/OSBoolean', 'libkern/c++/OSNumber', 'libkern/c++/OSString']:
        path = out / (header + '.h')
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text('#include "n52_display_fixture.h"\n')
    flags = ['-Wall', '-Wextra', '-Werror', '-O0', '-fsanitize=address,undefined',
             '-fno-omit-frame-pointer', '-fno-sanitize-recover=all']
    c = ['clang', '-std=c11', *flags]
    cpp = ['clang++', '-std=c++20', *flags, '-I', str(out), '-I', str(pkg), '-I', str(tests),
           '-I', str(pkg.parent / 'include'), '-DN52_CURRENT=' + str(int(current))]
    def run(*args):
        subprocess.run(list(args), check=True, cwd=out)
    run(*c, '-c', pkg / 'GeniSpi.c', '-o', 'geni.o')
    run(*cpp, tests / 'n52_replay.cpp', 'geni.o', '-o', 'replay')
    # The scenarios after the 16th simulate seconds to minutes of frames: one process each, at the same time.
    parts = [('0', '16')] + [(str(n), str(n + 1)) for n in range(16, 26)] + [('26',)]
    running = [subprocess.Popen(['./replay', *part], cwd=out) for part in parts] if current else []
    if not current:
        run('./replay')
    if any([process.wait() for process in running]):
        raise SystemExit('replay failed')
    if current:
        for name in ['n52_spi_timing', 'n52_display', 'n52_wake']:
            run(*cpp, tests / (name + '.cpp'), '-o', name)
            run('./' + name)
        run(*c, tests / 'n52_transfer.c', 'geni.o', '-o', 'transfer')
        run('./transfer')


if __name__ == '__main__':
    main()
