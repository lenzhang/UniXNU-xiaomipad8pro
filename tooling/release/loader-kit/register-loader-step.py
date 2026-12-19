#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Name the loader step in the release tooling: from Step 3.6.N on a kit ships the loader boot_a with its boot logo.

  register-loader-step.py N [--repo RELEASE_TREE] [--apply] [--no-commit]

Run after the package step N is registered (its own register script adds N to compose's --step choices): this sets
BOOT_LOGO_STEP = N in compose-step36p16.py and derive-step36p16-installers.py, where the gates the loader needs start (every
unit names its signed loader, --firmware-volume names the loader's FD, the logo is on the forward ESP, the launcher binds it).
The three release tests read the constant, so they exercise exactly step N. Dry validation by default; --apply edits, runs the
three tests and commits (--no-commit: no commit). No device is accessed.
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

TESTS = ('test-compose-esp-firmware.py', 'test-derive-step36p16-installers.py', 'test-stage-step36p16-fresh.py')
CONSTANT = re.compile(r'^BOOT_LOGO_STEP = (\d+)$', re.M)


def choices(text):
    found = re.search(r"'--step', type=int, choices=\(([0-9, ]+)\)", text)
    return {int(item) for item in found.group(1).split(',')} if found else set()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('step', type=int)
    parser.add_argument('--repo', type=Path, default=Path.home() / 'scratch/wt-s36p55')
    parser.add_argument('--apply', action='store_true')
    parser.add_argument('--no-commit', action='store_true')
    args = parser.parse_args()
    repo = args.repo.resolve()
    R = repo / 'tooling/release'
    files = [R / 'compose-step36p16.py', R / 'derive-step36p16-installers.py']
    texts = {path: path.read_text() for path in files}
    for path, text in texts.items():
        if len(CONSTANT.findall(text)) != 1:
            raise SystemExit(f'{path.name}: no single BOOT_LOGO_STEP constant (the loader compose commits are not in this tree)')
    if args.step not in choices(texts[files[0]]):
        raise SystemExit(f'Step 3.6.{args.step} is not a registered --step of compose: register the package step first')
    current = {path.name: int(CONSTANT.search(text).group(1)) for path, text in texts.items()}
    print(f'REGISTER-LOADER {"APPLY" if args.apply else "DRY"} step={args.step} now={current} repo={repo}')
    if not args.apply:
        return
    for path, text in texts.items():
        temp = path.with_name(path.name + '.new')
        temp.write_text(CONSTANT.sub(f'BOOT_LOGO_STEP = {args.step}', text))
        os.replace(temp, path)
    env = {**os.environ, 'PIANO_TEST_NO_REAL_DEVICE': '1'}
    for test in TESTS:
        result = subprocess.run([sys.executable, '-I', R / test], cwd=repo, env=env, capture_output=True, text=True)
        tail = [line for line in (result.stderr + '\n' + result.stdout).splitlines() if line.strip()]
        print('ok' if result.returncode == 0 else 'FAIL', test, tail[-1] if tail else '')
        if result.returncode:
            sys.stderr.write('\n'.join(tail[-30:]) + '\n')
            raise SystemExit(f'{test} fails with the loader step at {args.step}: the working tree keeps the edit')
    if not args.no_commit:
        subprocess.run(['git', '-C', repo, 'add', '-A', 'tooling/release'], check=True)
        subprocess.run(['git', '-C', repo, 'commit', '-q', '-m', f'release: Step 3.6.{args.step} ships the loader boot_a with its boot logo (BOOT_LOGO_STEP = {args.step})',
                        '-m', 'Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>'], check=True)
        print('REGISTER-LOADER COMMIT', subprocess.run(['git', '-C', repo, 'log', '--oneline', '-1'], capture_output=True, text=True).stdout.strip())


if __name__ == '__main__':
    main()
