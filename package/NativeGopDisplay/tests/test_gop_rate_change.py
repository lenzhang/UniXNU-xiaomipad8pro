#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the driver's swap queue over changes of the refresh rate with a model of WindowServer: no surface is drawn on the panel (W-457)."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import TESTS, methods

DISPLAY = 'package/NativeGopDisplay/NativeGopDisplay.cpp'


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the display methods from this Git revision')
    parser.add_argument('--driver', type=Path, help='read the display methods from this file')
    parser.add_argument('--case', choices=('changes', 'in-flight', 'bounds'))
    args = parser.parse_args()
    driver = list(methods(args.driver.resolve() if args.driver else DISPLAY, [
        'bool NativeGopDisplay::clean_queue_gated', 'bool NativeGopDisplay::swapActive_gated',
        'void NativeGopDisplay::swapChanged_gated', 'IOReturn NativeGopDisplay::dropSwap_gated',
        'IOReturn NativeGopDisplay::swap_complete_gated', 'IOReturn NativeGopDisplay::waitForSwap_gated',
        'IOReturn NativeGopDisplay::swap_submit', 'void NativeGopDisplay::commitDynamicMode'], args.revision,
        optional=['void __attribute__((noinline)) NativeGopDisplay::traceDrop']))
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'gop_rate_change.cpp'
        source.write_text('\n'.join(['#include "rate_change_fixture.h"', '#include <string_view>', *driver,
                                     (TESTS / 'rate_change_cases.inc').read_text()]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', '-I', TESTS, source, '-o', binary], check=True)
        return subprocess.run([binary, *([args.case] if args.case else [])],
                              env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}).returncode


if __name__ == '__main__':
    raise SystemExit(main())
