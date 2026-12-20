#!/usr/bin/env python3
"""Run the kernel's producer and the driver's waiter and pump against a virtual clock."""
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def between(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def main():
    tests = Path(__file__).resolve().parent
    package = tests.parent
    root = package.parents[1]
    patch = (root / 'patches/k27/0171-k27-piano-usb-console-log-wake.patch').read_text()
    additions = '\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+') and not line.startswith('+++'))
    waiter = (package.parent / 'common/PianoIrq.h').read_text()
    driver = (package / 'PianoDwc3.cpp').read_text()
    producer = between(additions, 'uint32_t piano_usb_wake_generation', '\n\tpiano_usb_log_written(PIANO_USB_LOG_PSTORE);')
    with TemporaryDirectory(prefix='usb-log-wake-') as temp:
        temp = Path(temp)
        (temp / 'producer.inc').write_text(producer)
        (temp / 'waiter.inc').write_text(between(waiter, 'inline uint32_t generation(', 'struct Waiter {'))
        (temp / 'pump.inc').write_text(between(driver, 'struct LogPumpResult {', '// ---------'))
        binary = temp / 'log_wake_host'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
                        '-I', str(package), '-I', str(temp), str(tests / 'log_wake_host.cpp'),
                        '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
