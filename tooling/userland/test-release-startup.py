#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The release's two apply scripts across the startup layouts, on a scratch tablet: stage.APPLY goes from the supervisor kit to the
two helpers, the composer's rollback archive goes back. Kills of the installer and of the stage publication included."""
import fcntl
import importlib.util
from pathlib import Path
import runpy
import subprocess
import time
import unittest

spec = importlib.util.spec_from_file_location('startup_jobs', Path(__file__).with_name('test-startup-jobs.py'))
layouts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(layouts)
fixtures, stage = layouts.fixtures, layouts.stage
STAGING = '/private/var/piano/userland'
LOG = layouts.STATE + '/live.log'

# mv does its work, then ends the installer or the publisher once: $KILL_AT is a pattern for its last argument.
MV = r'''#!/bin/sh
/bin/mv "$@" || exit $?
for last; do :; done
case "$last" in ${KILL_AT:-none}) ;; *) exit 0 ;; esac
pid=$PPID
while [ "$pid" -gt 1 ]; do
    case "$(ps -o command= -p "$pid")" in
        *install-rollback.sh\ --live|*install.sh\ --live|*publish.sh\ *)
            if mkdir "$LAUNCHD/killed" 2>/dev/null; then kill -KILL "$pid"; fi; exit 0 ;;
    esac
    pid=$(ps -o ppid= -p "$pid" | tr -d ' ')
done
'''


