#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host guard: PianoMonitor carries no launchd agent, and a stale per-user copy of it is retired."""
import importlib.util
import subprocess
import tempfile
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def installer_check(tmp):
    # The real installer fixture lives with the rest of the userland host tests. Calling its focused
    # case here keeps this guard self-contained in CI without duplicating the launchd scratch rig.
    path = ROOT / 'tooling/userland/test-stage.py'
    spec = importlib.util.spec_from_file_location('piano_userland_tests_for_association_guard', path)
    tests = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tests)
    if not hasattr(tests, 'stale_user_app_tests'):
        raise AssertionError('install.sh: no stale ~/Applications/PianoMonitor.app retirement test')
    before = len(tests.failures)
    tests.stale_user_app_tests(tmp)
    if len(tests.failures) != before:
        raise AssertionError('install.sh: ' + '; '.join(tests.failures[before:]))


def main():
    failures = []
    with tempfile.TemporaryDirectory(prefix='monitor-association-') as tmp:
        tmp = Path(tmp)
        cases = [
            ('no agent in the app', lambda: build_and_check(tmp / 'build')),
            ('stale per-user app retirement', lambda: installer_check(tmp / 'installer')),
        ]
        for name, case in cases:
            try:
                case()
            except Exception:
                failures.append(name)
                print(f'FAIL {name}')
                traceback.print_exc()
            else:
                print(f'PASS {name}')
    if failures:
        raise SystemExit(f'FAIL: {len(failures)} Piano Monitor guard case(s): {", ".join(failures)}')
    print('PASS: the app has no agent; stale per-user app retirement has a dated revert receipt')


def build_and_check(out):
    result = subprocess.run(['bash', str(HERE / 'build-app.sh'), str(out)], cwd=ROOT,
                            capture_output=True, text=True, timeout=180)
    if result.returncode:
        raise AssertionError('build-app.sh failed:\n' + result.stdout + result.stderr)
    plists = [str(path.relative_to(out)) for path in out.rglob('*.plist')]
    if plists != ['PianoMonitor.app/Contents/Info.plist']:
        raise AssertionError(f'expected the Info.plist only, found {plists}')


if __name__ == '__main__':
    main()
