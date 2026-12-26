#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""What the frame ledger costs a Submit: at most 1 % more instructions than a tree without it, in each of four cases.

    check_frameledger_cost.py BEFORE [AFTER]     two checkouts (or `git archive`s of package/); AFTER: this one

The cases (frameledger_cost.cpp): app3 and ws8 hold only surfaces, app19 and ws19 are the 19 buffers of the tablet's log. Compared are the
instruction totals of 30000 Submits, the lowest of three processes in turn, never a rounded number per Submit. The host model has no
IOKit call and no real IOSurface, so on the tablet the share is smaller; the time there is a separate measurement.
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
CASES = ('app3', 'ws8', 'app19', 'ws19')
SOURCES = ('NativeAdrenoMemory', 'NativeAdrenoSmmuMemory', 'NativeAdrenoSmmuContext', 'NativeAdrenoVm', 'NativeAdrenoRing', 'NativeAdrenoSubmit',
           'NativeAdrenoUserClient', 'NativeAdrenoTimer', 'A830Fence', 'A830Irq', 'Adreno830Status', 'tests/A830HostSched')
HEADERS = {'XnuMemoryFixture.h': ('IOKit/IOTypes.h', 'IOKit/IOReturn.h', 'IOKit/IOBufferMemoryDescriptor.h', 'IOKit/IOLib.h', 'kern/task.h'),
           'Adreno830HostClock.h': ('kern/clock.h',),
           'Adreno830HostCpu.h': ('kern/cpu_data.h', 'vm/vm_map.h', 'mach/vm_param.h', 'vm/memory_types.h')}
KITS = ('ArmSmmu4K/ArmSmmu4K', 'ArmSmmu4K/ArmSmmu4KContext', 'ArmSmmu4K/ArmSmmu4KLive', 'ArmSmmu4K/ArmSmmu4KPaged', 'ArmSmmu4K/ArmSmmu4KProgram',
        'ArmSmmu4K/ArmSmmu4KStreams', 'AdrenoPM4/AdrenoPM4')


def build(tree, out):
    package = tree / 'package/PianoA830'
    root, kits = package / 'adreno830', package / 'kits'
    for fixture, names in HEADERS.items():
        for name in names:
            path = out / 'include' / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f'#include "{fixture}"\n')
    includes = [f'-I{path}' for path in (out / 'include', root / 'tests', root, kits / 'ArmSmmu4K', kits / 'AdrenoPM4', package / 'board',
                                         root / 'platform/sm8750', tree / 'package/PianoPower', tree / 'package/include')]
    flags = ['-O2', '-w', '-DADRENO830_MACOS', '-DADRENO830_HOST_TEST', *includes]
    objects = []
    for kit in KITS:
        objects.append(out / (Path(kit).name + '.o'))
        subprocess.run(['xcrun', 'clang', '-std=c11', *flags, '-c', kits / f'{kit}.c', '-o', objects[-1]], check=True)
    subprocess.run(['xcrun', 'clang++', '-std=c++20', *flags, f'-DTEST="{root}/tests/test_surfacesync.cpp"', HERE / 'frameledger_cost.cpp',
                    *(root / f'{name}.cpp' for name in SOURCES), *objects, '-o', out / 'cost'], check=True)
    return out / 'cost'


def totals(program):
    count, *words = subprocess.run([program], check=True, capture_output=True, text=True).stdout.splitlines()[-1].split()
    return int(count), [int(words[words.index(case) + 1]) for case in CASES]


def compare(count, before, after):
    """The lines to print and whether every case is within 1 %."""
    lines, good = [], True
    for case, a, b in zip(CASES, before, after):
        over = 100 * (b - a) > a
        good = good and not over
        lines.append(f'{"FAIL" if over else "PASS"} {case}: {a / count:.2f} -> {b / count:.2f} instructions, {100 * (b - a) / a:+.4f} %')
    return lines, good


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    trees = [Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else HERE.parents[3]]
    temporary = Path(tempfile.mkdtemp())
    try:
        programs = []
        for name, tree in zip(('before', 'after'), trees):
            (temporary / name).mkdir()
            programs.append(build(tree, temporary / name))
        runs = [[totals(program) for program in programs] for _ in range(3)]
        count = runs[0][0][0]
        best = [[min(run[side][1][case] for run in runs) for case in range(len(CASES))] for side in (0, 1)]
    finally:
        shutil.rmtree(temporary)
    lines, good = compare(count, *best)
    print('\n'.join(lines))
    return int(not good)


if __name__ == '__main__':
    sys.exit(main())
