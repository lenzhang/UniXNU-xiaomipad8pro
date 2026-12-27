#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the USB thread's event service with a working interrupt, one that stops, and one ArmCpu refuses: the debug shell answers either way."""
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

LINE_IS_MASKED = False


def between(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def main():
    tests = Path(__file__).resolve().parent
    package = tests.parent
    line = (package.parent / 'common/UsbCompletionIrq.h').read_text()
    driver = (package / 'PianoDwc3.cpp').read_text()
    loop = driver[driver.index('void usbThread('):]
    parts = {
        'line.inc': between(line, 'class UsbCompletionLine {', '#endif'),
        'interrupt.inc': between(driver, 'void coreInterrupt()\n{', 'void clearDomainSession()'),
        'service.inc': between(loop, '    // Kicks and housekeeping never consume', '    // A real SET_CONFIGURATION ends'),
        'wait.inc': between(loop, '    const uint64_t now = ns / 1000000;', '    wakes.count('),
    }
    with TemporaryDirectory(prefix='completion-loop-') as temp:
        for name, text in parts.items():
            Path(temp, name).write_text(text)
        binary = Path(temp, 'completion_loop_host')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=undefined', *(['-DLINE_IS_MASKED'] if LINE_IS_MASKED else []),
                        '-I', str(package), '-I', temp, str(tests / 'completion_loop_host.cpp'), str(package / 'UsbIdentity.cpp'),
                        '-o', str(binary)], check=True)
        for route in ('delivered', 'silent', 'refused'):
            subprocess.run([str(binary), route], check=True)


if __name__ == '__main__':
    main()
