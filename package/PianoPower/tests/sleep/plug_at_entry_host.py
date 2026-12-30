#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A plug on the way into sleep cancels that sleep: the driver's own functions, cut out of PianoPower.cpp. Host only.

    python3 -B package/PianoPower/tests/sleep/plug_at_entry_host.py [TREE]

TREE: the source tree to test (default: this one). A tree from before the rule fails the measured case."""
import pathlib
import subprocess
import sys
import tempfile

here = pathlib.Path(__file__).resolve()
tree = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else here.parents[4])
pkg = tree / 'package/PianoPower'
driver = (pkg / 'PianoPower.cpp').read_text()
link = (pkg / 'ChargeLink.h').read_text()


def method(name, required=True):
    head = 'void PianoPower::' + name + '('
    if head not in driver:
        assert not required, name
        return ''
    start = driver.index(head)
    return driver[start:driver.index('\n}\n', start) + 3]


handover = link[link.index('class SleepHandover {'):]
handover = handover[:handover.index('\n};\n') + 4]
entry = method('plugAtSleepEntry', required=False)
methods = method('debounceExternal') + entry + method('wakeOnPlug')
declare = 'void plugAtSleepEntry(const char *edge); uint32_t fWopEntryAsked = 0;' if entry else ''

with tempfile.TemporaryDirectory() as tmp:
    tmp = pathlib.Path(tmp)
    (tmp / 'handover.inc').write_text(handover)
    (tmp / 'declare.inc').write_text(declare)
    (tmp / 'methods.inc').write_text(methods)
    flags = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
             '-I', str(tmp), '-I', str(pkg)]
    subprocess.run(['cc', '-std=c11', *flags, '-c', str(pkg / 'AcDebounce.c'), '-o', str(tmp / 'ac.o')], check=True)
    subprocess.run(['c++', '-std=c++20', *flags, str(here.with_name('plug_at_entry_host.cpp')), str(tmp / 'ac.o'),
                    '-o', str(tmp / 'host')], check=True)
    sys.exit(subprocess.run([str(tmp / 'host')]).returncode)
