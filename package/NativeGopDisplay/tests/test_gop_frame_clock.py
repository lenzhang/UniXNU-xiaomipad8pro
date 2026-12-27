#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The GPU's clock for the frames of two displays: the production display worker's wait and frame report, PianoA830's answer to it,
A830Fence's runs and A830Dcvs, on one simulated GPU."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import ROOT, methods

CORE = ROOT / 'package/PianoA830/adreno830'
GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
PARTS = ('A830Dcvs.cpp', 'A830PowerState.cpp', 'A830Recovery.cpp', 'A830Fence.cpp')


def source(path, revision):
    if revision:
        return subprocess.check_output(['git', 'show', f'{revision}:{path}'], cwd=ROOT, env=GIT_ENV, text=True)
    return (ROOT / path).read_text()


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the display and the board from this Git revision')
    parser.add_argument('--plain', action='store_true')
    args = parser.parse_args()
    path = 'package/NativeGopDisplay/NativeGopDisplay.cpp'
    display = list(methods(path, ['gopfence::Acquire NativeGopDisplay::waitJobFence'], args.revision,
                           optional=['uint32_t NativeGopDisplay::litHz', 'PianoGpuFrame NativeGopDisplay::beginFrame',
                                     'void NativeGopDisplay::endFrame']))
    board = source('package/PianoA830/board/PianoA830.cpp', args.revision)
    start = board.find('  if (functionName && functionName->isEqualTo(kPianoGpuFrameFunction)) {')
    answer = board[start:board.index('\n  }\n', start) + 4] if start >= 0 else ''
    if not args.revision:
        text = source(path, None)
        lease = text[text.index('bool NativeGopDisplay::runDirectJob('):]
        # A frame shown through a lease whose producer was done has no wait; it is the clock's all the same.
        assert (lease.index('if (deferFence && ready) {') < lease.index('beginFrame()') <
                lease.index('endFrame(frame, job.scanout[0].producer.issued)') < lease.index('directSourcesCurrent(job)'))
        assert text.count('__atomic_store_n(&sDisplays[fExternal], this') == 1 and 'arm && (fPhysical || cursorVblankEligible())' in text
    flags = [] if args.plain else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    cc = [os.environ.get('CC', 'cc'), '-std=c11', '-O1', *flags]
    cxx = [os.environ.get('CXX', 'c++'), '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', *flags]
    include = ['-I', str(Path(__file__).resolve().parent), '-I', str(CORE), '-I', str(CORE / 'tests'),
               '-I', str(CORE / 'platform/sm8750'), '-I', str(ROOT / 'package/include'),
               '-I', str(ROOT / 'package/PianoA830/kits/AdrenoPM4'), '-I', str(ROOT / 'package/PianoA830/board/tests/host-include')]
    with tempfile.TemporaryDirectory() as temp:
        main_cpp, tsens, binary = Path(temp) / 'frame_clock.cpp', Path(temp) / 'tsens.o', Path(temp) / 'frame_clock'
        main_cpp.write_text('\n'.join(['#include "frame_clock_fixture.h"', *display,
                                       'IOReturn PianoA830::callPlatformFunction(const OSSymbol *functionName, void *param1)', '{',
                                       '  (void)functionName, (void)param1;', answer, '  return kIOReturnUnsupported;', '}',
                                       '#include "frame_clock_scenes.inc"']))
        subprocess.run([*cc, *include, '-c', CORE / 'platform/sm8750/Sm8750Tsens.c', '-o', tsens], check=True)
        subprocess.run([*cxx, '-DADRENO830_HOST_TEST', '-DADRENO830_MACOS', *include, main_cpp,
                        *(CORE / part for part in PARTS), tsens, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
