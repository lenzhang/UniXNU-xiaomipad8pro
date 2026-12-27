#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check 0185. Pass a staged XNU path to execute the actual idle and heartbeat functions."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parents[1]
SRC = HERE / 'piano-pm'
HEADER = 'piano_idle_phase.h'
PATCH = next((HERE.parents[1] / 'patches/k27').glob('0185-*.patch'))
MUTANTS = [
    ('s->rc = rc', 's->rc = (int32_t)rc'),
    ('phase == PI_RETURN || phase == PI_ERROR_WFI', 'phase == PI_RETURN'),
    ('s->sleep ?', '!s->sleep ?'),
    ('s->armed ?', '!s->armed ?'),
    ('s->ctl & 2', 's->ctl & 1'),
    ('before-CPU_SUSPEND', 'returned'),
    ('s->seq, names', '0u, names'),
]


def staged(work, tree):
    arm = tree / 'osfmk/arm64'
    pm = (arm / 'piano_pm.c').read_text()
    machine = (arm / 'machine_routines.c').read_text()
    assert (arm / HEADER).read_bytes() == (SRC / HEADER).read_bytes()
    (work / 'piano_guard_dump.h').write_bytes((arm / 'piano_guard_dump.h').read_bytes())
    # Every caller reports the arm for this entry, including parked secondaries and the poll CPU.
    assert 'level, param, t0, true, ceiling != 0);' in pm
    assert 'level, param, piano_counter(), false, false);' in pm
    assert 'pc, l, param, piano_counter(), false, true);' in pm
    parts = [re.search(r'^struct piano_idle_cpu \{.*?^}.*?;', pm, re.M | re.S)[0]]
    for name in ('piano_hb_idle_enter', 'piano_hb_idle_state', 'piano_hb_idle_exit', 'piano_idle_do'):
        source = pm if name == 'piano_idle_do' else machine
        parts.append(re.search(r'^[^\n]+\n' + name + r'\(.*?^}', source, re.M | re.S)[0])
    (work / 'staged.inc').write_text('\n'.join(parts))


def main():
    patch = PATCH.read_text()
    header = (SRC / HEADER).read_text()
    diff = patch.split(f'+++ b/osfmk/arm64/{HEADER}\n')[1].split('diff --git')[0]
    assert ''.join(s[1:] for s in diff.splitlines(True) if s.startswith('+')) == header
    added = '\n'.join(s[1:] for s in patch.splitlines() if s.startswith('+'))
    assert 'piano_idle_format_phase(line, sizeof(line), stuck, &piano_phase[stuck]);' in added
    assert '__ATOMIC_RELEASE' in header and '__ATOMIC_ACQUIRE' in header
    assert not any(x in added for x in ('arm_dsb', 'arm_isb', 'arm_dmb', 'PE_parse_boot_arg', 'SYSCTL_', 'cpu_signal('))
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        (work / 'test.c').write_bytes((SRC / 'test_piano_idle_phase.c').read_bytes())
        flags = []
        if len(sys.argv) > 1:
            staged(work, Path(sys.argv[1]))
            flags.append('-DSTAGED')

        def run(text, *options):
            (work / HEADER).write_text(text)
            subprocess.run([os.environ.get('CC', 'cc'), '-Wall', '-Wextra', '-Werror', '-std=c11',
                            *flags, *options, 'test.c', '-o', 'test'], cwd=work, check=True)
            return subprocess.run([work / 'test'], text=True, capture_output=True)

        for options in (['-O2'], ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
            result = run(header, *options)
            if result.returncode:
                raise SystemExit(result.stderr)
            print(result.stdout.strip())
        for old, new in MUTANTS:
            assert header.count(old) == 1
            if run(header.replace(old, new), '-O2').returncode != 1:
                raise SystemExit(f'mutant escaped: {old} -> {new}')
    print(f'0185: {len(MUTANTS)} phase mutants caught')


if __name__ == '__main__':
    main()
