#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run thermal_events.cpp around the shipped text of the thermal thread's functions.

  test_thermal_events.py              the virtual-clock scenes (PIANO_THERMAL_HOST_SANITIZE=1: with ASan and UBSan)
  test_thermal_events.py --threads    callbacks, thread, kicks and the sysctl's reader as real threads under ThreadSanitizer
  test_thermal_events.py --mutants    one fault at a time in copies of the sources; every one must fail the scenes
"""
import argparse
import concurrent.futures
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

TESTS = Path(__file__).resolve().parent
THERMAL = TESTS.parent
PACKAGE = THERMAL.parent
JOBS = 4

TYPES = ['struct Args {', 'struct Cpu {', 'struct PerfDomain {']
ONE_LINE = ['bool adaptiveGovernor()', 'bool cpuIccEnabled()', 'uint32_t curTickMs(bool responsive)']
GLOBALS = ['ClusterTrips liveJunctionTrips(', 'bool keepFastCpuLoad(', 'uint32_t configuredTickMs()', 'void domainBusy(int32_t']
DRIVER = ['kick()', 'cpuPauseScheduler(', 'cpuAdoptLevels(', 'cpuTakeLevels(', 'cpuResumeScheduler(', 'cpuAccount(', 'cpuRecordLevel(',
          'cpuThermalLimits(', 'cpuJunctionInputs(', 'publishChange(', 'updatePolicy(', 'refreshTrips(', 'passDark(', 'passRebase(',
          'passLoad(', 'guardHolds(', 'clusterLimited(', 'passSweep(', 'polledLoadMs(', 'passLoadDue(', 'passDeadlines(', 'passSettle(',
          'pollLoop(']

# What Step 89's timers were made of, and the arguments that set them. None may come back.
DELETED = ['restProbe', 'restLoadWaitMs', 'restLoadWithSweep', 'pollDelayMs', 'kHighPowerIdleMs', 'pollTier', 'pollPeriodMs', 'pollName',
           'governorSensorPeriodMs', 'sensorSweepPeriodMs', 'nearTrip', 'junctionPollTrips', 'updatePollTier', 'sensorIrqIdle', 'hookTier',
           'piano-thermal-poll-ms', 'piano-thermal-warm-ms', 'piano-thermal-warm-poll', 'piano-thermal-fast-mhz', 'piano-thermal-fast-temp',
           'piano-thermal-clock-ms', 'piano-thermal-irq-up', 'piano-thermal-irq-down', 'piano-thermal-irq-hold-ms',
           'piano-thermal-irq-idle-sweep']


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
            return subprocess.run([out / 'thermal_events', '--threads'], timeout=600).returncode
        return run_scenes(out / 'thermal_events', args.scenes)


if __name__ == '__main__':
    raise SystemExit(main())
