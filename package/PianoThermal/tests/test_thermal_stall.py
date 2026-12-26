#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run thermal_stall.cpp: the thermal thread stops at every place of a pass, with a die that heats as the recorded ones.

  test_thermal_stall.py [SCENE [PLACE]] [-v]   the scenes on this tree (PIANO_THERMAL_HOST_SANITIZE=1: with ASan and UBSan)
  test_thermal_stall.py --source DIR           on another copy of package/PianoThermal (a tag's, to see it fail there)
  test_thermal_stall.py --mutants              one fault at a time in the watch; every one must fail
"""
import argparse
import concurrent.futures
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

TESTS = Path(__file__).resolve().parent
THERMAL = TESTS.parent
PACKAGE = THERMAL.parent
JOBS = 4   # each scene has two children of its own at a time

# One fault each: the file, its text, the faulty text, and a scene that must notice (its number, or its name's beginning).
D, W, C, H = 'PianoThermal.cpp', 'StallWatch.inc', 'SchedulerCallbacks.inc', 'StallWatch.h'
MUTANTS = {
    'nobody looks': (C, 'if (gStall.late(stamp)) stallLook(stamp);', '', '0'),
    'a limit of 300 ms under load': (H, 'kLimitMs[kPaces] = {0, 2000, 150, 75}', 'kLimitMs[kPaces] = {0, 2000, 300, 75}', '0'),
    'a limit of 50 ms under load': (H, 'kLimitMs[kPaces] = {0, 2000, 150, 75}', 'kLimitMs[kPaces] = {0, 2000, 50, 75}', '-3'),
    'no look before the limit once hot': (H, 'Pace(i) == Pace::hot ? ms * kPeekMs : limit_[i]', 'limit_[i]', '43 44'),
    'the load event does not bring the limit forward': (C, '      gStall.pull(stamp, stall::Pace::load);\n', '', 'eight loops, 0 ms'),
    'one cluster only': (W, 'if (over) for (auto &ds : gScheduler->domains) done &= stallHold(ds, ds.safe, stamp);',
                         'if (over) done &= stallHold(gScheduler->domains[0], gScheduler->domains[0].safe, stamp);', '0'),
    'the callbacks go on above the held level': (W, 'if (ds.policy.enabled) ds.policy.ceiling = cap;', '', '3'),
    'no cut at 115 C': (W, 'heat == Heat::cut ? 0 : ds.safe', 'ds.safe', 'the 115 C'),
    'no halt at 125 C': (W, '    haltSystem();\n', '', 'the 115 C'),
    'no wake-up': (W, '  if (gStallCall) thread_call_enter(gStallCall);\n', '', 'eight loops at the trip, back'),
    'the watch follows the thread into the sensors': (W, 'inSensors || gStallLooking.blind()', 'gStallLooking.blind()', '2'),
    'a request in flight is not looked at': (W, '  if (ds.wanted < to) to = ds.wanted;\n', '', '24 50 51'),
    'a mailbox request is not looked at again': (D, 'if (ds.held.on && want > ds.held.level) {   // taken', 'if (false) {   // taken', '2'),
    'a FastChannel write over a held level': (D, '    if (ds.held.on && want > ds.held.level) want = ds.held.level;\n    sent =', '    sent =', 'a pass that raises'),
    'the clusters come back without a reading': (D, 'if (ds.held.on && cool && sweepAt_ > ds.held.at) ds.held = {};', 'ds.held = {};', '2'),
    'the clusters never come back': (D, 'if (ds.held.on && cool && sweepAt_ > ds.held.at) ds.held = {};', '', '0'),
    'a held level is not adopted': (D, '  readback_[d].accepted(ds.current, now);\n  governor_[d].setLevel(ds.current);\n  if (set_[d]', '  if (set_[d]', '2 3'),
    'stalled time is booked as work': (D, 'uint64_t thread_get_runtime_self(void);', 'uint64_t thread_get_runtime_self(void);\n#define thread_get_runtime_self() mach_absolute_time()', '0'),
}

# The two register accesses and the FastChannel store report to the model; nothing else of the driver's text is touched.
HOOKS = {
    'PianoThermal.cpp': [
        ('  uint32_t v;\n  __asm__ volatile("ldr %w0, [%1]"', '  uint32_t v;\n  hostTouch(hostSensor(a) ? "sensor" : "register", 300);\n  __asm__ volatile("ldr %w0, [%1]"'),
        ('uint32_t v) { __asm__ volatile("str %w0, [%1]"', 'uint32_t v) { hostTouch("register", 300); __asm__ volatile("str %w0, [%1]"'),
    ],
    'Scmi.h': [('  *fc.chan = d.levels[index].key;\n', '  *fc.chan = d.levels[index].key;\n  hostFcWrite(fc.chan);\n')],
}

POWER = '''#pragma once
#include "PianoDarkIdle.h"
namespace pianopower {
enum : unsigned long { kOff = 0, kOn = 1 };
constexpr IOReturn kAckNow = 0;
inline IOReturn join(IOService *) { return 0; }
struct DarkIdle {   // the display stays lit
  template <class F> bool start(uint32_t, F, void *) { return true; }
  pianodark::Action next() const { return pianodark::Action::none; }
  bool enterBegin() { return false; }
  bool enterEnd() { return false; }
  void leaveDone() {}
  void value(uint32_t) {}
  void did(const char *, ...) {}
};
}
'''
FOLLOW = '''#pragma once
namespace pianodisplay { struct Follow { void start(void *, void *) {} bool dark() const { return false; } }; }
'''


def build(source, out, flags):
    """The harness around the sources in `source`; the compiler's result."""
    tree = out / 'package'
    tree.mkdir()
    for entry in PACKAGE.iterdir():
        if entry.name not in ('PianoThermal', 'include'):
            (tree / entry.name).symlink_to(entry)
    shutil.copytree(PACKAGE / 'include', tree / 'include')
    shutil.copytree(source, tree / 'PianoThermal')
    (tree / 'include/PianoPowerContract.h').write_text(POWER)
    (tree / 'include/PianoDisplayFollow.h').write_text(FOLLOW)
    thermal = tree / 'PianoThermal'
    for name, edits in HOOKS.items():
        text = (thermal / name).read_text()
        for old, new in edits:
            if text.count(old) != 1:
                sys.exit(f'{name}: {text.count(old)} places of {old!r}')
            text = text.replace(old, new)
        (thermal / name).write_text(text)
    # an empty file for every kernel header; thermal_stall_kernel.h has the names
    names = set()
    for path in [*thermal.glob('*.h'), thermal / 'PianoThermal.cpp', *(tree / 'include').glob('*.h')]:
        names |= set(re.findall(r'#include <((?:IOKit|libkern|kern|mach|machine|pexpert|sys)/[^>]+)>', path.read_text()))
    for name in names - {'sys/errno.h'}:
        (out / 'shim' / name).parent.mkdir(parents=True, exist_ok=True)
        (out / 'shim' / name).write_text('')
    command = shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++20', '-O1', '-g', '-w', '-Dprivate=public', *flags]
    if (thermal / 'StallWatch.h').exists():
        command.append('-DSTALL_WATCH')
    command += ['-iquote', thermal, '-I', out / 'shim', '-I', tree / 'include', '-I', TESTS, TESTS / 'thermal_stall.cpp', '-o', out / 'thermal_stall']
    return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def run(binary, scenes, verbose=()):
    """The scenes in processes of their own, JOBS at a time; their output in order, and the numbers of those that failed."""
    with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
        done = list(pool.map(lambda n: subprocess.run([binary, *n, *verbose], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True), scenes))
    text = '\n'.join('\n'.join(r.stdout.rstrip().split('\n')[:-1]) for r in done)
    return text, [n[0] for n, r in zip(scenes, done) if r.returncode]


def mutant(name, names):
    """The scenes that notice one fault; None when it does not apply or build."""
    file, old, new, by = MUTANTS[name]
    with tempfile.TemporaryDirectory(prefix='thermal-stall-mutant-') as temp:
        source = Path(temp) / 'source'
        shutil.copytree(THERMAL, source)
        text = (source / file).read_text()
        if text.count(old) != 1:
            return f'DOES NOT APPLY ({text.count(old)} places)'
        (source / file).write_text(text.replace(old, new))
        (Path(temp) / 'out').mkdir()
        built = build(source, Path(temp) / 'out', [])
        if built.returncode:
            return 'DOES NOT BUILD ' + built.stdout[:600]
        numbers = by.split() if re.fullmatch(r'[\d\- ]+', by) else [str(next(i for i, n in enumerate(names) if n.startswith(by)))]
        numbers = [str(int(n) + len(names) if int(n) < 0 else n) for n in numbers]
        for n in numbers:
            r = subprocess.run([Path(temp) / 'out/thermal_stall', n], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if r.returncode:
                return None
        return 'NOT NOTICED by ' + ' '.join(numbers)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('scene', nargs='*')
    parser.add_argument('-v', action='store_true')
    parser.add_argument('--source', type=Path, default=THERMAL)
    parser.add_argument('--mutants', action='store_true')
    options = parser.parse_args()
    flags = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if os.environ.get('PIANO_THERMAL_HOST_SANITIZE') == '1' else []
    with tempfile.TemporaryDirectory(prefix='thermal-stall-') as temp:
        built = build(options.source, Path(temp), flags)
        if built.returncode:
            print(built.stdout[:12000])
            return 1
        binary = Path(temp) / 'thermal_stall'
        names = subprocess.run([binary, '--names'], stdout=subprocess.PIPE, text=True, check=True).stdout.rstrip().split('\n')
        if options.mutants:
            with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
                missed = list(pool.map(lambda name: mutant(name, names), MUTANTS))
            for name, why in zip(MUTANTS, missed):
                print(f'  {name}: {why or "noticed"}')
            bad = sum(why is not None for why in missed)
            print(f'thermal_stall: {len(MUTANTS)} faults, ' + (f'{bad} NOT NOTICED' if bad else 'all noticed'))
            return 1 if bad else 0
        scenes = [options.scene] if options.scene else [[str(i)] for i in range(len(names))]
        text, failed = run(binary, scenes, ['-v'] if options.v else [])
        print(text)
        print(f'thermal_stall: {len(scenes)} scenes, ' + (f'{len(failed)} FAILED: {" ".join(failed)}' if failed else 'all passed'))
        return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
