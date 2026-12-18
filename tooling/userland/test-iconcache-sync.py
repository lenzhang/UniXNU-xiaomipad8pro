#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Offline host tests for piano-iconcache-sync (GPU-driver-keyed IconServices & Dock cache invalidation)."""

import importlib.util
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
spec = importlib.util.spec_from_file_location('test_stage', HERE / 'test-stage.py')
ts = importlib.util.module_from_file_location if False else importlib.util.module_from_spec(spec)
spec.loader.exec_module(ts)
stage = ts.stage

UNIT = 'piano-iconcache-sync'
LABEL = f'com.unixnu.{UNIT}'
SCRIPT = HERE / f'{UNIT}.sh'
DAEMON = HERE / f'{LABEL}.plist'
SCRIPT_DEST = f'/usr/local/libexec/{UNIT}'
DAEMON_DEST = f'/Library/LaunchDaemons/{DAEMON.name}'
FILES = {
    SCRIPT_DEST: (SCRIPT, '0755', 'file', '-'),
    DAEMON_DEST: (DAEMON, '0644', 'daemon', LABEL),
}
FORBIDDEN = ('killall', 'pkill', 'SIGSTOP')


def iconcache_plan():
    plan = stage.load_manifest(ROOT / 'configs/userland.toml')
    return dict(plan, units=[u for u in plan['units'] if u['name'] == UNIT])


def staged_form(dest, source):
    if dest != DAEMON_DEST:
        return source.read_bytes()
    job = plistlib.loads(source.read_bytes())
    return dict(job, ProgramArguments=job['ProgramArguments'][1:])


LAUNCHCTL_STUB = r'''#!/bin/sh
db=$STUB_DB
printf 'launchctl %s\n' "$*" >> "$db"
cmd=$1
target=$2
case "$cmd" in
  print)
    grep -qxF "loaded $target" "$db" && exit 0
    exit 113
    ;;
  kickstart)
    # kickstart -k <domain/label>
    svc=$3
    grep -qxF "loaded $svc" "$db" && exit 0
    exit 113
    ;;
esac
exit 2
'''

NOTIFYUTIL_STUB = r'''#!/bin/sh
printf 'notifyutil %s\n' "$*" >> "$STUB_DB"
exit 0
'''


