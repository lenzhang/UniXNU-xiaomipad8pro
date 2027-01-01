#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run NativeGopDisplay::swap_wait with host IOMobileFramebuffer doubles."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import TESTS, methods


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read swap_wait from this Git revision')
    args = parser.parse_args()
    swap_wait = methods('package/NativeGopDisplay/NativeGopDisplay.cpp',
                        ['bool NativeGopDisplay::swapActive_gated', 'void NativeGopDisplay::swapChanged_gated',
                         'IOReturn NativeGopDisplay::abort_swap_gated', 'IOReturn NativeGopDisplay::swap_complete_gated',
                         'void NativeGopDisplay::swapEdge_gated', 'IOReturn NativeGopDisplay::waitForSwap_gated',
                         'IOReturn NativeGopDisplay::swap_wait', 'IOReturn NativeGopDisplay::waitForSwap', 'void NativeGopDisplay::observeTickets',
                         'void NativeGopDisplay::dropHeldSwap_gated', 'void NativeGopDisplay::dropFailedSwaps_gated',
                         'gophold::Verdict NativeGopDisplay::holdDefers',
                         'void NativeGopDisplay::completeDisplaySwap_gated', 'void NativeGopDisplay::flushSwapInfo_gated',
                         'IOReturn NativeGopDisplay::dropSwap_gated', 'IOReturn NativeGopDisplay::notify_swap_done_gated'],
                        args.revision, optional=['void NativeGopDisplay::releaseUnshownLayers'])
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'gop_swap_wait_host.cpp'
        cases = (TESTS / 'gop_swap_wait_host.inc').read_text()
        source.write_text('\n'.join(['#include "swap_wait_fixture.h"', *swap_wait, cases]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', TESTS,
                        source, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
