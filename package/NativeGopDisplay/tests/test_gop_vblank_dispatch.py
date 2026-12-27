#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run production vblank dispatch and timed-present methods with host IOKit doubles."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parents[2]


def methods(path, signatures, revision, optional=()):
    if revision:
        source = subprocess.check_output(['git', 'show', f'{revision}:{path}'], env=GIT_ENV, cwd=ROOT, text=True)
    else:
        source = (ROOT / path).read_text()
    for signature in (*signatures, *optional):
        start = source.find('\n' + signature + '(') + 1
        if not start and signature in optional:
            continue
        if not start:
            raise ValueError(f'{path}: missing {signature}')
        end = source.index('\n}', start) + 2
        yield source[start:end]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read production methods from this Git revision')
    parser.add_argument('--mutate-idle-window', action='store_true', help='restore the 66-frame idle window')
    parser.add_argument('--case', help='run only one named regression case in the extracted binary')
    args = parser.parse_args()
    dispatch = methods('package/PianoDpu/PianoDpu.cpp', ['IOReturn PianoDpu::callPlatformFunction'], args.revision)
    client = methods('package/PianoDpu/DpuFlip.cpp',
                     ['uint32_t vblankClientBits', 'void fireVblankClients', 'bool vblankFunction'], args.revision)
    *display, swap_begin = methods(
        'package/NativeGopDisplay/NativeGopDisplay.cpp',
        ['bool NativeGopDisplay::vblankArm', 'void NativeGopDisplay::vblankTick',
         'void NativeGopDisplay::vblankIrqFired', 'void __attribute__((noinline)) NativeGopDisplay::traceVsync', 'bool NativeGopDisplay::deferTimedPresent',
         'void NativeGopDisplay::vblFired', 'void NativeGopDisplay::publishDisplayPower',
         'IOReturn NativeGopDisplay::swap_complete_gated', 'void NativeGopDisplay::swapEdge_gated',
         'void NativeGopDisplay::completeDisplaySwap_gated',
         'bool NativeGopDisplay::swapActive_gated', 'IOReturn NativeGopDisplay::waitForSwap_gated',
         'IOReturn NativeGopDisplay::swap_begin_gated'], args.revision)
    eligibility = methods('package/NativeGopDisplay/NativeGopDisplay.cpp', [], args.revision,
                          optional=['bool NativeGopDisplay::timedVblankEligible'])
    cursor_phase = list(methods('package/NativeGopDisplay/NativeGopDisplay.cpp', [], args.revision,
                                optional=['bool NativeGopDisplay::cursorVblankEligible',
                                          'void NativeGopDisplay::observeVblankStamp_gated']))
    mode = list(methods('package/NativeGopDisplay/NativeGopDisplay.cpp', [], args.revision,
                        optional=['IOReturn NativeGopDisplay::applyDynamicMode',
                                  'void NativeGopDisplay::commitDynamicMode']))
    hotplug = list(methods('package/NativeGopDisplay/NativeGopDisplay.cpp', [], args.revision,
                           optional=['void NativeGopDisplay::dpHeadChanged']))
    # Run the production power/dark prologue and drain call, the period line with
    # its counters, then the production VBL scheduling tail. Only queue admission
    # and the rest of the diagnostic block are fixture code; the dark early return
    # and debt decrement are production.
    prologue = swap_begin.split('    // The refresh countdown', 1)[0]
    _, schedule = swap_begin.split('    // D6: no tick', 1)
    report = swap_begin.split('    // About every 10 s while swaps arrive', 1)[1].split('        if (fDamageMode) {', 1)[0]
    begin = prologue + '    // About every 10 s while swaps arrive' + report + '''    }
    (void)frames;
    (void)pacedWake;
    (void)waitingForTime;
    (void)waitingForHold;
    if (runScheduler)
        return scheduleVblank();
    return kIOReturnSuccess;
}
'''
    scheduler = 'IOReturn NativeGopDisplay::scheduleVblank()\n{\n    const uint64_t pacedWake = 0, frames = fFrames;\n    const bool waitingForTime = false, waitingForHold = false;\n    // D6: no tick' + schedule
    if args.mutate_idle_window:
        scheduler = scheduler.replace('goptimed::VblankPhase::kIdleFrames', '(goptimed::VblankPhase::kSpanFrames + 2)')
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'vblank_dispatch.cpp'
        source.write_text('\n'.join([f'#define HAS_DP_HEAD_WATCH {int(bool(hotplug))}',
                                     f'#define HAS_CURSOR_VBLANK {int(bool(cursor_phase))}',
                                     f'#define HAS_DYNAMIC_MODE {int(len(mode) == 2)}',
                                     '#include "vblank_dispatch_fixture.h"', *dispatch, *client, *display,
                                     *eligibility, *cursor_phase, *mode, *hotplug, begin, scheduler]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', TESTS,
                        source, '-o', binary], check=True)
        command = [binary] + ([args.case] if args.case else [])
        return subprocess.run(command).returncode


if __name__ == '__main__':
    raise SystemExit(main())
