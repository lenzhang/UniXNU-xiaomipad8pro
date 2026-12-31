#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the production per-surface fence pick and flip-time check with host IOKit doubles."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import ROOT, methods

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the display method from this Git revision')
    parser.add_argument('--plain', action='store_true')
    args = parser.parse_args()
    source_text = (subprocess.check_output(['git', 'show', f'{args.revision}:package/NativeGopDisplay/NativeGopDisplay.cpp'], env=GIT_ENV,
                                           cwd=ROOT, text=True)
                   if args.revision else (ROOT / 'package/NativeGopDisplay/NativeGopDisplay.cpp').read_text())
    page = ['uint64_t NativeGopDisplay::surfacePage']
    display = list(methods('package/NativeGopDisplay/NativeGopDisplay.cpp',
                           [name for name in page if '\n' + name in source_text] +
                           ['static void scanoutEvent',
                            'static void __attribute__((noinline)) admitScanout',
                            'static void __attribute__((noinline)) endScanout',
                            'uint32_t NativeGopDisplay::querySurfaceFence',
                            'bool NativeGopDisplay::surfaceDiscarded',
                            'uint64_t NativeGopDisplay::pickSurfaceFence',
                            'bool NativeGopDisplay::checkSurfaceFence',
                            'gopfence::Acquire NativeGopDisplay::waitProducerFence',
                            'gopfence::Acquire NativeGopDisplay::waitJobFence'], args.revision))
    for needle in (
        'check: early %llu (max distance %llu) advanced %llu unknown %llu',
        'surface fence EARLY prevented: swap %u picked %llu later writer %llu global-at-program %llu',
        'checkSurfaceFence(job, gFlipTraceJob.swapID, picked, state.acquiredFence)',
        'waitJobFence(job, route == gopfence::Route::ordinary, acquireStarted)',
        'const auto acquire = waitDirectFallback(job)',
        'if (fJobDone)\n                fRelbufInfo = setProperty("SupportRelbufInfoCb", 1ULL, 32);',
    ):
        assert needle in source_text, f'NativeGopDisplay.cpp missing expected wiring: {needle}'
    # W-220: the admitted job's layers, after the roles and the cursor switch and while the layers hold them; never a swap's raw slots.
    def body(name):
        text = source_text[source_text.index(name):]
        return text[:text.index('\n}')]
    admit = body('void NativeGopDisplay::admitProgrammed(')
    call = admit.index('admitScanout(__atomic_load_n(&fGpu, __ATOMIC_ACQUIRE), fExternal, job, change);')
    assert admit.index('admitSwapInto(') < admit.index('IOLockUnlock(fCopyLock);') < call < admit.index('change.released')
    assert source_text.count('admitScanout(') == 2 and source_text.count('scanoutEvent(') == 4   # the functions and their only uses
    # What the display showed says nothing any more: a mode change, the display off or on (not the same state again), its head gone.
    end = 'endScanout(__atomic_load_n(&fGpu, __ATOMIC_ACQUIRE), fExternal);'
    power = body('void NativeGopDisplay::publishDisplayPower(')
    assert power.index('on == fPowerPublishedOn)\n        return;') < power.index(end) < power.index('if (!on)')
    for name in 'void NativeGopDisplay::commitDynamicMode(', 'bool NativeGopDisplay::clearDpFrames(':
        assert body(name).count(end) == 1, name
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