class IconCacheSyncTests(unittest.TestCase):
    def assertStaged(self, dest, source, data):
        expected = staged_form(dest, source)
        self.assertEqual(plistlib.loads(data) if isinstance(expected, dict) else data, expected, dest)

    def test_source_daemon_and_shell_syntax(self):
        self.assertTrue(SCRIPT.is_file() and not SCRIPT.is_symlink())
        self.assertTrue(DAEMON.is_file() and not DAEMON.is_symlink())
        script_text = SCRIPT.read_text()
        for word in FORBIDDEN:
            self.assertNotIn(word, script_text)
        for sh in ('/bin/sh', shutil.which('dash')):
            if not sh:
                continue
            r = subprocess.run([sh, '-n', str(SCRIPT)], capture_output=True, text=True, timeout=15)
            self.assertEqual(r.returncode, 0, r.stderr)

        job = plistlib.loads(DAEMON.read_bytes())
        self.assertEqual(job['Label'], LABEL)
        self.assertEqual(job['ProgramArguments'], ['/bin/sh', SCRIPT_DEST])
        self.assertNotIn('Program', job)
        self.assertIs(job['RunAtLoad'], True)
        self.assertIs(job['LaunchOnlyOnce'], True)
        if Path('/usr/bin/plutil').exists():
            res = subprocess.run(['/usr/bin/plutil', '-lint', str(DAEMON)],
                                 capture_output=True, text=True, timeout=30)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_manifest_plan_and_staging_tree(self):
        units = iconcache_plan()['units']
        self.assertEqual(len(units), 1)
        [unit] = units
        self.assertTrue(unit['on'])
        self.assertTrue(unit['default_on'])
        self.assertFalse(unit['planned'])
        self.assertCountEqual([entry['dest'] for entry in unit['files']], FILES.keys())

        plan = iconcache_plan()
        with tempfile.TemporaryDirectory(prefix='iconcache-stage-') as tmp:
            built = stage.build_all(plan, Path(tmp) / 'build')
            tree = stage.staging_tree(plan, built)
        for dest, (source, mode, kind, label) in FILES.items():
            f, data = next((f, data) for f, data in built if f['dest'] == dest)
            self.assertStaged(dest, source, data)
            self.assertIsNone(f['cdhash'])

    def test_driver_fingerprint_purges_poisoned_caches_once_per_driver_change(self):
        with tempfile.TemporaryDirectory(prefix='iconcache-run-') as td:
            tmp = Path(td)
            root = tmp / 'root'
            bin_dir = tmp / 'bin'
            bin_dir.mkdir()
            db_path = tmp / 'stub.db'
            db_path.write_text('')

            for name, body in (('launchctl', LAUNCHCTL_STUB), ('notifyutil', NOTIFYUTIL_STUB),
                               ('logger', '#!/bin/sh\nprintf "logger %s\\n" "$*" >> "$STUB_DB"\nexit 0\n')):
                p = bin_dir / name
                p.write_text(body)
                p.chmod(0o755)

            def run_sync(*args, loaded=()):
                lines = [f'loaded {svc}' for svc in loaded]
                db_path.write_text('\n'.join(lines) + ('\n' if lines else ''))
                env = {
                    'PATH': f'{bin_dir}:/usr/bin:/bin',
                    'PIANO_USERLAND_ROOT': str(root),
                    'PIANO_ICONCACHE_UID': '501',
                    'STUB_DB': str(db_path),
                }
                r = subprocess.run(['/bin/sh', str(SCRIPT), *args], env=env, capture_output=True, text=True, timeout=30)
                calls = [l for l in db_path.read_text().splitlines() if not l.startswith('loaded ')]
                return r, calls

            # Seed poisoned IconServices & Dock caches + unrelated user/system caches that MUST survive.
            store_dir = root / 'Library/Caches/com.apple.iconservices.store'
            store_dir.mkdir(parents=True)
            poisoned_unit = store_dir / 'DEAD-BEEF-podcasts.isdata'
            poisoned_info = store_dir / 'store-info.plist'
            poisoned_unit.write_bytes(b'poisoned-transparent-podcasts')
            poisoned_info.write_bytes(b'<plist/>')
            unrelated_sys = root / 'Library/Caches/com.apple.other/keep.dat'
            unrelated_sys.parent.mkdir(parents=True)
            unrelated_sys.write_bytes(b'keep-sys')

            user_c = root / 'private/var/folders/ab/cd1234/C'
            (user_c / 'com.apple.iconservices').mkdir(parents=True)
            user_index = user_c / 'com.apple.iconservices/store.index'
            user_index.write_bytes(b'poisoned-spotlight-32x32')
            agent_cache = user_c / 'com.apple.iconservicesagent/com.apple.metal/functions.data'
            agent_cache.parent.mkdir(parents=True)
            agent_cache.write_bytes(b'old-agent-metal-cache')
            dock_cache = user_c / 'com.apple.dock.iconcache.501'
            dock_cache.write_bytes(b'poisoned-books-stocks-dock')
            unrelated_user = user_c / 'com.apple.Safari/keep.cache'
            unrelated_user.parent.mkdir(parents=True)
            unrelated_user.write_bytes(b'keep-safari')

            stamp = root / 'private/var/db/piano-userland/iconcache-sync/driver.sha256'

            # 1. Without a Piano GPU bundle installed, nothing is cleared and no stamp is written.
            r0, calls0 = run_sync()
            self.assertEqual(r0.returncode, 0, r0.stdout + r0.stderr)
            self.assertTrue(poisoned_unit.exists())
            self.assertFalse(stamp.exists())
            self.assertEqual(calls0, [])

            # 2. Install Step 73 GPU bundle (symlinked /System/Library/Extensions -> /private/var/ngpu/... as on pad1).
            real_bundle = root / 'private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS'
            real_bundle.mkdir(parents=True)
            (real_bundle / 'NativeAdrenoMetal').write_bytes(b'pure-plugin-v73')
            (real_bundle / 'libpiano_a830_direct.dylib').write_bytes(b'direct-backend-v73')
            sle = root / 'System/Library/Extensions'
            sle.mkdir(parents=True)
            (sle / 'NativeAdrenoMetal.bundle').symlink_to(real_bundle.parent.parent)

            loaded_live = (
                'system/com.apple.iconservices.iconservicesd',
                'gui/501',
                'gui/501/com.apple.iconservices.iconservicesagent',
                'gui/501/com.apple.Dock.agent',
                'gui/501/com.apple.campo',
            )
            r1, calls1 = run_sync(loaded=loaded_live)
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            # Store directory itself stays (preserving _iconservices ownership), poisoned contents are gone!
            self.assertTrue(store_dir.is_dir())
            self.assertFalse(poisoned_unit.exists())
            self.assertFalse(poisoned_info.exists())
            self.assertFalse(user_index.exists())
            self.assertFalse(agent_cache.exists())
            self.assertFalse(dock_cache.exists())
            # Unrelated caches untouched.
            self.assertEqual(unrelated_sys.read_bytes(), b'keep-sys')
            self.assertEqual(unrelated_user.read_bytes(), b'keep-safari')
            self.assertTrue(stamp.is_file())
            fp_v73 = stamp.read_text().strip()
            self.assertTrue(len(fp_v73) == 64)
            self.assertIn('notifyutil -p com.apple.iconservicesd.clearCache.immediately', calls1)
            self.assertIn('launchctl kickstart -k system/com.apple.iconservices.iconservicesd', calls1)
            self.assertIn('launchctl kickstart -k gui/501/com.apple.iconservices.iconservicesagent', calls1)
            self.assertIn('launchctl kickstart -k gui/501/com.apple.Dock.agent', calls1)
            self.assertIn('launchctl kickstart -k gui/501/com.apple.campo', calls1)

            # 3. Repopulate warm caches and run again with the SAME v73 driver -> 100% no-op!
            warm_unit = store_dir / 'GOOD-73-podcasts.isdata'
            warm_unit.write_bytes(b'real-colored-podcasts')
            user_index.parent.mkdir(parents=True, exist_ok=True)
            user_index.write_bytes(b'warm-index')
            dock_cache.write_bytes(b'warm-dock')

            r2, calls2 = run_sync(loaded=loaded_live)
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            self.assertEqual(warm_unit.read_bytes(), b'real-colored-podcasts')
            self.assertEqual(user_index.read_bytes(), b'warm-index')
            self.assertEqual(dock_cache.read_bytes(), b'warm-dock')
            self.assertEqual(calls2, [])

            # 4. Upgrade libpiano_a830_direct.dylib to v74 (outer NativeAdrenoMetal unchanged) at early boot (before gui/501):
            #    purges caches again, updates stamp, kickstarts only loaded system iconservicesd, no gui errors!
            (real_bundle / 'libpiano_a830_direct.dylib').write_bytes(b'direct-backend-v74')
            r3, calls3 = run_sync(loaded=('system/com.apple.iconservices.iconservicesd',))
            self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
            self.assertFalse(warm_unit.exists())
            self.assertFalse(user_index.exists())
            self.assertFalse(dock_cache.exists())
            self.assertNotEqual(stamp.read_text().strip(), fp_v73)
            self.assertIn('launchctl kickstart -k system/com.apple.iconservices.iconservicesd', calls3)
            self.assertFalse(any('kickstart -k gui/' in c for c in calls3), calls3)

            # 5. Kill switch (`off`) leaves caches untouched even when driver changes.
            (stamp.parent / 'off').touch()
            warm_unit.write_bytes(b'kept-by-killswitch')
            (real_bundle / 'libpiano_a830_direct.dylib').write_bytes(b'direct-backend-v75')
            r4, calls4 = run_sync(loaded=loaded_live)
            self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)
            self.assertEqual(warm_unit.read_bytes(), b'kept-by-killswitch')
            self.assertFalse(any(c.startswith(('notifyutil ', 'launchctl kickstart')) for c in calls4), calls4)

            # 6. --status prints fingerprint and state without modifying anything.
            (stamp.parent / 'off').unlink()
            r5, calls5 = run_sync('--status')
            self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
            self.assertIn('driver=', r5.stdout)
            self.assertIn('recorded=', r5.stdout)
            self.assertEqual(calls5, [])

    def test_install_sh_check_and_rollback(self):
        plan = iconcache_plan()
        empty_plan = stage.load_manifest(ROOT / 'configs/userland-none.toml')
        for shell in ts.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory(prefix='iconcache-install-') as tmp:
                rig = ts.Rig(Path(tmp), shell)
                staging = rig.tmp / 'stage'
                tree = stage.staging_tree(plan, stage.build_all(plan, rig.tmp / 'build'))
                empty_tree = stage.staging_tree(empty_plan, stage.build_all(empty_plan, rig.tmp / 'build-empty'))
                stage.sync_tree(staging, tree)

                rc, out = rig.run('--boot')
                self.assertEqual(rc, 0, out)
                self.assertIn(f'bootstrap system {rig.root(DAEMON_DEST)}', rig.calls)
                self.assertEqual(rig.loaded(), {f'system/{LABEL}'})
                for dest, (source, mode, _, _) in FILES.items():
                    installed = rig.root(dest)
                    self.assertFalse(installed.is_symlink())
                    self.assertStaged(dest, source, installed.read_bytes())
                    self.assertEqual(stat.S_IMODE(installed.stat().st_mode), int(mode, 8))

                rc, out = rig.run('--check')
                self.assertEqual(rc, 0, out)

                stage.sync_tree(staging, empty_tree)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertIn(f'bootout system/{LABEL}', rig.calls)
                self.assertEqual(rig.loaded(), set())
                for dest in FILES:
                    self.assertFalse(rig.root(dest).exists())


if __name__ == '__main__':
    unittest.main()
