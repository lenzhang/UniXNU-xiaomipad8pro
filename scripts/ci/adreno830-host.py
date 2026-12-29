#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stage the public GPU kits and run the Adreno830 host suite in the self-test's scratch directory."""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
from repo_manifest import load_manifest

PACKAGE = ROOT / 'package/PianoA830'
KITS = ('ArmSmmu4K', 'AdrenoPM4', 'AdrenoFirmware')


def main():
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    scratch = Path(sys.argv[1]).resolve()
    unixnu = scratch / 'UniXNU'
    kits = unixnu / 'kits'
    lock = ROOT / 'unixnu.lock'
    pins = load_manifest(lock)['pin']
    fetch = subprocess.run([sys.executable, ROOT / 'scripts/fetch-pins.py', '--only', ','.join(KITS)],
                           env=dict(env, UNIXNU_RESEARCH=str(kits), GIT_TERMINAL_PROMPT='0'))
    if fetch.returncode:
        sys.exit('Adreno830: failed to fetch the pinned UniXNU kits')
    for name in KITS:
        head = subprocess.check_output(['git', '-C', kits / name, 'rev-parse', 'HEAD'], env=env, text=True).strip()
        if head != pins[name]['commit']:
            sys.exit(f'{name}: expected {pins[name]["commit"]}, got {head}')

    # The paged builder is part of PianoA830 and extends the pinned SMMU kit. The live builder is the pinned source with
    # Piano's per-leaf walk (package/PianoA830/UPSTREAM), staged so the suite tests the file the kext builds. The static builder
    # and the audit stage too: the contiguous hint lives in ArmSmmu4K.h, and test_pagedvm compares the two builders leaf for leaf.
    # The pinned programmer only has leaf TLBIVAL. Stage the all-levels TLBIVA used by both split paths.
    for name in ('ArmSmmu4K.h', 'ArmSmmu4K.c', 'ArmSmmu4KAudit.c', 'ArmSmmu4KPaged.c', 'ArmSmmu4KPaged.h',
                 'ArmSmmu4KLive.c', 'ArmSmmu4KLive.h', 'ArmSmmu4KProgram.c', 'ArmSmmu4KProgram.h'):
        shutil.copyfile(PACKAGE / 'kits/ArmSmmu4K' / name, kits / 'ArmSmmu4K' / name)

    # Use synthetic firmware in the individual tests as well as in the suite runner.
    for name in ('A830_FW_DIR', 'A830_GMU_FW', 'ADRENO830_ROOT'):
        env.pop(name, None)
    env['A830_ZAP_MBN'] = ''
    env['TMPDIR'] = str(scratch)
    # test_a830regs runs its layout and value checks against the published tree and reports only its Mesa comparison as
    # an expected skip with its reason: that comparison needs register inputs that are not published. test_a830fence and
    # test_p1wire used to be skipped here too (first CI run 45790630786: a >= 40 ms sliced
    # wait and a parallel wiring speedup, both of which a loaded runner trips); they no longer assert a wall-clock figure
    # the host decides, so they run in CI like every other test.
    os.execve(sys.executable, [sys.executable, str(PACKAGE / 'adreno830/tests/run-host-tests.py'),
                             '--unixnu', str(unixnu), '--out', str(scratch / 'host-tests')], env)


if __name__ == '__main__':
    main()
