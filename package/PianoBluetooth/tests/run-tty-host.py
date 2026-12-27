#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the serial device's own read and ioctl code with host substitutes for XNU."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = tests.parent
tty = (driver / 'QbtTty.c').read_text()


def function(name):
    # These top-level C definitions end with an unindented closing brace.
    return re.search(rf'^[^\n]+\b{name}\([^\n]*\n.*?^}}', tty, re.M | re.S)[0]


names = ('bt_tty_wake_readers', 'bt_tty_flush_input', 'qbt_transport_receive', 'bt_tty_read', 'bt_tty_ioctl')
with tempfile.TemporaryDirectory(prefix='bt-tty-host-') as tmp:
    out = Path(tmp)
    (out / 'tty.inc').write_text('\n'.join(re.findall(r'^#define BT_(?:TIOC|FIO|IOSS)\w+ .*$', tty, re.M)) + '\n\n' +
                                 '\n\n'.join(map(function, names)) + '\n')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
                    '-I', str(out), '-I', str(driver), str(tests / 'tty_host.c'), '-o', str(out / 'tty_host')], check=True)
    subprocess.run([str(out / 'tty_host')], check=True)
