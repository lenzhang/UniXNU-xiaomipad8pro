# SPDX-License-Identifier: GPL-2.0-or-later
"""Run with nice -n 19 python3 -B package/PianoPower/tests/sleep/critical_host.py."""
from pathlib import Path
import os
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[3]


def shutdown_fragments():
    """Use only the added shutdown code, without a patched XNU tree."""
    patch, = (root / 'patches/k27').glob('0088-*.patch')
    section = patch.read_text().split('+++ b/iokit/Kernel/IOPMrootDomain.cpp\n', 1)[1]
    section = section.split('diff --git ', 1)[0]
    added = ''.join(line[1:] for line in section.splitlines(keepends=True) if line.startswith('+'))
    start = added.index('#define PIANO_CRIT_GRACE_DEFAULT_S')
    end = added.index('\n}\n', added.index('\npiano_crit_halt_thread(', start)) + 3
    branch = added.index('else if (functionName && functionName->isEqualTo("piano-critical-shutdown"))')
    return added[start:end], added[added.index('{', branch):added.index('\n\t}\n', branch) + 3]


def main():
    with tempfile.TemporaryDirectory(dir=here) as tmp:
        work = Path(tmp)
        worker, request = shutdown_fragments()
        (work / 'worker.inc').write_text(worker)
        (work / 'request.inc').write_text(request)
        env = dict(os.environ, TMPDIR=tmp)
        for name in ('critical_shutdown', 'critical_energy'):
            exe = work / name
            subprocess.run(['clang++', '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-I', tmp, str(here / (name + '.cpp')), '-o', str(exe)],
                           env=env, check=True)
            subprocess.run([exe], env=env, check=True)


if __name__ == '__main__':
    main()
