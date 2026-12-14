#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the production per-surface fence pick and flip-time check with host IOKit doubles."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import ROOT, methods


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the display method from this Git revision')
    args = parser.parse_args()
    display = list(methods('package/NativeGopDisplay/NativeGopDisplay.cpp',
                           ['void NativeGopDisplay::pickSurfaceFence',
                            'void NativeGopDisplay::checkSurfaceFence'], args.revision))
    source_text = (subprocess.check_output(['git', 'show', f'{args.revision}:package/NativeGopDisplay/NativeGopDisplay.cpp'],
                                           cwd=ROOT, text=True)
                   if args.revision else (ROOT / 'package/NativeGopDisplay/NativeGopDisplay.cpp').read_text())
    for needle in (
        'check: early %llu (max distance %u) advanced %llu unknown %llu',
        'surface fence EARLY: swap %u picked %u later writer %u global-at-program %u',
        'checkSurfaceFence(job, gFlipTraceJob.swapID)',
    ):
        assert needle in source_text, f'NativeGopDisplay.cpp missing expected wiring: {needle}'
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'surface_fence.cpp'
        source.write_text('\n'.join(['#include "surface_fence_fixture.h"', *display]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', Path(__file__).resolve().parent, source, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
