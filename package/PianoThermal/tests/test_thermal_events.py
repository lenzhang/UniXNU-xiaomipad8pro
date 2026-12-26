#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run thermal_events.cpp around the shipped text of the thermal thread's functions.

  test_thermal_events.py              the virtual-clock scenes (PIANO_THERMAL_HOST_SANITIZE=1: with ASan and UBSan)
  test_thermal_events.py --threads    callbacks, thread, kicks and the sysctl's reader as real threads under ThreadSanitizer, then
                                      uplow_host --threads (the interrupt's handler and the thread) in the same way
  test_thermal_events.py --mutants    one fault at a time in copies of the sources; every one must fail the scenes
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
JOBS = 4

TYPES = ['struct Args {', 'struct Cpu {', 'struct PerfDomain {']
ONE_LINE = ['bool adaptiveGovernor()', 'bool cpuIccEnabled()', 'uint32_t curTickMs(bool responsive)']
GLOBALS = ['void readCpuKnobs()', 'ClusterTrips liveJunctionTrips(', 'bool keepFastCpuLoad(', 'uint32_t configuredTickMs()', 'void domainBusy(int32_t', 'uint64_t napEnd(',
           'void gpuWorkNotice(']
DRIVER = ['kick()', 'cpuSample(', 'cpuPauseScheduler(', 'cpuAdoptHeld(', 'passGap(', 'cpuAdoptLevels(', 'cpuTakeLevels(', 'cpuResumeScheduler(', 'cpuAccount(', 'cpuRecordLevel(',
          'cpuThermalLimits(', 'cpuJunctionInputs(', 'publishChange(', 'updatePolicy(', 'refreshTrips(', 'passDark(', 'passRebase(',
          'passLoad(', 'guardHolds(', 'clusterLimited(', 'passSweep(', 'polledLoadMs(', 'passLoadDue(', 'passDeadlines(', 'passSettle(',
          'pollLoop(']

# What Step 89's timers were made of, and the arguments that set them. None may come back.
DELETED = ['restProbe', 'restLoadWaitMs', 'restLoadWithSweep', 'pollDelayMs', 'kHighPowerIdleMs', 'pollTier', 'pollPeriodMs', 'pollName',
           'governorSensorPeriodMs', 'sensorSweepPeriodMs', 'nearTrip', 'junctionPollTrips', 'updatePollTier', 'sensorIrqIdle', 'hookTier',
           'piano-thermal-poll-ms', 'piano-thermal-warm-ms', 'piano-thermal-warm-poll', 'piano-thermal-fast-mhz', 'piano-thermal-fast-temp',
           'piano-thermal-clock-ms', 'piano-thermal-irq-up', 'piano-thermal-irq-down', 'piano-thermal-irq-hold-ms',
           'piano-thermal-irq-idle-sweep']


# One fault each: the file, its text, the faulty text, and what must notice: scenes of thermal_events.cpp, or a host test.
D, C, Q, S, I, T = 'PianoThermal.cpp', 'Cadence.h', 'TsensIrq.h', 'Schedutil.h', 'SchedulerCallbacks.inc', 'Trips.h'
DUE = 'sweeps_.due(before, anew, irq::hookPending(), guardHolds())'
MUTANTS = {
    # W-016: scheduler events that bring a sweep
    'a load event sweeps': (D, DUE, DUE.replace('hookPending()', 'hookPending() || (pass.armed && !gLoadArm.armed())'), 'desktop app'),
    'every wake-up sweeps': (D, DUE, DUE.replace('irq::hookPending()', 'true'), 'stream desktop'),
    'FastChannel writes sweep': (D, DUE, DUE.replace('hookPending()', 'hookPending() || gFcChanges > 0'), 'stream'),
    'every callback wakes the thread': (S, 'return level && busy >= level && __atomic_compare', 'return true || __atomic_compare', 'stream'),
    # the guard and what holds it
    'no guard': (C, 'const bool guard = need.guard || need.warm;', 'const bool guard = false;', 'lost'),
    'a rest sweep every 5 s (the code before review P1-4)': (C, 'kRestMs = 1000', 'kRestMs = 5000', 'residual'),
    'a guard at 200 ms': (C, 'kGuardMs = 100', 'kGuardMs = 200', 'lost off'),
    'a warm guard at 100 ms': (C, 'kWarmGuardMs = 50', 'kWarmGuardMs = 100', 'lost off'),
    'the guard starts over at every pass': (C, '} else if (!guardAt_ || (need.warm && !need_.warm)) {\n'
                                            '      // The guard runs on from the last sweep when that one was its own; it starts anew when its '
                                            'reason has just appeared.\n', '} else {\n      guardAt_ = 0, last_ = now;\n', 'off'),
    'a guard at 50 ms': (C, 'running ? last_ + period : now', 'false ? last_ + period : now', 'app'),
    'a reached trip is not polled': (C, 'if (need_.trip && last_ + tripNs_ < at)', 'if (false && last_ + tripNs_ < at)', 'lost works'),
    'no guard for a core at work': (D, '!loadEvents_ || atWork_.on() || ', '!loadEvents_ || ', 'lost'),
    'no guard for the GPU at work': (D, 'atWork_.on() || gpuAtWork_.on() ||', 'atWork_.on() ||', 'gpu'),
    'the fixed level has no guard': (D, '!loadEvents_ || atWork_.on() || gpuAtWork_.on() ||',
                                     '(governing_ && (!loadEvents_ || atWork_.on() || gpuAtWork_.on())) ||', 'fixed'),
    'no guard while charging (the code before review P1-4)': (D, 'gpuAtWork_.on() || charging_.on() ||', 'gpuAtWork_.on() ||', 'charging'),
    'the GPU notice wakes nobody (the code before review P1-4)': (D, 'if (__atomic_exchange_n(&gGpuIdleSeen, 0u, __ATOMIC_ACQ_REL)) irq::hookKick();',
                                                                 '(void)__atomic_exchange_n(&gGpuIdleSeen, 0u, __ATOMIC_ACQ_REL);', 'gpustart'),
    'the thread never says the GPU is idle': (D, 'loadEvents_ && !gpuAtWork_.on() ? 1u : 0u', '0u', 'gpustart'),
    'the GPU notice kicks under the work line': (D, '.loadPermille < AtWork::kOnPermille) return;', '.loadPermille < 1) return;', 'gpustart'),
    'no guard for an unproven path': (D, 'return !irq::hookView().trusted || ', 'return ', 'off rest'),
    'no guard for a sensor without a reading': (D, '|| !monitor_.allFresh() ||', '||', 'readings'),
    'no guard for a reached trip': (D, 'reached_.any() || path.crossed}', 'false}', 'lost off'),
    'a load event that wakes nobody': (I, '    if (loaded) {\n', '    if (loaded && !gLoadKicks) {\n', 'step lost'),
    'a wake-up under the domain lock': (I, 'gLoadArm.fire(core.busyPermille(stamp, sched.halfLife));',
                                        'gLoadArm.fire(core.busyPermille(stamp, sched.halfLife));\n      if (loaded) irq::hookKick();', 'desktop'),
    'the thread sleeps past the next sweep': (D, 'wake.at(sweeps_.next());', 'wake.at(sweeps_.next() + 40000000ull);', 'lost off'),
    # what a pass owes
    'Policy is not run': (D, '  updatePolicy(now);\n  if (gArgs', '  if (gArgs', 'critical rest'),
    'the limits move without the windows': (D, '    refreshTrips();\n    if (pass.darkEntered', '    if (pass.darkEntered', 'limit boost'),
    'no sweep after a wake': (D, 'const bool anew = passRebase(woke, before) || pass.first;',
                              'const bool anew = (passRebase(woke, before), pass.first);', 'sleep'),
    'no heartbeats after a wake': (D, '  irq::hookWoke();\n', '', 'sleep'),
    'a young change waits for the next sweep': (D, '  wake.at(publishAtNs_, true);', '', 'publish'),
    'a young change takes the leeway': (D, '  wake.at(publishAtNs_, true);', '  wake.at(publishAtNs_);', 'publish'),
    'temperatures only with the report': (D, 'why != Sweep::none || (publishAtNs_', 'false || (publishAtNs_', 'publish'),
    'the vote is not dropped in time': (D, 'if (cpuIccEnabled()) wake.at(cpuIccDemand_.dropAt());', '', 'step'),
    'the battery is read only while warm (the code before review P1-3)': (D, '  const uint64_t battery = BatteryRead::next(battAtNs_);\n'
        '  wake.at(battery > now ? battery : now + BatteryRead::kPeriodNs, true);\n',
        '  if (batteryGuard_.level() != perf::BatteryHeat::normal) wake.at(battAtNs_ + 1000 * kMs);\n', 'pack'),
    'the battery deadline takes the leeway': (D, 'now + BatteryRead::kPeriodNs, true);', 'now + BatteryRead::kPeriodNs, false);', 'pack'),
    'the battery is read with the sweeps': (D, 'wake.at(battery > now ? battery : now + BatteryRead::kPeriodNs, true);', '{}', 'board'),
    # the interrupt machine
    'a window that stays after its crossing': (Q, '        k.reached[s] = next;\n        program(env, c, s, trips::window(l, next));\n        if (logged_',
                                               '        k.reached[s] = next;\n        if (logged_', 'uplow_host'),
    'new limits are not written': (Q, '        program(env, c, s, trips::window(l, k.reached[s]));\n      }\n    }\n    summarize(table);\n    apply',
                                   '      }\n    }\n    summarize(table);\n    apply', 'uplow_host'),
    'a record in the inbox does not bring the next sweep': (Q, 'ctl_[c].attached && (ctl_[c].inbox || ', 'ctl_[c].attached && (', 'record'),
    'an interrupt inside a step is unmasked unread': (Q, 'want = desired(c) | (k.inbox & ours);', 'want = desired(c);', 'uplow_host'),
    'no clear before an unmask': (Q, 'if (unmasking) pulseClear(env, c, unmasking);', '(void)unmasking;', 'uplow_host'),
    'the lower side stays masked after a wake': (Q, '    suspended_ = false;\n    prepared_ = false;', '    prepared_ = false;', 'uplow_host'),
    'the upper side is masked across a sleep': (Q, 'want = found | lowerIntBits(n);', 'want = found | ourBits(n);', 'uplow_host'),
    'no heartbeat': (Q, '(beatAll_ || nowMs >= beatAt_)', 'beatAll_', 'uplow_host'),
    'a sensor that cools fails its heartbeat': (Q, 'if (!decodeStatus(st, d) || d >= thr) break;', 'break;', 'uplow_host'),
    'a silent heartbeat is trusted': (Q, '    miss_.miss();\n    distrusted_ |= uint8_t(1u << c);\n    env.note(env.context, "[%llus] uplow: NO',
                                      '    miss_.miss();\n    env.note(env.context, "[%llus] uplow: NO', 'uplow_host'),
    'a missed interrupt is trusted': (Q, '        miss_.miss();\n        distrusted_ |= uint8_t(1u << c);\n', '        miss_.miss();\n', 'uplow_host'),
    'a reset controller is not set up': (Q, 'if (nowMs - verifiedMs_ >= cfg_.graceMs) verify(env, nowMs);', '', 'uplow_host'),
    'a dead line keeps the path': (Q, '    if (miss_.dead) {', '    if (false) {', 'uplow_host'),
    'a line that storms keeps the path': (Q, '    if (storm_.tripped) {', '    if (false) {', 'uplow_host'),
    # the windows
    'a window that opens at the trip': (T, 'if (l.trip[i].release - 1 > w.low) w.low = l.trip[i].release - 1;',
                                        'if (l.trip[i].deci - 1 > w.low) w.low = l.trip[i].deci - 1;', 'uplow_host'),
    'the furthest trip bounds the window': (T, '} else if (l.trip[i].deci < w.high) {', '} else if (l.trip[i].deci > w.high || w.high == kMaxDeci) {',
                                            'uplow_host'),
    'a trip without hysteresis': (T, '(was & trip.bit() ? trip.release : trip.deci)', '(was && false ? trip.release : trip.deci)', 'uplow_host'),
    # the 105 C state (Envelope.h JunctionEnvelope)
    '105 C is entered on an old power reading (the code before the 12-25 review)': ('Envelope.h', 'holds && (coolState_ || in.powerFresh)',
                                                                                    'holds', 'coolpower'),
    'the skin ends the 105 C state (the rule before 12-25 22:55)': ('Envelope.h', 'acStrong && in.highPower &&',
                                                                  'acStrong && in.highPower && in.skin.valid && in.skin.milliC < 40500 &&', 'cool'),
    'the missing power reading is not asked for': (D, 'if (junctionEnvelope_.needsPower()) powerAtNs_ = inputAtNs_ = 0;', '', 'coolpower'),
    'piano-cpufreq-hot=0 fills the row': (D, 'sizeof value) && value)', 'sizeof value))', 'boothot'),
    'no window at the passive trip': (T, '    out.add(Role::limit, passive, passive - passiveHystOf(sn), true);\n', '    (void)passive;\n', 'uplow_host'),
    'no window at the junction': (T, '    out.add(Role::limit, sensorHot(sn, in.junction), sensorRelease(sn, in.junction), true);\n', '', 'uplow_host'),
    'the junction is not polled': (T, 'sensorRelease(sn, in.junction), true);', 'sensorRelease(sn, in.junction), false);', 'junction_host'),
}


def definition(source, signature):
    at = source.index(signature)
    start = source.rindex('\n', 0, at)
    end = source.index('\n}', at)
    return source[start + 1:end + 2] + '\n'


def extract(driver):
    out = ['#ifdef THERMAL_EVENTS_TYPES\n']
    out += [definition(driver[driver.index('\n' + s):], s).rstrip() + ';\n' for s in TYPES]
    out.append('#endif\n#ifdef THERMAL_EVENTS_GLOBALS\n')
    out += [definition(driver, s) for s in GLOBALS]
    for s in ONE_LINE:
        at = driver.index('\n' + s) + 1
        out.append('static ' + driver[at:driver.index('\n', at) + 1])
    out.append('#endif\n#ifdef THERMAL_EVENTS_DRIVER\n')
    out += [definition(driver, ' PianoThermal::' + s) for s in DRIVER]
    out.append('#endif\n')
    return ''.join(out)


def build(package, out, sanitize):
    """The fixture around the sources in `package`; the compiler's result."""
    thermal = package / 'PianoThermal'
    (out / 'thermal_events.inc').write_text(extract((thermal / 'PianoThermal.cpp').read_text()))
    command = shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror', *sanitize]
    rpmh = package / 'PianoA830/adreno830/platform/sm8750'
    command += ['-I', out, '-I', thermal, '-I', package / 'include', '-I', rpmh, thermal / 'tests/thermal_events.cpp', '-o', out / 'thermal_events']
    return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def run_scenes(binary, scenes):
    """Every scene in a process of its own, JOBS at a time; the output in their order."""
    names = scenes or subprocess.run([binary, '--list'], stdout=subprocess.PIPE, text=True, check=True).stdout.split()
    with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
        results = list(pool.map(lambda name: subprocess.run([binary, name], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                                            timeout=1800), names))
    checks = 0
    for result in results:
        lines = result.stdout.rstrip().split('\n')
        passed = re.fullmatch(r'thermal_events: (\d+) checks passed', lines[-1]) if result.returncode == 0 else None
        checks += int(passed.group(1)) if passed else 0
        print('\n'.join(lines[:-1] if passed else lines), flush=True)
    failed = [name for name, result in zip(names, results) if result.returncode]
    print(f'thermal_events: {len(names)} scenes, ' + (f'FAILED: {" ".join(failed)}' if failed else f'{checks} checks passed'))
    return 1 if failed else 0


def run_mutant(name):
    """The first thing that notices the fault, or None."""
    file, old, new, by = MUTANTS[name]
    with tempfile.TemporaryDirectory(prefix='thermal-mutant-') as temp:
        package = Path(temp) / 'package'
        package.mkdir()
        for entry in PACKAGE.iterdir():
            if entry != THERMAL:
                (package / entry.name).symlink_to(entry)
        shutil.copytree(THERMAL, package / 'PianoThermal')
        path = package / 'PianoThermal' / file
        text = path.read_text()
        if text.count(old) != 1:
            return f'MUTANT DOES NOT APPLY ({text.count(old)} places)'
        path.write_text(text.replace(old, new))
        if by.endswith('_host'):
            command = shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++20', '-O1', '-I', package / 'PianoThermal', '-I', package / 'include',
                                                                   package / 'PianoThermal/tests' / (by + '.cpp'), '-o', Path(temp) / by]
            built = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            commands = [[Path(temp) / by]]
        else:
            built = build(package, Path(temp), ['-Wno-error', '-w', '-O1'])
            commands = [[Path(temp) / 'thermal_events', scene] for scene in by.split()]
        if built.returncode:
            return 'MUTANT DOES NOT BUILD\n' + built.stdout
        for command in commands:
            try:
                run = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
            except subprocess.TimeoutExpired:
                return f'{command[-1]} (does not end)'
            if run.returncode:
                return command[-1] if len(command) > 1 else by
        return None


