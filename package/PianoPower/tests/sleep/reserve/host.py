# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run with nice -n 19 python3 -B package/PianoPower/tests/sleep/reserve/host.py."""
from pathlib import Path
import os
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[4]
power = root / 'package/PianoPower'


def caller():
    src = (power / 'PianoPower.cpp').read_text()
    start = src.index('pianopower::CritWatch gCrit;')
    code = src[start:src.index('enum : int { kCritOidMode', start)]
    for name in ('publishBattery', 'debounceExternal', 'critStep', 'critHold'):
        start = src.index('void PianoPower::' + name + '(')
        code += src[start:src.index('\n}', start) + 3]
    return ''.join(line for line in src.splitlines(True) if 'BatteryEmergency.h"' in line) + code


def kernel(tmp):
    # Only the four additions to the root domain, plus the unmodified 0088
    # grace worker and request branch. No host IOKit or real kernel symbols.
    patch, = (root / 'patches/k27').glob('*-k27-piano-battery-emergency.patch')
    pieces = []
    for hunk in patch.read_text().split('\n@@ ')[1:]:
        pieces.append(''.join(line[1:] for line in hunk.splitlines(True) if line.startswith('+') and not line.startswith('+++ ')))
    state, wake, entry, action, baseline = pieces
    for name, code in [('state', state), ('wake', wake), ('entry', entry), ('baseline', baseline),
                       ('notify', action[action.index('{', action.index('else if')):])]:
        (tmp / (name + '.inc')).write_text(code)
    import runpy
    get_parts = runpy.run_path(str(here.parent / 'critical_host.py'))['shutdown_fragments']
    worker, request = get_parts()
    (tmp / 'worker.inc').write_text(worker)
    (tmp / 'request.inc').write_text(request)


def main():
    with tempfile.TemporaryDirectory(dir=here) as directory:
        tmp = Path(directory)
        env = dict(os.environ, TMPDIR=directory)
        flags = ['-Wall', '-Wextra', '-Werror', '-O0', '-g', '-fsanitize=address,undefined',
                 '-fno-sanitize-recover=all', '-I', directory, '-I', str(here),
                 '-I', str(power), '-I', str(root / 'package/include')]

        def run(*args):
            subprocess.run(args, env=env, check=True)

        # Shadow every kernel include. The only linked OS APIs are the host C/C++ runtime.
        for header in ('IOKit/IOService.h', 'IOKit/IOLib.h', 'IOKit/pwr_mgt/IOPM.h',
                       'IOKit/pwr_mgt/IOPMPrivate.h', 'IOKit/pwr_mgt/IOPMPowerSource.h',
                       'IOKit/pwr_mgt/RootDomain.h', 'kern/clock.h', 'libkern/c++/OSBoolean.h',
                       'libkern/c++/OSArray.h', 'libkern/c++/OSSymbol.h', 'libkern/c++/OSNumber.h',
                       'libkern/c++/OSString.h', 'libkern/c++/OSDictionary.h'):
            path = tmp / header
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_text('#include <IOService.h>\n')
        kernel(tmp)
        (tmp / 'caller.inc').write_text(caller())
        objs = []
        for unit in ('AcDebounce', 'ChargePolicy'):
            obj = tmp / (unit + '.o')
            run('clang', '-std=c11', *flags, '-c', power / (unit + '.c'), '-o', obj)
            objs.append(obj)
        run('clang++', '-std=c++20', *flags, here / 'power_source.cpp', *objs, '-o', tmp / 'source')
        run(tmp / 'source')
        run('clang++', '-std=c++20', *flags, here / 'reserve.cpp', '-o', tmp / 'reserve')
        run(tmp / 'reserve')


if __name__ == '__main__':
    main()
