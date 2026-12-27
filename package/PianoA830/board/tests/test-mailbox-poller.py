#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The real mailbox server thread and doorbell of NativeAdrenoPublish.cpp against a request that comes between the server's last
look and its wait. The poller and noteMarker's doorbell branch are taken from the source as they are; only the kernel's locks,
clock and command runner are doubles. The cases: a ring in that interval, a ring blocked on the lock while the server goes to
sleep, a request without its ring, an empty queue, and repeated rings.

    python3 test-mailbox-poller.py [--package DIR]     DIR: another PianoA830 tree (the old one must fail)
"""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def body(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}\n', start) + 3]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--package', type=Path, default=HERE.parents[1])
    package = parser.parse_args().package.resolve()
    source = (package / 'adreno830/NativeAdrenoPublish.cpp').read_text()
    poller = body(source, 'void nativeAdrenoMailboxPoller(void *,wait_result_t)\n{')
    marker = body(source, 'static __attribute__((noinline)) IOReturn noteMarker(uint32_t value)\n{')
    start = marker.index('    if(value==NativeAdrenoMarkerDoorbell) {')
    doorbell = marker[start:marker.index('\n    }\n', start) + 7]
    text = (HERE / 'mailbox_poller_fixture.cpp.in').read_text()
    text = text.replace('@POLLER@', poller).replace('@DOORBELL@', doorbell)
    with tempfile.TemporaryDirectory() as work:
        cpp, binary = Path(work) / 'poller.cpp', Path(work) / 'poller'
        cpp.write_text(text)
        built = subprocess.run(['c++', '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', '-DADRENO830_MACOS',
                                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                '-I', str(package / 'board'), str(cpp), '-o', str(binary)], capture_output=True, text=True)
        if built.returncode:
            print(built.stderr[-4000:])
            return 1
        try:
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        except subprocess.TimeoutExpired:
            print('FAIL: timed out')
            return 1
        print((ran.stdout + ran.stderr).strip())
        return 1 if ran.returncode else 0


if __name__ == '__main__':
    sys.exit(main())
