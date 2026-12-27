#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""k27 0209: the order of the GIC steps around a CPU_SUSPEND is Linux's (irq-gic-v3.c gic_cpu_pm_notifier), run against a model.

Applies the series' piano_pm.c to a scratch directory; --without 0209 must fail."""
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
PM = 'osfmk/arm64/piano_pm.c'
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--without', default='')
skip = parser.parse_args().without
with tempfile.TemporaryDirectory(prefix='gic-suspend-') as tmp:
    work = Path(tmp).resolve()
    for patch in sorted(PATCHES.glob('0*.patch')):
        if patch.name[:4] != skip and f'+++ b/{PM}' in patch.read_text(errors='replace'):
            subprocess.run(['git', f'--git-dir={work / ".git"}', 'apply', '--no-index', '--whitespace=nowarn', f'--include={PM}',
                            patch], cwd=work, check=True, env=ENV, stderr=subprocess.DEVNULL)
    pm = (work / PM).read_text()
    # Every CPU_SUSPEND lies between the two steps, and nothing else runs between the last return and the resume.
    do = re.search(r'^piano_idle_do\(.*?^}', pm, re.M | re.S)[0]
    calls = [m.start() for m in re.finditer('PSCI_CPU_SUSPEND64', do)]
    if 'piano_gic_suspend(pc);' not in do:
        sys.exit('FAIL: a CPU_SUSPEND goes without the GIC steps')
    assert len(calls) == 2 and do.index('piano_gic_suspend(pc);') < calls[0] and calls[1] < do.index('piano_gic_resume(pc);') \
        < do.index('if (r != 0) {'), 'piano_idle_do'
    reset = re.search(r'^piano_cpuidle_reset_resume\(.*?^}', pm, re.M | re.S)[0]
    assert reset.index('ICC_SRE_EL1') < reset.index('piano_gic_resume(pc);') < reset.index('ClearIdlePop'), 'reset path'
    part = pm[pm.index('#define ICC_PMR_EL1'):pm.index('/* ---- the hardware this reads')]
    part, stores = re.subn(r'pc->gicr\[GICR_WAKER\] = ([^;]+);', r'(void)model_waker(&pc->gicr[GICR_WAKER], true, \1);', part)
    part, loads = re.subn(r'(?<!&)pc->gicr\[GICR_WAKER\]', 'model_waker(&pc->gicr[GICR_WAKER], false, 0)', part)
    assert (stores, loads) == (1, 3), (stores, loads)
    (work / 'staged.inc').write_text(part)
    binary = work / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-I', work, HERE / 'test_piano_gic_suspend.c', '-o', binary], check=True)
    sys.exit(subprocess.run([binary]).returncode)
