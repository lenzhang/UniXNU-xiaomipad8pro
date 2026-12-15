#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests for the piano-airplay-420 userland preference plist unit (offline, no tablet).

Verifies:
1. tooling/userland/com.apple.airplay.plist parses with plistlib and plutil -lint and holds
   exactly the three 4:2:0 boolean keys set to false.
2. configs/userland.toml + stage.py stage piano-airplay-420 default-ON at
   /Library/Preferences/com.apple.airplay.plist (root:wheel 0644, kind file, no CDHash)
   and refuse malformed preference destinations/metadata/payloads.
3. install.sh installs, checks, repairs and rolls back the preference plist cleanly on a
   scratch root under /bin/sh (and /bin/dash when present) with zero launchctl calls.
"""
import hashlib
import os
import plistlib
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import stage  # noqa: E402

UNIT = 'piano-airplay-420'
SOURCE = ROOT / 'tooling/userland/com.apple.airplay.plist'
DEST = '/Library/Preferences/com.apple.airplay.plist'
STAGED = f'files/{UNIT}/com.apple.airplay.plist'
EXPECTED_KEYS = {
    'receiverSupports444': False,
    'AVConfBasedMirroringReceiverAllowAllDevices': False,
    'AVConfBasedMirroringSenderAllowAllDevices': False,
}
SHELLS = [s for s in ('/bin/sh', '/bin/dash') if Path(s).exists()]
BASE_TOML = 'format = 1\nstaging = "/private/var/piano/userland"\n'


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def make_scratch_root(tmp):
    for d in ('stage', 'root', 'bin', 'launchd'):
        (tmp / d).mkdir(parents=True, exist_ok=True)
    launchctl = tmp / 'bin/launchctl'
    launchctl.write_text('#!/bin/sh\necho "$*" >> "$LAUNCHD/calls"\nexit 113\n')
    launchctl.chmod(0o755)
    logger = tmp / 'bin/logger'
    logger.write_text('#!/bin/sh\nexit 0\n')
    logger.chmod(0o755)
    (tmp / 'root/dev').mkdir(parents=True, exist_ok=True)
    (tmp / 'root/dev/console').write_text('')
    env = {
        **os.environ,
        'PATH': f'{tmp / "bin"}:{os.environ["PATH"]}',
        'LAUNCHD': str(tmp / 'launchd'),
        'PIANO_USERLAND_ROOT': str(tmp / 'root'),
        'PIANO_USERLAND_NOCHOWN': '1',
    }
    return env


def run_installer(shell, tmp, env, mode='--boot'):
    calls = tmp / 'launchd/calls'
    calls.write_text('')
    result = subprocess.run(
        [shell, str(tmp / 'stage/install.sh'), mode],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    return result.returncode, result.stdout + result.stderr, calls.read_text().splitlines()


class AirPlay420PlistTests(unittest.TestCase):
    def assertExactAirPlayPrefs(self, data, path=None):
        parsed = plistlib.loads(data)
        self.assertIsInstance(parsed, dict)
        self.assertEqual(set(parsed.keys()), set(EXPECTED_KEYS.keys()))
        for key, expected in EXPECTED_KEYS.items():
            self.assertIs(type(parsed[key]), bool, f'{key} must be a bool')
            self.assertIs(parsed[key], expected, f'{key} must be False')
        if path is not None and Path('/usr/bin/plutil').exists():
            res = subprocess.run(['/usr/bin/plutil', '-lint', str(path)],
                                 capture_output=True, text=True, timeout=30)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_source_plist_parses_and_has_exact_three_false_bools(self):
        self.assertTrue(SOURCE.is_file() and not SOURCE.is_symlink())
        self.assertExactAirPlayPrefs(SOURCE.read_bytes(), SOURCE)

    def test_manifest_and_plan_include_unit_default_on(self):
        plan = stage.load_manifest(ROOT / 'configs/userland.toml')
        units = {u['name']: u for u in plan['units']}
        self.assertIn(UNIT, units)
        unit = units[UNIT]
        self.assertTrue(unit['on'])
        self.assertTrue(unit['default_on'])
        self.assertFalse(unit['planned'])
        self.assertEqual(len(unit['files']), 1)
        entry = unit['files'][0]
        self.assertEqual(entry['dest'], DEST)
        self.assertEqual(entry['owner'], 'root:wheel')
        self.assertEqual(entry['mode'], '0644')
        self.assertEqual(entry['kind'], 'file')
        self.assertEqual(entry['build'], 'copy')
        self.assertFalse(entry['trust'])
        self.assertEqual(entry['sources'], ['tooling/userland/com.apple.airplay.plist'])

        res = subprocess.run(
            [sys.executable, '-B', str(HERE / 'stage.py'), '--plan', '--no-npu-runtime'],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn(f'{UNIT} [on]:', res.stdout)
        self.assertIn(f'  {DEST}  root:wheel 0644  file  copy of tooling/userland/com.apple.airplay.plist', res.stdout)

    def test_stage_tree_carries_exact_bytes_and_no_cdhash(self):
        plan = stage.load_manifest(ROOT / 'configs/userland.toml')
        unit = next(u for u in plan['units'] if u['name'] == UNIT)
        scoped = dict(plan, units=[unit])
        with tempfile.TemporaryDirectory(prefix='airplay-stage-') as tmp:
            built = stage.build_all(scoped, Path(tmp) / 'build')
            self.assertEqual(len(built), 1)
            f, data = built[0]
            self.assertEqual(data, SOURCE.read_bytes())
            self.assertIsNone(f['cdhash'])
            self.assertFalse(f.get('slice_cdhashes'))
            self.assertExactAirPlayPrefs(data)
            tree = stage.staging_tree(scoped, built)
            self.assertIn(STAGED, tree)
            self.assertEqual(tree[STAGED], (data, 0o644))
            rows = [line.split('\t') for line in tree['manifest.tsv'][0].decode().splitlines()
                    if line and not line.startswith('#')]
            self.assertEqual(rows, [[UNIT, 'file', '1', '0644', 'root', 'wheel', sha256(data), STAGED, DEST, '-']])
            sums = tree['SHA256SUMS'][0].decode()
            self.assertIn(f'{sha256(data)}  {STAGED}\n', sums)

    def test_stage_refuses_bad_preference_dests_metadata_and_payloads(self):
        self.assertEqual(stage.dest_kind(DEST), 'file')
        for bad_dest in (
            '/Library/Preferences/com.apple.airplay',
            '/Library/Preferences/.hidden.plist',
            '/Library/Preferences/sub/com.apple.airplay.plist',
            '/Library/Preferences/com.apple.airplay.plist/extra',
        ):
            self.assertIsNone(stage.dest_kind(bad_dest), bad_dest)

        with tempfile.TemporaryDirectory(prefix='airplay-refuse-') as tmp:
            t = Path(tmp)
            cases = [
                ('mode 0755', f'dest = "{DEST}"\nmode = "0755"\nsource = "{SOURCE}"\n', 'root:wheel 0644'),
                ('owner nobody', f'dest = "{DEST}"\nmode = "0644"\nowner = "nobody:wheel"\nsource = "{SOURCE}"\n', 'root:wheel 0644'),
                ('trust true', f'dest = "{DEST}"\nmode = "0644"\ntrust = true\nsource = "{SOURCE}"\n', 'no CDHash'),
                ('build cc', f'dest = "{DEST}"\nmode = "0644"\nbuild = "cc"\nsource = "{SOURCE}"\n', 'build cc'),
            ]
            for label, fields, match in cases:
                with self.subTest(case=label):
                    m = t / 'userland.toml'
                    m.write_text(f'{BASE_TOML}\n[[unit]]\nname = "p"\nabout = "t"\ndefault_on = true\n[[unit.file]]\n{fields}')
                    with self.assertRaisesRegex(SystemExit, match):
                        stage.load_manifest(m)

            with self.subTest(case='default_on false'):
                m = t / 'userland.toml'
                m.write_text(f'{BASE_TOML}\n[[unit]]\nname = "p"\nabout = "t"\ndefault_on = false\n'
                             f'[[unit.file]]\ndest = "{DEST}"\nmode = "0644"\nsource = "{SOURCE}"\n')
                with self.assertRaisesRegex(SystemExit, 'needs a launchd job'):
                    stage.load_manifest(m)

            for label, bad_bytes, match in (
                ('invalid xml', b'not a plist', 'not a property list'),
                ('array root', plistlib.dumps(['a', 'b']), 'must be a dictionary'),
                ('macho bytes', b'\xcf\xfa\xed\xfe' + b'\x00' * 32, 'cannot be a Mach-O'),
            ):
                with self.subTest(payload=label):
                    f = {'dest': DEST}
                    with self.assertRaisesRegex(SystemExit, match):
                        stage.check_prefs([(f, bad_bytes)])

    def test_install_sh_dry_run_check_repair_and_rollback(self):
        plan = stage.load_manifest(ROOT / 'configs/userland.toml')
        unit = next(u for u in plan['units'] if u['name'] == UNIT)
        scoped = dict(plan, units=[unit])
        empty_plan = stage.load_manifest(ROOT / 'configs/userland-none.toml')

        for shell in SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory(prefix='airplay-install-') as tmp_str:
                tmp = Path(tmp_str)
                env = make_scratch_root(tmp)
                built = stage.build_all(scoped, tmp / 'build')
                tree = stage.staging_tree(scoped, built)
                stage.sync_tree(tmp / 'stage', tree)

                # 1. Fresh boot install places the plist at the right path and mode with zero launchctl calls.
                rc, out, calls = run_installer(shell, tmp, env, '--boot')
                self.assertEqual(rc, 0, out)
                self.assertEqual(calls, [])
                installed = tmp / 'root' / DEST.lstrip('/')
                self.assertTrue(installed.is_file() and not installed.is_symlink())
                self.assertEqual(stat.S_IMODE(installed.stat().st_mode), 0o644)
                self.assertEqual(installed.read_bytes(), SOURCE.read_bytes())
                self.assertExactAirPlayPrefs(installed.read_bytes(), installed)
                receipt = (tmp / 'root/private/var/db/piano-userland/receipt.tsv').read_text()
                self.assertIn(f'{UNIT}\tfile\t1\t0644\troot\twheel\t{sha256(SOURCE.read_bytes())}\t{STAGED}\t{DEST}\t-\n', receipt)

                # 2. Second run is a no-op and --check passes.
                rc, out, calls = run_installer(shell, tmp, env, '--live')
                self.assertEqual(rc, 0, out)
                self.assertIn('--live done: ok (changed:)', out)
                self.assertEqual(calls, [])
                rc, out, _ = run_installer(shell, tmp, env, '--check')
                self.assertEqual(rc, 0, out)

                # 3. Tampering with mode or content is detected by --check and repaired by --live.
                installed.chmod(0o600)
                rc, out, _ = run_installer(shell, tmp, env, '--check')
                self.assertEqual(rc, 1, out)
                installed.write_bytes(plistlib.dumps({'receiverSupports444': True}))
                rc, out, _ = run_installer(shell, tmp, env, '--check')
                self.assertEqual(rc, 1, out)
                rc, out, _ = run_installer(shell, tmp, env, '--live')
                self.assertEqual(rc, 0, out)
                self.assertEqual(installed.read_bytes(), SOURCE.read_bytes())
                self.assertEqual(stat.S_IMODE(installed.stat().st_mode), 0o644)
                rc, out, _ = run_installer(shell, tmp, env, '--check')
                self.assertEqual(rc, 0, out)

                # 4. Empty layer removes an untouched installed plist.
                empty_tree = stage.staging_tree(empty_plan, stage.build_all(empty_plan, tmp / 'build-empty'))
                stage.sync_tree(tmp / 'stage', empty_tree)
                rc, out, _ = run_installer(shell, tmp, env, '--live')
                self.assertEqual(rc, 0, out)
                self.assertFalse(installed.exists())

                # 5. Pre-existing plist is backed up on takeover and restored on empty-layer rollback.
                prior = plistlib.dumps({'customPriorKey': True}, fmt=plistlib.FMT_XML)
                installed.parent.mkdir(parents=True, exist_ok=True)
                installed.write_bytes(prior)
                installed.chmod(0o644)
                stage.sync_tree(tmp / 'stage', tree)
                rc, out, _ = run_installer(shell, tmp, env, '--live')
                self.assertEqual(rc, 0, out)
                self.assertEqual(installed.read_bytes(), SOURCE.read_bytes())
                saved_prev = tmp / 'root/private/var/db/piano-userland/prev' / DEST.lstrip('/')
                self.assertTrue(saved_prev.is_file())
                self.assertEqual(saved_prev.read_bytes(), prior)

                stage.sync_tree(tmp / 'stage', empty_tree)
                rc, out, _ = run_installer(shell, tmp, env, '--live')
                self.assertEqual(rc, 0, out)
                self.assertEqual(installed.read_bytes(), prior)


if __name__ == '__main__':
    unittest.main()
