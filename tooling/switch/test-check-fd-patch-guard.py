#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test for tooling/switch/check-fd-patch.py: the offline run must report
every pre-XNU Gunyah guard invariant as PASS with zero failures, and a scratch
tree whose staged guard header drifted from the DarwinBoot patch copy must turn
exactly that check red."""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[2]
GUARD_MESSAGES = [
    'the Gunyah guard header in the DarwinBoot patch = firmware/bootmenu/piano_gh_wdt.h',
    'the watchdog ids and the 30 s bark / 32 s bite are copied from k27 0056, no new numbers',
    'the guard arms at DeviceBootManager entry, before the boot sequence runs',
    'one DEBUG-only log line per guard event; the test-only CpuDeadLoop stays behind a build define',
    'the fastboot poll loop pings only when the poll actually runs',
    'pianoPkg disarms at every EFI-app handoff and re-arms when the image returns',
    'the picker disarms before every non-XNU StartImage (Linux/Windows/EFI app/tool)',
    'every restart and power-off of the menus disarms the guard first, so ABL does not stop in fastboot: none left',
    'the menu tick loop pings at its tick, not from a timer callback of the guard',
    'the graphical picker tick pings; the header is staged into both trees and included',
    'DarwinBoot pings at the stage boundaries and disarms before the XNU jump only without a guard arg',
    'no periodic timer-event ping: the guard adds no timer of its own',
    'every one-shot progress point of the list stamps the stage byte (12 stamps)',
    'the previous-boot line is read and logged before the arm and before the first stamp',
]


def run(root):
    proc = subprocess.run(
        [sys.executable, '-I', str(root / 'tooling/switch/check-fd-patch.py')],
        capture_output=True, text=True, cwd=root)
    return proc.returncode, proc.stdout


def scratch_tree(tmp):
    root = Path(tmp)
    (root / 'tooling/switch').mkdir(parents=True)
    (root / 'tooling/firmware').mkdir(parents=True)
    shutil.copy(R / 'tooling/switch/check-fd-patch.py', root / 'tooling/switch/check-fd-patch.py')
    shutil.copy(R / 'tooling/firmware/setup-mu.sh', root / 'tooling/firmware/setup-mu.sh')
    shutil.copytree(R / 'firmware', root / 'firmware')
    return root


def main():
    code, out = run(R)
    failures = []
    if code != 0:
        failures.append('the offline checker exited nonzero')
    for message in GUARD_MESSAGES:
        if f'PASS {message}' not in out:
            failures.append(f'missing PASS line: {message}')
    if 'PASS: FD patch checks, 0 failures' not in out:
        failures.append('the offline checker did not end green')
    if out.count('FAIL ') != 0:
        failures.append('the offline checker reported a FAIL')

    with tempfile.TemporaryDirectory() as tmp:
        root = scratch_tree(tmp)
        header = root / 'firmware/bootmenu/piano_gh_wdt.h'
        header.write_text(header.read_text() + '\n/* drift */\n')
        code, out = run(root)
        if code == 0:
            failures.append('the drifted header copy did not turn the checker red')
        if 'FAIL the Gunyah guard header in the DarwinBoot patch' not in out:
            failures.append('the drifted header did not fail the header-equality check')
        if 'FAIL: FD patch checks, 1 failures' not in out:
            failures.append('the drifted tree must fail exactly one check')

    # W-431: one restart without the disarm (HyperOS chosen in the start menu) stopped in fastboot.
    site = 'firmware/patches/unixnu/0013-UniXNULib-gunyah-guard-ping-and-non-xnu-disarm.patch'
    with tempfile.TemporaryDirectory() as tmp:
        root = scratch_tree(tmp)
        patch = root / site
        text = patch.read_text()
        flag = text.index('PianoFwHaltSite (PF_FLAG);')
        patch.write_text(text[:flag] + text[flag:].replace('+  PianoGhWdtDisarm ();\n', '', 1))
        code, out = run(root)
        if code == 0 or 'FAIL every restart and power-off of the menus' not in out or 'fastboot: PF_FLAG' not in out:
            failures.append('a menu restart that keeps the bootloader restart reason did not turn the checker red')

    for failure in failures:
        print(f'FAIL {failure}')
    print(f'{"FAIL" if failures else "PASS"}: check-fd-patch host test, {len(failures)} failures')
    return int(bool(failures))


if __name__ == '__main__':
    sys.exit(main())
