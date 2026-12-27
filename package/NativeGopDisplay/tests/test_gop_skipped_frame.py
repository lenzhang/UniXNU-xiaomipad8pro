#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A frame the copy thread skips is drawn by the next tick, and a movie it cannot read does not stop the desktop.

Runs the production skip, retry, video and row composition methods over a small panel in memory.
--revision runs the same cases on the methods of another Git revision."""

from argparse import ArgumentParser
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parents[2]
DRIVER = 'package/NativeGopDisplay/NativeGopDisplay.cpp'
METHODS = ['void NativeGopDisplay::noteJobFence(', 'bool NativeGopDisplay::panelFenceReady(',
           'bool NativeGopDisplay::gpuRetired(', 'bool NativeGopDisplay::runJob(',
           'bool NativeGopDisplay::directProducerReady(', 'bool NativeGopDisplay::directSourcesCurrent(',
           'bool NativeGopDisplay::skipChangedFrame(', 'bool NativeGopDisplay::runVideoJob(',
           'bool NativeGopDisplay::openVideo(', 'void NativeGopDisplay::composeBands(', 'bool NativeGopDisplay::compose(',
           'void NativeGopDisplay::queueRefresh(']
OPTIONAL = ['void NativeGopDisplay::leaveUndrawn(', 'void NativeGopDisplay::queueRetry(']

parser = ArgumentParser(description=__doc__)
parser.add_argument('--revision', help='read the production methods from this Git revision')
parser.add_argument('--case', type=int, default=-1, help='run only this case')
args = parser.parse_args()
driver = (subprocess.check_output(['git', 'show', f'{args.revision}:{DRIVER}'], cwd=ROOT, text=True, env=GIT_ENV)
          if args.revision else (ROOT / DRIVER).read_text())


def between(start, end, after=0):
    at = driver.index(start, after)
    return driver[at:driver.index(end, at)]


bodies = []
for method in METHODS + OPTIONAL:
    at = driver.find('\n' + method) + 1
    if not at:
        assert method in OPTIONAL, method
        continue
    bodies.append(driver[at:driver.index('\n}', at) + 2])
# The tick's retry, the end of a job on the copy thread, and the work loop's answer when no waiting swap is done.
retry = between("    // A swap's job left undrawn", '    // A thumbnail that is due')
loop = driver.index('void NativeGopDisplay::copyLoop()')
finish = between('        if ((signal || ', 'IOLockLock(fCopyLock);', loop)
action = driver.index('void NativeGopDisplay::jobDoneAction(')
done = (between('    const auto drawSkipped', '    if (display->fPhysical)', action) +
        between('    if (!display->completeInFlight())', '    display->swap_begin_gated();', action)
        .replace('!display->completeInFlight()', '!done'))   # done: a request in flight was on the panel
bodies.append('void NativeGopDisplay::retryTick()\n{\n    auto &refresh = fSwapTimeline->refresh;\n    refresh = {};\n' + retry + '}')
bodies.append('void NativeGopDisplay::finish(bool signal)\n{\n' + finish + '}')
bodies.append('void NativeGopDisplay::jobDone(bool done)\n{\n    auto *display = this;\n\n' + done + '}')
text = '\n'.join(bodies).replace('__asm__ volatile("dsb sy" ::: "memory");', ';')
# What drawJob answers for a desktop that changed under its flip: this source's own line.
held = 'false' if 'if (fSwapTimeline->frameHeld)\n        return false;' in driver else 'skipChangedFrame(job)'

with tempfile.TemporaryDirectory() as temp:
    source = Path(temp) / 'skipped_frame.cpp'
    source.write_text(f'#define HELD {held}\n#include "skipped_frame_fixture.h"\n{text}\n#include "skipped_frame_cases.h"\n')
    binary = source.with_suffix('')
    flags = shlex.split(os.environ.get('GOP_SKIP_CXXFLAGS', '-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'))
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *flags, '-I', TESTS,
                    source, '-o', binary], check=True)
    raise SystemExit(subprocess.run([binary, str(args.case)]).returncode)
