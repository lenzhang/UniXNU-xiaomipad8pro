#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link the actual WN8030 service paths with host-only I2C, GPIO and HID peers."""
from pathlib import Path
import os
import re
import subprocess
import sys

tests = Path(__file__).resolve().parent
root = tests.parent
out = Path(sys.argv[1]).resolve()
out.mkdir(parents=True, exist_ok=True)
source = (root / 'PianoKeyboard.cpp').read_text()


def between(first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


def method(name):
    heads = re.findall(r'^\w+ ' + re.escape(name) + r'\(.*\).*$', source, re.M)
    if len(heads) != 1:
        raise ValueError((name, heads))
    return between(heads[0], '\n}\n') + '\n}\n'


# The worker's wait on the shared TLMM event, without PianoIrq.h (the fixture holds the host pins and waiter).
irq = (root / 'CoverIrq.h').read_text()
irq = irq[irq.index('struct Earliest {'):irq.index('}  // namespace pianokeyboard')]

# Include the service's fields and prototypes too. Replace only the bus peer.
parts = [irq, between('struct Args {', 'uint32_t bootArg('), method('readArgs'), between('int ageS(', '\n') + '\n',
         method('PianoKeyboardHID::newReportDescriptor'),
         'struct PianoKeyboard : IOService {',
         between('  PianoKeyboardHID *fHid[2]', '\npublic:').replace('BitI2c fBus;', 'HostBus fBus;'),
         'void configure() {', between('  PointerConfig pc;', '  note("touchpad: %u dpi'),
         between('  fGate.configure(', '  note("power: piano-keyboard-blank'), '}',
         '~PianoKeyboard() { delete fHid[0]; delete fHid[1]; delete fMtHid; }', '};']
names = ('romWrite romRead powerOn loadFirmware step run hallOnly publish send sendMt acceptHall applyCover releaseAll blank unblank '
         'sendCommand sendAttachCommands coverAttached backlight readFrame touched liftTick dispatch authMessage authDo authTick').split()
for name in ['releaseTouch', 'releaseMt', 'sendKeys']:
    if 'PianoKeyboard::' + name + '(' in source:
        names.append(name)
parts.extend(method('PianoKeyboard::' + name) for name in names)
(out / 'continuity.inc').write_text('\n'.join(parts))
binary = out / 'continuity_host'
flags = ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if '--sanitize' in sys.argv else ['-O2']
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                *flags, '-I', str(root), '-I', str(out), str(tests / 'continuity_host.cpp'), '-o', str(binary)], check=True)
sys.exit(subprocess.run([str(binary)]).returncode)
