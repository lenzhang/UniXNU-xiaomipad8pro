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
    parser.add_argument('--plain', action='store_true')
    args = parser.parse_args()
    display = list(methods('package/NativeGopDisplay/NativeGopDisplay.cpp',
                           ['static void __attribute__((noinline)) showSurfaces',
                            'uint32_t NativeGopDisplay::querySurfaceFence',
                            'uint64_t NativeGopDisplay::pickSurfaceFence',
                            'bool NativeGopDisplay::checkSurfaceFence',
                            'gopfence::Acquire NativeGopDisplay::waitProducerFence',
                            'gopfence::Acquire NativeGopDisplay::waitJobFence'], args.revision))
    source_text = (subprocess.check_output(['git', 'show', f'{args.revision}:package/NativeGopDisplay/NativeGopDisplay.cpp'],
                                           cwd=ROOT, text=True)
                   if args.revision else (ROOT / 'package/NativeGopDisplay/NativeGopDisplay.cpp').read_text())
    for needle in (
        'check: early %llu (max distance %llu) advanced %llu unknown %llu',
        'surface fence EARLY prevented: swap %u picked %llu later writer %llu global-at-program %llu',
        'checkSurfaceFence(job, gFlipTraceJob.swapID, picked, state.acquiredFence)',
        'waitJobFence(job, route == gopfence::Route::ordinary, acquireStarted)',
        'const auto acquire = waitDirectFallback(job)',
        'if (fFrameInfoMode && fJobDone)',
    ):
        assert needle in source_text, f'NativeGopDisplay.cpp missing expected wiring: {needle}'
    # W-220: the swap's own layers, while the swap still holds them, and not again for a cursor that only moved.
    program = source_text[source_text.index('void NativeGopDisplay::program_hardware_gated('):]
    program = program[:program.index('\n}')]
    show = program.index('if (!cursorPositionOnly)   // the same surfaces at another place otherwise\n'
                         '        showSurfaces(__atomic_load_n(&fGpu, __ATOMIC_ACQUIRE), layers);')
    assert program.index('layers.surface[layer] = ') < show < program.index('prepareProgrammed(')
    flags = [] if args.plain else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'surface_fence.cpp'
        source.write_text('\n'.join(['#include "surface_fence_fixture.h"', *display]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        *flags, '-I', Path(__file__).resolve().parent, source, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
