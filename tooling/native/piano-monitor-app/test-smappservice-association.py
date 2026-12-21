#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host guard for PianoMonitor's bundled SMAppService agents and stale per-user app retirement."""
import importlib.util
import plistlib
import subprocess
import tempfile
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def associated_plists(directory, bundle_id, expected):
    agents = sorted(directory.glob('*.plist'))
    if {path.name for path in agents} != expected:
        raise AssertionError(f'{directory}: expected {sorted(expected)}, found {[path.name for path in agents]}')
    for agent in agents:
        with agent.open('rb') as stream:
            job = plistlib.load(stream)
        actual = job.get('AssociatedBundleIdentifiers')
        if actual != [bundle_id]:
            raise AssertionError(f'{agent.name}: AssociatedBundleIdentifiers={actual!r}, expected {[bundle_id]!r}')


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
    with (HERE / 'Info-app.plist').open('rb') as stream:
        bundle_id = plistlib.load(stream)['CFBundleIdentifier']
    failures = []
    with tempfile.TemporaryDirectory(prefix='monitor-association-') as tmp:
        tmp = Path(tmp)
        cases = [
            ('built agents', lambda: build_and_check(tmp / 'build', bundle_id)),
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
        raise SystemExit(f'FAIL: {len(failures)} SMAppService association guard case(s): {", ".join(failures)}')
    print('PASS: the bundled OSK and passd agents are associated; stale per-user app retirement has a dated revert receipt')


def build_and_check(out, bundle_id):
    result = subprocess.run(['bash', str(HERE / 'build-app.sh'), str(out)], cwd=ROOT,
                            capture_output=True, text=True, timeout=180)
    if result.returncode:
        raise AssertionError('build-app.sh failed:\n' + result.stdout + result.stderr)
    associated_plists(out / 'PianoMonitor.app/Contents/Library/LaunchAgents', bundle_id,
                      {'com.unixnu.piano-osk-watch.plist', 'com.unixnu.piano-passd-policy.plist'})


if __name__ == '__main__':
    main()