class ReleaseStartup(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.jobs = layouts.StartupJobs('rig')
        layouts.StartupJobs.setUpClass()
        cls.addClassCleanup(layouts.StartupJobs.doClassCleanups)
        cls.compose = runpy.run_path(str(Path(__file__).parents[1] / 'release/compose-step36p16.py'))

    def tablet(self, name):
        """The supervisor kit installed and published, eight tasks off, and the new kit's release beside it."""
        self.rig = self.jobs.rig(name)
        fixtures.write(self.rig.tmp / 'bin/id', '#!/bin/sh\necho 0\n', 0o755)
        fixtures.write(self.rig.tmp / 'bin/mv', MV, 0o755)
        self.old = self.jobs.install_supervisor_kit(self.rig)
        self.jobs.switch_off(self.rig)
        self.library = self.jobs.library(self.rig.root('/'))
        stage.sync_tree(self.rig.root(STAGING), self.old)
        self.new = self.rig.files(self.jobs.new_units())
        archive = stage.deterministic_tar(self.new, 'userland')
        fixtures.write(self.rig.tmp / 'release/userland-update.tar', archive)
        apply = fixtures.write(self.rig.tmp / 'release/apply-update.sh', stage.APPLY.format(staging=STAGING, tar_sha=stage.sha(archive)))
        prior = self.rig.tmp / 'prior'
        fixtures.write(prior / 'userland-update.tar', stage.deterministic_tar(self.old, 'userland'))
        fixtures.write(prior / 'kernel.macho.trustcache', b'fixture')
        self.pins = {}
        self.compose['archive_rollback'](prior, self.rig.tmp / 'rollback', self.pins, STAGING)
        return apply, self.rig.tmp / 'rollback/apply-update.sh'

    def invoke(self, script, kill_at=''):
        result = subprocess.run(['/bin/sh', script], env=dict(self.rig.env, KILL_AT=kill_at), capture_output=True, text=True, timeout=60)
        deadline = time.monotonic() + 30
        with self.rig.root(layouts.STATE + '/install.lock').open('rb') as lock:
            while time.monotonic() < deadline:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    return result, self.rig.root(LOG).read_text()
                except BlockingIOError:
                    time.sleep(0.05)
        self.fail('the installer did not release its lock')

    def sums(self, path=STAGING):
        return (self.rig.root(path) / 'SHA256SUMS').read_bytes()

    def assert_supervisor_layout(self, result, log):
        self.assertEqual(result.returncode, 0, result.stderr + log)
        self.assertIn('--live done: ok', log)
        self.assertIn('apply-update.sh: startup handoff complete (live: ok', log)
        self.assertEqual(self.jobs.library(self.rig.root('/')), self.library)
        self.assertFalse(self.rig.root(layouts.SYSTEM_JOB).exists())
        self.assertEqual(self.sums(), self.old['SHA256SUMS'][0])
        self.assertEqual(self.sums(STAGING + '.prev'), self.new['SHA256SUMS'][0])
        self.assertEqual(list(self.rig.root(STAGING).parent.glob('.piano-update.*')), [])

    def test_apply_and_rollback(self):
        apply, rollback = self.tablet('release-plain')
        self.assertEqual(set(self.pins['userland_rollback']),
                         {'apply-update.sh', 'install-rollback.sh', 'kernel.macho.trustcache', 'userland-update.tar'})
        (self.rig.tmp / 'launchd/calls').write_text('')
        result, log = self.invoke(apply)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('--live done: ok', log)
        self.assertEqual(self.jobs.library(self.rig.root('/')), set())
        self.assertEqual(self.sums(), self.new['SHA256SUMS'][0])
        self.assertEqual(list(self.rig.root(STAGING).parent.glob('.piano-update.*')), [])
        self.assert_supervisor_layout(*self.invoke(rollback))
        self.assertFalse([call for call in (self.rig.tmp / 'launchd/calls').read_text().splitlines() if call.split()[0] in ('bootstrap', 'bootout', 'enable', 'disable')])

    def test_the_start_after_an_update_is_macos_with_another_default(self):
        """The updater restarts once more after the apply: a default of HyperOS or Ubuntu (docs/boot-flag.md) must not take that start."""
        apply, _ = self.tablet('release-default')
        flag, sysctl = self.rig.tmp / 'flag', self.rig.tmp / 'bin/sysctl'
        fixtures.write(sysctl, sysctl.read_text().replace('#!/bin/sh\n', '#!/bin/sh\n' + f'''case "$*" in
"-n machdep.piano_bootflag") cat {flag}; exit ;;
"-w machdep.piano_bootflag="*) echo "${{2#*=}} over $(cat {flag})" >{flag}; exit ;;
esac
''', 1) if sysctl.exists() else f'''#!/bin/sh
case "$*" in
"-n machdep.piano_bootflag") cat {flag}; exit ;;
"-w machdep.piano_bootflag="*) echo "${{2#*=}} over $(cat {flag})" >{flag}; exit ;;
esac
exit 1
''', 0o755)
        # default HyperOS (v2, v1) and Ubuntu; then: no default, once maintenance, once HyperOS, not ours
        for byte, left in ((228, '2 over 228'), (164, '2 over 164'), (232, '2 over 232'), (0, '0'), (176, '176'), (180, '180'),
                           (225, '225'), (229, '229'), (177, '177')):
            with self.subTest(byte=byte):
                flag.write_text(f'{byte}\n')
                result, log = self.invoke(apply)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn('--live done: ok', log)
                self.assertEqual(flag.read_text().strip(), left)

    def test_a_killed_apply_is_finished_by_the_next_boot(self):
        apply, _ = self.tablet('release-cut')
        _, log = self.invoke(apply, kill_at='*/LaunchDaemons/com.unixnu.piano-system.plist')
        self.assertTrue((self.rig.tmp / 'launchd/killed').is_dir())
        self.assertNotIn('--live done', log)
        self.assertEqual(self.sums(), self.new['SHA256SUMS'][0])   # published first: the old boot job runs the new installer
        self.jobs.check_cut(self.rig.root('/'), self.library)
        code, log = self.rig.run('--boot', self.rig.root(STAGING) / 'install.sh')
        self.assertEqual(code, 0, log)
        self.assertEqual(self.jobs.library(self.rig.root('/')), set())

    def test_a_rollback_goes_on_after_its_installer_or_its_publisher_is_killed(self):
        for name, kill_at in (('installer', '*/com.unixnu.piano-system-support.plist'), ('publisher', '*/private/var/piano/userland.prev')):
            with self.subTest(killed=name):
                apply, rollback = self.tablet('release-' + name)
                self.assertEqual(self.invoke(apply)[0].returncode, 0)
                result, log = self.invoke(rollback, kill_at)
                self.assertTrue((self.rig.tmp / 'launchd/killed').is_dir(), log)
                self.assertIn('worker interrupted (137)', log)
                self.assert_supervisor_layout(result, log)


if __name__ == '__main__':
    unittest.main()
