#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the Bluetooth startup handlers with host substitutes for XNU and the worker."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = tests.parent


def function(source, name):
    # These top-level C definitions end with an unindented closing brace.
    match = re.search(rf'^[^\n]+\b{re.escape(name)}\b[^\n]*\n.*?^}}', source, re.M | re.S)
    if not match:
        raise ValueError(f'Missing definition of {name}')
    return match[0]


tty = (driver / 'QbtTty.c').read_text()
handlers = ('bt_tty_count', 'qbt_transport_request_on', 'bt_tty_ack_start', 'bt_tty_power_on',
            'bt_tty_boot_sysctl', 'bt_tty_power_on_sysctl', 'qbt_transport_set_park', 'qbt_transport_take_park_test',
            'bt_park_test_sysctl')
with tempfile.TemporaryDirectory(prefix='bt-sysctl-host-') as tmp:
    out = Path(tmp)
    (out / 'tty.inc').write_text('\n'.join(re.findall(r'^static (?:char bt_park_line|unsigned bt_park_due).*$', tty, re.M)) + '\n\n' +
                                '\n\n'.join(function(tty, name) for name in handlers) + '\n')
    binary = out / 'sysctl_host'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
                    '-I', str(out), '-I', str(driver), str(tests / 'sysctl_host.c'), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
