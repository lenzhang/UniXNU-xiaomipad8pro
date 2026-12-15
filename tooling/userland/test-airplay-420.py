#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Offline host tests for the AirPlay 4:2:0 LaunchDaemon and defaults merge."""

import importlib.util
import plistlib
import shlex
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location('test_stage', HERE / 'test-stage.py')
ts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ts)
stage = ts.stage

UNIT = 'piano-airplay-420'
LABEL = f'com.unixnu.{UNIT}'
SCRIPT = HERE / f'{UNIT}.sh'
DAEMON = HERE / f'{LABEL}.plist'
SCRIPT_DEST = f'/usr/local/libexec/{UNIT}'
DAEMON_DEST = f'/Library/LaunchDaemons/{DAEMON.name}'
DOMAIN = '/Library/Preferences/com.apple.airplay'
FILES = {
    SCRIPT_DEST: (SCRIPT, '0755', 'file', '-'),
    DAEMON_DEST: (DAEMON, '0644', 'daemon', LABEL),
}
DEFAULTS = {
    'receiverSupports444': False,
    'AVConfBasedMirroringReceiverAllowAllDevices': False,
    'AVConfBasedMirroringSenderAllowAllDevices': False,
}


def airplay_plan():
    plan = stage.load_manifest(ROOT / 'configs/userland.toml')
    return dict(plan, units=[u for u in plan['units'] if u['name'] == UNIT])


def staged_form(dest, source):
    """What stage installs: the script byte for byte; the daemon with its /bin/sh wrapper named directly (stage.name_script:
    the script's own #!/bin/sh shebang runs it), the form the BTM manifest audit requires of every shell-wrapper job."""
    if dest != DAEMON_DEST:
        return source.read_bytes()
    job = plistlib.loads(source.read_bytes())
    return dict(job, ProgramArguments=job['ProgramArguments'][1:])


