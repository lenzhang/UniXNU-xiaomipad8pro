#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay just the PM files from k27. Use --root with a private export for composition or baseline."""
import argparse
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

here = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--root', type=Path, default=here.parents[2])
parser.add_argument('--staged', type=Path, help='exercise an already applied XNU source tree')
options = parser.parse_args()
root = options.root.resolve()
daily = runpy.run_path(str(root / 'tooling/k273/cat-b-wave2-args.py'))['build']()[0]
args = [w for w in daily.split() if w.startswith('piano-cpuidle')]
print(f'daily {len(daily.encode())} bytes', *args, flush=True)
with tempfile.TemporaryDirectory(prefix='full-idle-') as tmp:
    work = Path(tmp)
    tree = options.staged.resolve() if options.staged else work
    arm = tree / 'osfmk/arm64'
    paths = ['osfmk/kern/piano_prime_idle.h', *('osfmk/arm64/' + s for s in (
        'piano_pm.c', 'piano_pm.h', 'piano_pm_policy.h', 'piano_guard_dump.h', 'piano_idle_phase.h',
        'piano_cpuidle_gate_policy.h', 'piano_cpuidle_prime_policy.h', 'piano_cpuidle_wake_policy.h',
        'piano_s2idle_policy.h'))]
    if options.staged:
        bsd = (tree / 'bsd/kern/bsd_init.c').read_text()
        assert bsd.count('piano_cpuidle_start();') == 1
        assert bsd.index('vm_init_before_launchd();') < bsd.index('piano_cpuidle_start();')
        assert 'piano_idle_launchd' not in (tree / 'osfmk/vm/vm_resident.c').read_text()
    for patch in ([] if options.staged else sorted((root / 'patches/k27').glob('0*.patch'))):
        text = patch.read_text(errors='replace')
        if not any('diff --git a/' + p + ' ' in text for p in paths):
            continue
        subprocess.run(['git', f'--git-dir={work / ".git"}', 'apply', '--no-index', '--whitespace=error',
                        *('--include=' + p for p in paths), patch], cwd=work, check=True)
    pm = (arm / 'piano_pm.c').read_text()
    names = ['piano_cpuidle_level', 'piano_cpuidle_set_level', 'piano_iw_set_ceiling', 'piano_pm_domains_setup',
             'piano_idle_start_mode', 'piano_cpuidle_start', 'piano_cpuidle_init', 'piano_idle_cpu_setup',
             'piano_domain_until', 'piano_idle_pick', 'piano_idle_do', 'piano_iw_gate_now', 'piano_iw_work_waiting',
             'piano_cpuidle_enter', 'piano_cpuidle_line', 'piano_cpuidle_format']
    pre = ''
    if '\npiano_cpuidle_start(' not in pm:
        # Replay the predecessor's real timer callback as well, to isolate verdict and timing bugs.
        pre = '#define OLD_GATE 1\n#include "piano_cpuidle_gate_policy.h"\n#include "piano_cpuidle_prime_policy.h"\n'
        names[:0] = ['piano_idle_gate_every_cpu_up', 'piano_idle_live_level', 'piano_idle_primes']
        names[names.index('piano_cpuidle_start')] = 'piano_idle_gate_tick'
        names.append('piano_idle_launchd')
    else:
        topic, = (root / 'patches/k27').glob('*-k27-full-idle-1227.patch')
        hook = topic.read_text().split('diff --git a/osfmk/')[0]
        assert hook.index('vm_init_before_launchd();') < hook.index('piano_cpuidle_start();') < hook.index('CONFIG_XNUPOST')
        assert pm.count('piano_pm_call(PSCI_SET_SUSPEND_MODE,') == 1
    (work / 'types.inc').write_text(pre + pm[pm.index('struct piano_idle_cpu {'):pm.index('\nbool piano_cpuidle_on;')])
    (work / 'entry.inc').write_text('\n'.join(re.search(r'^[^\n]+\n' + n + r'\(.*?^}', pm, re.M | re.S)[0] for n in names))
    product = work / 'idle'
    subprocess.run(['clang', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-I', work, '-I', arm, '-I', tree / 'osfmk/kern',
                    here / 'test_full_idle.c', '-o', product], check=True)
    status = subprocess.run([product, *args]).returncode
    pending = subprocess.run([product, *args, 'pending']).returncode
    raise SystemExit(status or pending)
