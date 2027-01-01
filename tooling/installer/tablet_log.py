#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The installation environment's log for whoever has to find out what went wrong, as text without serial numbers, network names, addresses,
accounts and passwords (feedback.sanitize). bin/installer-log prints it: install.sh and install.cmd fetch it over the USB cable and save it
beside themselves. touch() is also part of the installer's own log, which goes to the ESP and with 提交反馈."""
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import feedback  # noqa: E402

LOG = '/run/piano/install.log'   # setup_server's, already without what this session was given
ABL = '/run/piano/abl-cmdline'
SERIAL = '/proc/device-tree/serial-number'
KERNEL = re.compile(r'(?i)nt36532|\bTHP\b|nvt-thp|panel_follower|input: ')
LINES = 60   # of each part


def _read(path, name, lines=LINES):
    """The end of the file NAME; where it is long, its first lines too."""
    try:
        text = path(name).read_bytes().replace(b'\0', b' ').decode(errors='replace').splitlines()
    except OSError as error:
        return [f'({error.strerror})']
    return text if len(text) <= lines else [*text[:lines // 3], '...', *text[lines // 3 - lines:]]


def dmesg():
    try:
        return subprocess.run(['dmesg'], capture_output=True, timeout=20).stdout.decode(errors='replace')
    except (OSError, subprocess.SubprocessError) as error:
        return f'THP lines not read: {error}'


def touch(path, kernel=None):
    """The touch screen: what touch.py and the page found, the controller's interrupts, the firmware, the kernel's lines."""
    names = [line.split('=', 1)[1].strip('"') for line in _read(path, '/proc/bus/input/devices', 400) if line.startswith('N: Name=')]
    try:
        spi = [' '.join(line.split()) for line in path('/proc/interrupts').read_text().splitlines() if re.search(r'\bspi\d+\.\d+$', line)]
    except OSError:
        spi = []
    page = [line for line in _read(path, '/run/piano/setup.log', 10000) if re.match(r'(touch|btn|mouse|kbd) ', line)]
    lines = [line for line in (dmesg() if kernel is None else kernel).splitlines() if KERNEL.search(line)]
    return '\n'.join(['TOUCH state: ' + ' '.join(_read(path, '/run/piano/touch-state')), *_read(path, '/run/piano/touch.log'),
                      'TOUCH firmware: ' + ('; '.join(_read(path, '/run/piano/firmware.log')) or 'all there'),
                      'TOUCH interrupts: ' + ('; '.join(spi) or '(none)'), 'TOUCH input devices: ' + ', '.join(names),
                      'TOUCH page: ' + '; '.join(page[-LINES:]), 'TOUCH kernel:', *(lines[-LINES:] or ['(no lines)'])])


def known(path):
    """feedback.sanitize's: the serial number under every name this environment has it by."""
    found = set(re.findall(r'serialno=([^\s"\']+)', ' '.join(_read(path, ABL) + _read(path, '/proc/cmdline'))))
    if path(SERIAL).is_file():
        found |= set(' '.join(_read(path, SERIAL)).split())
    return [(serial, '<SERIAL>') for serial in found]


def report(path):
    parts = [('uptime', _read(path, '/proc/uptime')), ('touch screen', [touch(path)]), ('installer', _read(path, LOG, 4000)),
             ('interface', _read(path, '/run/piano/setup.log'))]
    text = ''.join(f'==== {name}\n' + '\n'.join(lines) + '\n' for name, lines in parts)
    return feedback.sanitize(text, known(path))


if __name__ == '__main__':
    sys.stdout.write(report(Path))
