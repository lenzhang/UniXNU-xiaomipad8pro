#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise checksum-bound startup retirement selections on scratch roots."""

import fcntl
import importlib.util
from pathlib import Path
import plistlib
import runpy
import subprocess
import tempfile
import time
import unittest

spec = importlib.util.spec_from_file_location('startup_release_fixtures', Path(__file__).with_name('test-stage.py'))
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
stage = fixtures.stage
MONITOR = '/Applications/PianoMonitor.app'
AGENTS = MONITOR + '/Contents/Library/LaunchAgents'
CATALOG = '/usr/local/libexec/piano-startup-retired.tsv'
CHOICES = '/Library/Preferences/com.unixnu.piano.startup-migrated'
TRANSITION = '/Library/Preferences/com.unixnu.piano.startup-transition'
STAGING = '/private/var/piano/userland'
STATE = '/private/var/db/piano-userland'
WIFI = 'com.unixnu.piano-wifi-supplicant'
SYSTEM_SUPPORT = 'com.unixnu.piano-system-support'


class ReleaseStartup(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='release-startup-')
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name)
        self.rig = fixtures.Rig(self.tmp, '/bin/sh')
        self.launchd = self.tmp / 'launchd'
        (self.launchd / 'loaded').write_text('gui/0\ngui/501\n')
        launchctl = self.tmp / 'bin/launchctl'
        ctl = launchctl.read_text().replace('  print) grep -qxF "$2" "$L/loaded" || exit 113 ;;', '''
  asuser) cat "$L/status.$2" ;;
  print) grep -qxF "$2" "$L/loaded" || exit 113
    if [ -f "$L/paths/$2" ]; then printf '\\tpath = %s\\n' "$(cat "$L/paths/$2")"; fi ;;''')
        ctl = ctl.replace('    echo "$2/$label" >> "$L/loaded" ;;', '''
    mkdir -p "$L/paths/$2"
    printf '%s\\n' "${3#"$PIANO_USERLAND_ROOT"}" > "$L/paths/$2/$label"
    echo "$2/$label" >> "$L/loaded" ;;''')
        launchctl.write_text(ctl)
        self.support = fixtures.build_c(self.tmp / 'build', 'PianoSupport', '''
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "sync-volume")) return 0;
    if (argc == 4 && !strcmp(argv[1], "exchange")) return renamex_np(argv[2], argv[3], RENAME_SWAP) != 0;
    return 1;
}
''').read_bytes()

    def monitor(self, version, labels=()):
        app = self.tmp / version / 'PianoMonitor.app'
        fixtures.write(app / 'Contents/MacOS/PianoMonitor', self.support, 0o755)
        fixtures.write(app / 'Contents/Info.plist', plistlib.dumps({
            'CFBundleIdentifier': 'com.unixnu.piano-monitor', 'CFBundleExecutable': 'PianoMonitor',
            'CFBundlePackageType': 'APPL', 'CFBundleVersion': version,
        }))
        for label in labels:
            fixtures.write(app / f'Contents/Library/LaunchAgents/{label}.plist',
                           fixtures.job_plist(label, ['/usr/bin/true'], LimitLoadToSessionType='Aqua'))
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', app],
                       check=True, capture_output=True, timeout=30)
        return ('piano-monitor-app', True,
                [(f'{MONITOR}/{p.relative_to(app)}', f'{p.stat().st_mode & 0o777:04o}', p.read_bytes())
                 for p in sorted(app.rglob('*')) if p.is_file()])

    def successor(self, units, retirements):
        catalog = ''.join(f'{scope}\t{label}\n' for scope, label in
                          dict.fromkeys((scope, label) for scope, label, _ in retirements)).encode()
        tree = self.rig.files([*units, ('piano-support', True, [
            (CATALOG, '0644', catalog),
            ('/usr/local/libexec/PianoSupport', '0755', self.support),
        ])])
        name = 'release-startup-retirements.tsv'
        data = ''.join(f'{scope}\t{label}\t{dest}\n' for scope, label, dest in retirements).encode()
        tree[name] = (data, 0o644)
        sums, mode = tree['SHA256SUMS']
        tree['SHA256SUMS'] = (sums + f'{stage.sha(data)}  {name}\n'.encode(), mode)
        stage.sync_tree(self.tmp / 'stage', tree)
        return tree

    def install(self):
        rc, log = self.rig.run('--live')
        self.assertEqual(rc, 0, log)

    def bundle(self, tree, name):
        archive = stage.deterministic_tar(tree, 'userland')
        path = fixtures.write(self.tmp / name / 'userland-update.tar', archive)
        digest = stage.sha(archive)
        apply = (stage.startup_apply(STAGING, digest) if 'release-startup-retirements.tsv' in tree
                 else stage.APPLY.format(staging=STAGING, tar_sha=digest))
        return fixtures.write(path.with_name('apply-update.sh'), apply)

    def invoke(self, script, *, kill_job=''):
        result = subprocess.run(['/bin/sh', script], env=dict(self.rig.env, KILL_JOB=kill_job),
                                capture_output=True, text=True, timeout=30)
        deadline = time.monotonic() + 20
        with self.rig.root(STATE + '/install.lock').open('rb') as lock:
            while time.monotonic() < deadline:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    return result
                except BlockingIOError:
                    time.sleep(0.05)
        self.fail('installer did not release its lock')

    def handoff_fixture(self):
        def daemon(label):
            return ('/Library/LaunchDaemons/' + label + '.plist', '0644',
                    fixtures.job_plist(label, ['/usr/bin/true']))

        fixtures.write(self.tmp / 'bin/id', '#!/bin/sh\necho 0\n', 0o755)
        ctl = self.tmp / 'bin/launchctl'
        ctl.rename(ctl.with_name('modeled-launchctl'))
        fixtures.write(ctl, r'''#!/bin/sh
"${0%/*}/modeled-launchctl" "$@" || exit $?
[ "$1" = bootout ] && [ "$2" = "${KILL_JOB:-}" ] || exit 0
pid=$PPID
installer=
while [ -n "$pid" ] && [ "$pid" -gt 1 ]; do
    case "$(ps -o command= -p "$pid")" in
        *"install.sh --live"|*"install-rollback.sh --live") installer=$pid ;;
    esac
    pid=$(ps -o ppid= -p "$pid" | tr -d ' ')
done
[ -n "$installer" ] || exit 1
if mkdir "$LAUNCHD/killed" 2>/dev/null; then kill -KILL "$installer"; fi
''', 0o755)
        legacy = daemon(WIFI)
        old = self.rig.files([('wifi', True, [legacy])])
        self.install()
        stage.sync_tree(self.rig.root(STAGING), old)
        old_apply = self.bundle(old, 'old')
        fixtures.write(old_apply.with_name('kernel.macho.trustcache'), b'fixture cache')
        new = self.successor([('system-support', True, [daemon(SYSTEM_SUPPORT)])],
                             [('system', WIFI, legacy[0])])
        return old_apply, self.bundle(new, 'new')

    def assert_handoff(self, result, expected, retired):
        self.assertTrue((self.launchd / 'killed').is_dir(), result)
        log = self.rig.root(STATE + '/live.log').read_text()
        self.assertIn('worker interrupted', log)
        self.assertIn(f'system/{expected}', self.rig.loaded(), log)
        self.assertNotIn(f'system/{retired}', self.rig.loaded(), log)
        self.assertFalse(self.rig.root(TRANSITION).exists(), log)
        self.assertIn('--live done: ok', log)
        self.assertIn('startup handoff complete', log)
        self.assertEqual(result.returncode, 0, result.stderr)

    def kill_publisher_after(self, script, rename):
        source = script.read_text()
        self.assertEqual(source.count(rename), 1)
        script.write_text(source.replace(rename, rename + '''
if mkdir "$LAUNCHD/publisher-killed" 2>/dev/null; then kill -KILL "$$"; fi'''))

    def test_embedded_only_release_captures_aqua_approval_and_disable(self):
        pending = 'com.unixnu.piano-camera-default'
        unregistered = 'com.unixnu.piano-aerial-idle-still'
        disabled = 'com.unixnu.piano-rotated'
        labels = (pending, unregistered, disabled)
        (self.launchd / 'status.501').write_text(
            f'{pending}.plist status=2\n{unregistered}.plist status=0\n{disabled}.plist status=1\n')
        (self.launchd / 'disabled').write_text(f'gui/501/{disabled}\n')
        self.rig.files([self.monitor('1', labels)])
        self.install()
        self.successor([self.monitor('2')], [('aqua', label, f'{AGENTS}/{label}.plist') for label in labels])
        self.install()

        self.assertCountEqual(self.rig.root(CHOICES).read_text().splitlines(), [
            f'gui/501 {pending} pending', f'gui/501 {unregistered} unregistered', f'gui/501 {disabled} disabled',
        ])

    def test_retirement_stops_only_loaded_paths_selected_by_release(self):
        retained = 'com.unixnu.piano-rotated'
        retired = 'com.unixnu.piano-aerial-idle-still'
        self.rig.files([self.monitor('1', (retained, retired))])
        self.install()
        loaded = {}
        for label in (retained, retired):
            path = f'/Library/LaunchAgents/{label}.plist'
            fixtures.write(self.rig.root(path), fixtures.job_plist(label, ['/usr/bin/true']))
            job = f'gui/501/{label}'
            fixtures.write(self.launchd / 'paths' / job, path + '\n')
            loaded[job] = path
        with (self.launchd / 'loaded').open('a') as stream:
            stream.writelines(job + '\n' for job in loaded)
        (self.launchd / 'status.501').write_text(f'{retained}.plist status=0\n{retired}.plist status=0\n')
        self.successor([self.monitor('2')], [
            ('aqua', retained, f'{AGENTS}/{retained}.plist'),
            ('aqua', retired, f'{AGENTS}/{retired}.plist'),
            ('aqua', retired, loaded[f'gui/501/{retired}']),
        ])
        self.install()

        self.assertIn(f'gui/501/{retained}', self.rig.loaded())
        self.assertTrue(self.rig.root(loaded[f'gui/501/{retained}']).is_file())
        self.assertNotIn(f'gui/501/{retired}', self.rig.loaded())
        self.assertFalse(self.rig.root(loaded[f'gui/501/{retired}']).exists())

    def test_app_registered_agent_stops_for_its_bundle_path_only(self):
        retired, retained = 'com.unixnu.piano-aerial-idle-still', 'com.unixnu.piano-camera-default'
        self.rig.files([self.monitor('1', (retired, retained))])
        self.install()
        jobs = [f'gui/501/{label}' for label in (retired, retained)]
        for job in jobs:
            fixtures.write(self.launchd / 'paths' / job, '(submitted by smd.123)\n')
        with (self.launchd / 'loaded').open('a') as stream:
            stream.writelines(job + '\n' for job in jobs)
        (self.launchd / 'status.501').write_text(f'{retired}.plist status=1\n{retained}.plist status=1\n')
        self.successor([self.monitor('2')], [
            ('aqua', retired, f'{AGENTS}/{retired}.plist'),
            ('aqua', retained, f'/Library/LaunchAgents/{retained}.plist'),
        ])
        self.install()

        self.assertNotIn(jobs[0], self.rig.loaded())
        self.assertIn(jobs[1], self.rig.loaded())

    def test_apply_recovers_after_installer_is_killed_at_legacy_bootout(self):
        _, apply = self.handoff_fixture()
        old_sums = (self.rig.root(STAGING) / 'SHA256SUMS').read_bytes()
        new_sums = (self.tmp / 'stage/SHA256SUMS').read_bytes()
        self.kill_publisher_after(apply, '    mv "$S" "$S.prev"')
        result = self.invoke(apply, kill_job=f'system/{WIFI}')
        self.assert_handoff(result, SYSTEM_SUPPORT, WIFI)
        self.assertTrue((self.launchd / 'publisher-killed').is_dir())
        self.assertEqual((self.rig.root(STAGING) / 'SHA256SUMS').read_bytes(), new_sums)
        self.assertEqual((self.rig.root(STAGING + '.prev') / 'SHA256SUMS').read_bytes(), old_sums)

    def test_rollback_recovers_after_installer_is_killed_at_supervisor_bootout(self):
        old, apply = self.handoff_fixture()
        old_sums = (self.rig.root(STAGING) / 'SHA256SUMS').read_bytes()
        new_sums = (self.tmp / 'stage/SHA256SUMS').read_bytes()
        self.assertEqual(self.invoke(apply).returncode, 0)
        self.assertIn(f'system/{SYSTEM_SUPPORT}', self.rig.loaded())
        compose = runpy.run_path(str(Path(__file__).parents[1] / 'release/compose-step36p16.py'))
        rollback = self.tmp / 'rollback'
        compose['archive_rollback'](old.parent, rollback, {}, startup_staging=STAGING)
        script = rollback / 'apply-update.sh'
        self.kill_publisher_after(script, 'mv "$work/new" "$S"')
        result = self.invoke(script, kill_job=f'system/{SYSTEM_SUPPORT}')
        self.assert_handoff(result, WIFI, SYSTEM_SUPPORT)
        self.assertTrue((self.launchd / 'publisher-killed').is_dir())
        self.assertEqual((self.rig.root(STAGING) / 'SHA256SUMS').read_bytes(), old_sums)
        self.assertEqual((self.rig.root(STAGING + '.prev') / 'SHA256SUMS').read_bytes(), new_sums)

    def test_successful_apply_and_rollback_remove_the_verified_work(self):
        old, apply = self.handoff_fixture()
        staging_parent = self.rig.root(STAGING).parent
        result = self.invoke(apply)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(list(staging_parent.glob('.piano-update.*')), [])

        compose = runpy.run_path(str(Path(__file__).parents[1] / 'release/compose-step36p16.py'))
        rollback = self.tmp / 'rollback'
        compose['archive_rollback'](old.parent, rollback, {}, startup_staging=STAGING)
        result = self.invoke(rollback / 'apply-update.sh')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(list(staging_parent.glob('.piano-update.*')), [])


if __name__ == '__main__':
    unittest.main()
