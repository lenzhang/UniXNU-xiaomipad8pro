#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
"""Run PianoDwc3.cpp's own system-sleep steps: the clocks go off after the halt and come back before the core is touched."""
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def main():
    tests = Path(__file__).resolve().parent
    package = tests.parent
    driver = (package / 'PianoDwc3.cpp').read_text()
    first = driver.index('void replayQscratch()\n{')
    with TemporaryDirectory(prefix='sleep-step-') as temp:
        Path(temp, 'step.inc').write_text(driver[first:driver.index('// Before the takeover: a system sleep', first)])
        first = driver.index('IOReturn PianoDwc3::setPowerState(')
        Path(temp, 'power.inc').write_text(driver[first:driver.index('\n}', first) + 2])
        binary = Path(temp, 'sleep_step_host')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=undefined', '-I', str(package), '-I', temp, str(tests / 'sleep_step_host.cpp'),
                        '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
