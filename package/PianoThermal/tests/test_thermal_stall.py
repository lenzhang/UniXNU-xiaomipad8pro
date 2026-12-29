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
    'nobody looks': (C, 'if (gStall.late(stamp)) stallLook(stamp, cpu);', '', '0'),
    'a limit of 300 ms under load': (H, 'kLimitMs[kPaces] = {0, 2000, 150, 75}', 'kLimitMs[kPaces] = {0, 2000, 300, 75}', '0'),
    'a limit of 50 ms under load': (H, 'kLimitMs[kPaces] = {0, 2000, 150, 75}', 'kLimitMs[kPaces] = {0, 2000, 50, 75}', '-3'),
    'one cluster only': (W, '    const Held held = stallHold(ds, slowest ? 0 : ds.safe, stamp);',
                         '    if (ds.index) break;\n    const Held held = stallHold(ds, slowest ? 0 : ds.safe, stamp);', '0'),
    'the callbacks go on above the held level': (W, 'if (ds.policy.enabled) ds.policy.ceiling = cap;', '', '3'),
    'no cut at 115 C': (W, 'slowest ? 0 : ds.safe', 'ds.safe', 'the 115 C'),
    'no halt at 125 C': (W, '  if (gArgs.shutdown) haltSystem();\n', '', 'the 115 C'),
    'the GPU is parked only with the halt': (W, 'if (!__atomic_exchange_n(&parked', 'if (gArgs.shutdown && !__atomic_exchange_n(&parked', 'over 125 C with'),
    'no wake-up': (W, '  if (gStallCall) thread_call_enter(gStallCall);\n', '', 'eight loops at the trip, back'),
    'the watch follows the thread into the sensors': (W, 'stall::sensorsFree(stall::stageOf(gStallStages.now())) && ', '', '2'),
    # what is true at the firmware
    'a request in flight is not looked at': (W, 'known = flight ? ds.wanted : ds.current;', 'known = ds.current;', 'a hot board'),
    'a held level is written once, whatever is in flight': (W, 'if (!held.on || flight || to != ds.current) {', 'if (!held.on || to != ds.current) {', 'a mailbox request is'),
    'the same word again': (W, '    if (flight || to != ds.current) to = fc.anew(to);\n', '', 'a mailbox request is'),
    'a request without an answer is forgotten': (D, 'if (!scmi::transportFailure(r)) ds.wanted', 'ds.wanted', 'a pass in which no'),
    'a mailbox request is not looked at again': (D, 'if (ds.held.on && (want > ds.held.level || ds.held.at >= from)) {', 'if (false) {', '2'),
    'an answered request is taken for the level': (D, 'want > ds.held.level || ds.held.at >= from', 'want > ds.held.level', 'High Power, eight loops, 290'),
    'a lost request to go slower waits for the mailbox': (D, '      cpuLower(d, want);\n', '', 'no answer from the mailbox, eight loops start'),
    'a rise without an answer goes by FastChannel': (D, 'unsigned level = want < current ? want : current;', 'unsigned level = want;', 'no answer from the mailbox, eight loops start'),
    'each pass waits for the dead mailbox': (D, '      channel_.freeWaitUs = 0;\n', '', 'no answer from the mailbox, eight loops start'),
    'after a lost request the mailbox comes first': (D, 'requests[d].ceiling)) cpuLower(d, requests[d].target);', 'requests[d].ceiling)) {}', 'each answer from the mailbox 90'),
    'a held level is written above the slower one': (D, '      if (want > ds.wanted) want = ds.wanted; ', '      ', 'no answer from the mailbox for 20 s'),
    'the slower level is taken for confirmed': (D, '  retry_[d].unconfirmed(before);\n', '', 'no answer from the mailbox since 3 s'),
    'the slower level is written as the same word': (D, 'unsigned word = fc.anew(level);', 'unsigned word = level;', 'each answer from the mailbox 400'),
    'the watch goes by the new wish': (D, 'if (want < ds.wanted) ds.wanted = want;', 'ds.wanted = want;', 'no answer from the mailbox for 20 s'),
    'a word changes faster than the firmware looks': ('Scmi.h', 'kWordUs = 12000;', 'kWordUs = 0;', 'each answer from the mailbox 300'),
    'the word above the slowest is gone at once': (D, 'fc.last <= (level ? level : 1u)', 'fc.last <= level', 'each answer from the mailbox 150'),
    'a lost request is tried again as a rise': (D, '  if (want > current && retry.exceedsCeiling(current, ceiling)) want = current;\n', '', 'each answer from the mailbox 55'),
    'a slower level waits long for its answer': (D, 'channel_.replyWaitUs = 5000;', 'channel_.replyWaitUs = replyPatience;', 'each answer from the mailbox 55'),
    'a core that answers late has answered': (H, 'taken != count_ && answer() != Answer::no ?', 'taken != count_ ?', 'eight loops, the thread stands on a core that takes none'),
    # the firmware's level word
    'a lost check ends the checks': (D, 'channel_.unanswered != unanswered', 'channel_.lastError', 'one level check'),
    'the limit words are read from the level slots': (D, 'rxSlot(scmi::kRxLimit + d)', 'rxSlot(scmi::kRxLevel + d)', 'the firmware\'s limit words'),
    'the word is believed under a lowered ceiling': (D, ' && g.ceiling(power) == g.count() - 1u && !cpuPolicy_.perfMax', ' && !cpuPolicy_.perfMax', 'the level word hides'),
    'the word is never compared': (D, '++fc.fcChecks % 16', '++fc.fcChecks', 'the firmware'),
    'a word that differs is believed': (D, 'have && unsigned(word) == sample.requested() &&', 'have &&', 'the level word is never believed'),
    'the word ends a lost request': (D, '        !retry_[d].uncertain() && ++fc', '        ++fc', 'the level word says nothing of a lost'),
    'the receive half is mapped for writing': (D, 'scmi::kMboxRxBytes, kIOMapReadOnly)', 'scmi::kMboxRxBytes)', '0'),
    'a FastChannel write over a held level': (D, '    if (ds.held.on && want > ds.held.level) want = ds.held.level;\n    sent =', '    sent =', 'a pass that raises'),
    'a hold is stamped before its write': (W, 'held = {true, cap, mach_absolute_time()};', 'held = {true, cap, stamp};', 'a callback takes the clusters after'),
    'the clusters come back without a reading': (D, 'if (ds.held.on && cool && sweepAt_ > ds.held.at) {', 'if (ds.held.on) {', '2'),
    'the clusters never come back': (D, 'if (ds.held.on && cool && sweepAt_ > ds.held.at) {', 'if (false) {', '0'),
    'one cluster back is both back': (H, '__atomic_fetch_and(&holding_, ~(1u << d), __ATOMIC_ACQ_REL)', '__atomic_store_n(&holding_, 0u, __ATOMIC_RELEASE)', 'another callback'),
    'a held level is not adopted': (D, '  readback_[d].accepted(ds.current, now);\n  governor_[d].setLevel(ds.current);\n  if (set_[d]', '  if (set_[d]', '2 3'),
    # the due word
    'the load event does not bring the limit forward': (C, '      gStall.pull(stamp, stall::Pace::load);\n', '', 'eight loops, 0 ms'),
    'the limit counts from the end of the pass': (H, 'at = (begun_ && begun_ < now ? begun_ : now) + limit;', 'at = now + limit;', 'a pass in which no'),
    'the slowest level is written as the same word': ('Scmi.h', 'index ? index - 1 : 1; }', 'index ? index - 1 : 0; }', 'over 115 C, a mailbox'),
    'the time after the settling is nobody\'s': (D, '  gStallStages.restart();   // from', '  // from', 'eight loops, the thread stands on a core that takes signals'),
    'an event after the limit is lost': (H, '      next = (at < was ? at : was)', '      if (at >= was) return;\n      next = (at < was ? at : was)', 'at rest, eight loops start 2.5'),
    'the end of a pass erases an event': (H, 'const unsigned asked = unsigned(old >> 2 & 3), p =', 'const unsigned asked = 0, p =', 'at rest, a threshold interrupt 1'),
    'an event is never answered': (D, '    gStall.begin(mach_absolute_time());', '    ', '6'),
    'the GPU does not bring the limit forward': (D, '  gStall.pull(mach_absolute_time(), stall::Pace::load);\n  irq', '  irq', 'at rest, the GPU starts and asks'),
    'the watch at rest does not look at the GPU': (W, '    if (PianoGpuLoad::recent(', '    if (false && PianoGpuLoad::recent(', 'at rest, the GPU starts and says'),
    'a look counts for the next pass': (H, 'if (!old || uint8_t(old >> 8) != seen.pass) return', 'if (!old) return', 'a callback ends its look after the pass, over'),
    'a look puts off the one at the next pass': (H, '!= seen.pass) __atomic_store_n(&look_', '!= seen.pass) if (false) __atomic_store_n(&look_', 'a callback ends its look after the pass, and the next pass stops'),
    # the record and the console
    'stalled time is booked as work': (D, 'uint64_t thread_get_runtime_self(void);', 'uint64_t thread_get_runtime_self(void);\n#define thread_get_runtime_self() mach_absolute_time()', '0'),
    'the length counts from the event': (D, 'const uint32_t len = ms(was.since, end);', 'const uint32_t len = ms(was.at - gStall.limit(was.pace), end);', 'at rest, eight loops start 100'),
    'nobody asks the core': (W, '    cpu_signal(cpu_datap(core), kSignalNop, nullptr, nullptr);', '    ;', 'eight loops, the thread stands on a core that takes signals'),
    'the console says it once': (W, '    if (ms >= nextMs) {', '    if (false) {', 'at rest, the thread stands on a core that takes none'),
    'the interrupts are not counted': (W, '    if (due.seen) gStallIrqs.begin(events, now, armcpu_spi_count, armcpu_core_timer, armcpu_core_sgi);\n', '', 'eight loops, a device'),
    'a foreign call without a stage': (D, '    const Step at(stall::Stage::skin);\n', '', '0'),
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
    # The stall harness models the polling thread. PianoSensors exercises the HID children separately.
    (thermal / 'PianoThermalHid.h').write_text('namespace pianothermal { inline void publishThermalHid(IOService *) {} }\n')
    for name, edits in HOOKS.items():
        text = (thermal / name).read_text()
        for old, new in edits:
            if text.count(old) != 1:
                sys.exit(f'{name}: {text.count(old)} places of {old!r}')
            text = text.replace(old, new)
        (thermal / name).write_text(text)
    # the mark that the watch holds a cluster: a place for another core's look
    watch = thermal / 'StallWatch.h'
    if watch.exists():
        text = watch.read_text()
        text, places = re.subn(r'(void hold\([^)]*bool on\)\s*\{)', r'\1 hostHold(on);', text)
        if places != 1:
            sys.exit(f'StallWatch.h: {places} places of hold()')
        watch.write_text(text)
    # an empty file for every kernel header; thermal_stall_kernel.h has the names
    names = set()
    for path in [*thermal.glob('*.h'), thermal / 'PianoThermal.cpp', *(tree / 'include').glob('*.h')]:
        names |= set(re.findall(r'#include <((?:IOKit|libkern|kern|mach|machine|pexpert|sys)/[^>]+)>', path.read_text()))
    for name in names - {'sys/errno.h'}:
        (out / 'shim' / name).parent.mkdir(parents=True, exist_ok=True)
        (out / 'shim' / name).write_text('')
    command = shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++20', '-O1', '-g', '-w', '-Dprivate=public', *flags]
    if (thermal / 'StallWatch.h').exists():
        command.append('-DSTALL_WATCH=2' if 'enum class Answer' in (thermal / 'StallWatch.h').read_text() else '-DSTALL_WATCH=1')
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
        for n, *mode in [[n, *mode] for n in numbers for mode in ([], ['-m'])]:
            r = subprocess.run([Path(temp) / 'out/thermal_stall', n, *mode], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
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
    # The boot guard's watchdog and its thread-call group are none of this kext's business (docs section 18.5).
    for path in [*THERMAL.glob('*.cpp'), *THERMAL.glob('*.h'), *THERMAL.glob('*.inc')]:
        for word in ('piano_watchdog', 'gunyah', 'THREAD_CALL_PRIORITY_KERNEL_HIGH'):
            if word in path.read_text():
                sys.exit(f'{path.name} uses {word}')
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
        scenes = [options.scene] if options.scene else [[str(i), *mode] for mode in ([], ['-m']) for i in range(len(names))]   # -m: the level by message only
        text, failed = run(binary, scenes, ['-v'] if options.v else [])
        print(text)
        print(f'thermal_stall: {len(scenes)} scenes, ' + (f'{len(failed)} FAILED: {" ".join(failed)}' if failed else 'all passed'))
        return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