class AirPlay420Tests(unittest.TestCase):
    def assertStaged(self, dest, source, data):
        expected = staged_form(dest, source)
        self.assertEqual(plistlib.loads(data) if isinstance(expected, dict) else data, expected, dest)

    def test_source_daemon_parses_and_runs_once(self):
        self.assertTrue(DAEMON.is_file() and not DAEMON.is_symlink())
        job = plistlib.loads(DAEMON.read_bytes())
        self.assertEqual(job['Label'], LABEL)
        self.assertEqual(job['ProgramArguments'], ['/bin/sh', SCRIPT_DEST])
        self.assertNotIn('Program', job, 'a Program key keeps stage from naming the script (BTM manifest audit)')
        self.assertIs(job['RunAtLoad'], True)
        self.assertIs(job['LaunchOnlyOnce'], True)
        if Path('/usr/bin/plutil').exists():
            res = subprocess.run(['/usr/bin/plutil', '-lint', str(DAEMON)],
                                 capture_output=True, text=True, timeout=30)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_manifest_and_plan_include_unit_default_on(self):
        [unit] = airplay_plan()['units']
        self.assertTrue(unit['on'])
        self.assertTrue(unit['default_on'])
        self.assertFalse(unit['planned'])
        self.assertCountEqual([entry['dest'] for entry in unit['files']], FILES.keys())
        for entry in unit['files']:
            source, mode, kind, _ = FILES[entry['dest']]
            self.assertEqual(entry['owner'], 'root:wheel')
            self.assertEqual(entry['mode'], mode)
            self.assertEqual(entry['kind'], kind)
            self.assertEqual(entry['build'], 'copy')
            self.assertEqual(entry['sources'], [str(source.relative_to(ROOT))])
        self.assertIsNone(stage.dest_kind(f'{DOMAIN}.plist'))

        res = subprocess.run(
            [sys.executable, '-B', str(HERE / 'stage.py'), '--plan', '--no-npu-runtime'],
            cwd=ROOT, capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn(f'{UNIT} [on]:', res.stdout)
        for dest, (source, mode, kind, _) in FILES.items():
            self.assertIn(f'  {dest}  root:wheel {mode}  {kind}  copy of {source.relative_to(ROOT)}', res.stdout)

    def test_stage_tree_carries_exact_bytes_and_no_cdhash(self):
        plan = airplay_plan()
        with tempfile.TemporaryDirectory(prefix='airplay-stage-') as tmp:
            built = stage.build_all(plan, Path(tmp) / 'build')
            tree = stage.staging_tree(plan, built)

        self.assertCountEqual([f['dest'] for f, _ in built], FILES.keys())
        expected_rows = []
        for dest, (source, mode, kind, label) in FILES.items():
            f, data = next((f, data) for f, data in built if f['dest'] == dest)
            self.assertStaged(dest, source, data)
            self.assertIsNone(f['cdhash'])
            self.assertFalse(f.get('slice_cdhashes'))
            staged = f'files/{UNIT}/{Path(dest).name}'
            sha = ts.sha(data)
            self.assertEqual(tree[staged], (data, int(mode, 8)))
            expected_rows.append([UNIT, kind, '1', mode, 'root', 'wheel', sha, staged, dest, label])
            self.assertIn(f'{sha}  {staged}\n', tree['SHA256SUMS'][0].decode())
        rows = [line.split('\t') for line in tree['manifest.tsv'][0].decode().splitlines()
                if line and not line.startswith('#')]
        self.assertCountEqual(rows, expected_rows)

    @unittest.skipUnless(Path('/usr/bin/defaults').is_file(), 'requires macOS defaults')
    def test_merge_forces_false_preserves_other_keys_and_is_idempotent_with_errexit(self):
        unrelated = {'customPriorKey': {'keep': True}}
        cases = {
            'missing keys': (unrelated, [f'{key}: unset -> false' for key in DEFAULTS]),
            'owner values': (
                {
                    **unrelated,
                    'receiverSupports444': True,
                    'AVConfBasedMirroringReceiverAllowAllDevices': '',
                    'AVConfBasedMirroringSenderAllowAllDevices': 1,
                },
                [
                    'receiverSupports444: 1 -> false',
                    'AVConfBasedMirroringReceiverAllowAllDevices: unset -> false',
                    'AVConfBasedMirroringSenderAllowAllDevices: 1 -> false',
                ],
            ),
        }
        for name, (initial, expected_logs) in cases.items():
            # cfprefsd can write to /tmp even when the per-user temp directory is restricted.
            with self.subTest(case=name), tempfile.TemporaryDirectory(prefix='airplay-prefs-', dir='/tmp') as tmp:
                domain = Path(tmp).resolve() / 'com.apple.airplay'
                prefs = Path(f'{domain}.plist')
                prefs.write_bytes(plistlib.dumps(initial))
                script = SCRIPT.read_text()
                self.assertIn(f'\nD={DOMAIN}\n', script)
                script = script.replace(f'\nD={DOMAIN}\n', f'\nD={shlex.quote(str(domain))}\n')
                script = script.replace('/usr/bin/logger -t piano-airplay-420', 'echo')
                command = ['/bin/bash', '-e', '-c', script]
                first = subprocess.run(command, capture_output=True, text=True, timeout=30)
                self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
                self.assertCountEqual(first.stdout.splitlines(), expected_logs)
                merged = prefs.read_bytes()
                values = plistlib.loads(merged)
                self.assertEqual(values, {**initial, **DEFAULTS})
                for key in DEFAULTS:
                    self.assertIs(values[key], False)

                mtime = prefs.stat().st_mtime_ns
                second = subprocess.run(command, capture_output=True, text=True, timeout=30)
                self.assertEqual(second.returncode, 0, second.stderr)
                self.assertEqual(second.stdout, '')
                self.assertEqual(second.stderr, '')
                self.assertEqual(prefs.read_bytes(), merged)
                self.assertEqual(prefs.stat().st_mtime_ns, mtime)

    def test_install_sh_check_repair_and_rollback(self):
        plan = airplay_plan()
        empty_plan = stage.load_manifest(ROOT / 'configs/userland-none.toml')
        for shell in ts.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory(prefix='airplay-install-') as tmp:
                rig = ts.Rig(Path(tmp), shell)
                staging = rig.tmp / 'stage'
                tree = stage.staging_tree(plan, stage.build_all(plan, rig.tmp / 'build'))
                empty_tree = stage.staging_tree(empty_plan, stage.build_all(empty_plan, rig.tmp / 'build-empty'))
                stage.sync_tree(staging, tree)
                original_prefs = plistlib.dumps({'receiverSupports444': True})
                prefs = ts.write(rig.root(f'{DOMAIN}.plist'), original_prefs)
                state = rig.root('/private/var/db/piano-userland')

                rc, out = rig.run('--boot')
                self.assertEqual(rc, 0, out)
                self.assertIn(f'bootstrap system {rig.root(DAEMON_DEST)}', rig.calls)
                self.assertEqual(rig.loaded(), {f'system/{LABEL}'})
                self.assertEqual(prefs.read_bytes(), original_prefs)
                for dest, (source, mode, _, _) in FILES.items():
                    installed = rig.root(dest)
                    self.assertFalse(installed.is_symlink())
                    self.assertStaged(dest, source, installed.read_bytes())
                    self.assertEqual(stat.S_IMODE(installed.stat().st_mode), int(mode, 8))
                manifest = tree['manifest.tsv'][0].decode().splitlines()[1:]
                self.assertCountEqual((state / 'receipt.tsv').read_text().splitlines(), manifest)

                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertIn('--live done: ok (changed:)', out)
                self.assertFalse(any(call.startswith(('bootstrap ', 'bootout ', 'kickstart ')) for call in rig.calls))
                rc, out = rig.run('--check')
                self.assertEqual(rc, 0, out)

                installed = rig.root(SCRIPT_DEST)
                installed.chmod(0o600)
                rc, out = rig.run('--check')
                self.assertEqual(rc, 1, out)
                installed.chmod(0o755)
                installed.write_bytes(b'#!/bin/sh\nexit 1\n')
                rc, out = rig.run('--check')
                self.assertEqual(rc, 1, out)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertEqual(installed.read_bytes(), SCRIPT.read_bytes())
                self.assertEqual(stat.S_IMODE(installed.stat().st_mode), 0o755)
                rc, out = rig.run('--check')
                self.assertEqual(rc, 0, out)

                stage.sync_tree(staging, empty_tree)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertIn(f'bootout system/{LABEL}', rig.calls)
                self.assertEqual(rig.loaded(), set())
                for dest in FILES:
                    self.assertFalse(rig.root(dest).exists())
                self.assertEqual(prefs.read_bytes(), original_prefs)


if __name__ == '__main__':
    unittest.main()
