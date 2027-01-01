#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""k27 0228: cpu0-5 enter a PSCI state in a system sleep (the park, the boot CPU's sleep loop) and only once each CPU's first one has
come back at boot; awake (the idle loop) they stay in WFI, as with 0196 and 0214. cpu6-7 keep ret.

Applies the series' piano PM files to a scratch directory and compiles the kernel's own setup and picker. --without N leaves
patch N and those after it out: --without 0228 must fail (0214: WFI in system sleep too)."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
PATCHES = HERE.parents[2] / 'patches/k27'
ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--without', default='')
skip = parser.parse_args().without
with tempfile.TemporaryDirectory(prefix='first-cluster-') as tmp:
    work = Path(tmp).resolve()
    want = ('osfmk/arm64/piano_pm.c', 'osfmk/arm64/piano_pm_policy.h', 'osfmk/arm64/piano_s2idle_policy.h',
            'osfmk/kern/piano_prime_idle.h')
    for patch in sorted(PATCHES.glob('0*.patch')):
        text = patch.read_text(errors='replace')
        if (skip and patch.name[:4] >= skip) or not any(f'+++ b/{name}' in text for name in want):
            continue
        subprocess.run(['git', f'--git-dir={work / ".git"}', 'apply', '--no-index', '--whitespace=nowarn',
                        *('--include=' + name for name in want), patch], cwd=work, check=True, env=ENV, stderr=subprocess.DEVNULL)
    pm = (work / want[0]).read_text()
    # The park and the sleep loop choose their state with the same picker.
    for caller in ('piano_cpuidle_enter', 'piano_park_here', 'piano_s2idle_loop'):
        assert 'piano_idle_pick(' in re.search(r'^' + caller + r'\(.*?^}', pm, re.M | re.S)[0], caller
    awake = re.search(r'const int cur = ([^;]+);', re.search(r'^piano_cpuidle_enter\(.*?^}', pm, re.M | re.S)[0])[1]
    parts = ['#define AWAKE_LEVEL(pc) (%s)\n' % awake, pm[pm.index('struct piano_idle_cpu {'):pm.index('static struct piano_idle_cpu piano_idle[')]]
    parts += [re.search(r'^[^\n]+\n' + name + r'\(.*?^}', pm, re.M | re.S)[0]
              for name in ('piano_idle_cpu_setup', 'piano_domain_until', 'piano_idle_pick')]
    # 0228 hands the latency hold in: the idle loop the drivers', the park and the sleep loop only a secure call's.
    held = 'uint32_t latency_us)' in parts[-1]
    parts[0] += '#define PICK(...) piano_idle_pick(__VA_ARGS__%s)\n' % (', awake ? piano_latency_us : UINT32_MAX' if held else '')
    (work / 'staged.inc').write_text('\n'.join(parts))
    binary = work / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-I', work, '-I', work / 'osfmk/arm64', '-I', work / 'osfmk/kern',
                    HERE / 'test_piano_first_cluster_wfi.c', '-o', binary], check=True)
    sys.exit(subprocess.run([binary]).returncode)