def run_mutants(names):
    names = names or list(MUTANTS)
    with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
        results = list(pool.map(run_mutant, names))
    bad = 0
    for name, result in zip(names, results):
        good = result is not None and not str(result).startswith('MUTANT')
        bad += not good
        print(f'  {name}: ' + (f'found by {result}' if good else str(result or 'SURVIVES')))
    print(f'thermal_events: {len(names) - bad} of {len(names)} faults found')
    return 1 if bad else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--threads', action='store_true')
    parser.add_argument('--mutants', action='store_true')
    parser.add_argument('scenes', nargs='*')
    args = parser.parse_args()
    for path in [*THERMAL.glob('*.cpp'), *THERMAL.glob('*.h'), *THERMAL.glob('*.inc')]:
        text = path.read_text()
        for name in DELETED:
            if re.search(r'(?<![\w-])' + re.escape(name) + r'(?![\w-])', text):
                sys.exit(f'{path.name}: {name} is back')
    if args.mutants:
        return run_mutants(args.scenes)
    sanitize = []
    if args.threads:
        sanitize = ['-g', '-fsanitize=thread']
    elif os.environ.get('PIANO_THERMAL_HOST_SANITIZE') == '1':
        sanitize = ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    with tempfile.TemporaryDirectory(prefix='thermal-events-') as temp:
        out = Path(temp)
        built = build(PACKAGE, out, sanitize)
        if built.returncode:
            sys.exit(built.stdout)
        if args.threads:
            uplow = shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++20', '-O2', *sanitize, '-I', THERMAL, '-I', PACKAGE / 'include',
                                                                 TESTS / 'uplow_host.cpp', '-o', out / 'uplow_host']
            subprocess.run(uplow, check=True)
            bad = 0
            for name in ('thermal_events', 'uplow_host'):
                try:
                    code = subprocess.run([out / name, '--threads'], timeout=240).returncode   # a signal's is negative
                except subprocess.TimeoutExpired:
                    code = 'none after 240 s'
                if code:
                    print(f'{name} --threads: exit {code}', flush=True)
                    bad = 1
            return bad
        return run_scenes(out / 'thermal_events', args.scenes)


if __name__ == '__main__':
    raise SystemExit(main())
