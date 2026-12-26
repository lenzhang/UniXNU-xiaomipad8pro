#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Rehearse the real staged install/remove paths with an isolated launchd model.
Never calls the host's launchctl or modifies the host's disabled overrides.
"""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('stage_tests', HERE / 'test-stage.py')
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
AGENT = subprocess.check_output(['git', 'show', 'a0c924bea:tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-passd-policy.plist'],
                                cwd=HERE, timeout=15)

LAUNCHCTL = '''#!/usr/bin/env python3
import json, os, pathlib, signal, sys, time
p = pathlib.Path(os.environ['LAUNCHD'])
s = json.loads((p / 'model.json').read_text())
a = sys.argv[1:]
with (p / 'calls').open('a') as f: f.write(' '.join(a) + '\\n')
if s.get('fail') == a[0]: sys.exit(5)
reply = s.get('reads', {}).get(' '.join(a))
if reply:
    rc, text = reply
    print(text, file=sys.stderr if rc else sys.stdout, flush=True)
    if rc == 'interrupt': os.kill(os.getpid(), signal.SIGTERM)
    if rc == 'hang': time.sleep(30)
    sys.exit(rc)
rc = 0
if a[0] == 'print':
    if a[1] == s.get('print_error'):
        print('5: Input/output error', file=sys.stderr)
        sys.exit(5)
    if s.get('logout_on') == a[1]:
        s.update(gui=False, loaded=[])
    rc = 0 if (a[1] == 'gui/501' and s['gui']) or a[1] in s['loaded'] else 113
    if rc == 0: print(a[1] + ' = {\\n}')
elif a[0] == 'print-disabled':
    if a[1] == 'gui/501' and not s['gui']: sys.exit(113)
    print('disabled services = {')
    for label, v in s['overrides'].items(): print('  "' + label + '" => ' + str(v).lower())
    print('}')
elif a[0] in ('enable', 'disable'):
    receipt = pathlib.Path(os.environ['PIANO_USERLAND_ROOT']) / 'private/var/db/piano-userland/receipt.tsv'
    if not receipt.is_file() or 'piano-passd-policy' not in receipt.read_text():
        print('MISSING_POLICY_RECEIPT_BEFORE_OVERRIDE', file=sys.stderr); sys.exit(77)
    if a[1].startswith('gui/501/') and not s['gui']: sys.exit(113)
    s['overrides'][a[1].rsplit('/', 1)[1]] = a[0] == 'disable'
elif a[0] == 'bootout':
    s['loaded'] = [x for x in s['loaded'] if x != a[1]]
    if s.get('error_after_bootout'): s['print_error'] = a[1]
    if a[1] in s.get('bootout_races', []):
        print('Boot-out failed: 3: No such process', file=sys.stderr)
        rc = 3
elif a[0] == 'bootstrap':
    label = pathlib.Path(a[2]).stem
    if s['overrides'].get(label): sys.exit(119)
    s['loaded'].append(a[1] + '/' + label)
elif a[0] != 'kickstart': rc = 64
(p / 'model.json').write_text(json.dumps(s))
sys.exit(rc)
'''


class PolicyTests(unittest.TestCase):
    def rig(self, tmp, shell, *, gui=True, prior=None, loaded=True):
        rig = base.Rig(tmp, shell)
        base.write(tmp / 'bin/launchctl', LAUNCHCTL, 0o755)
        base.write(tmp / 'bin/id', '#!/bin/sh\necho "${TEST_UID:-0}"\n', 0o755)
        base.write(tmp / 'bin/sleep', '#!/bin/sh\nexit 0\n', 0o755)
        rig.env['TEST_UID'] = '0'
        state = {'gui': gui, 'overrides': {} if prior is None else {'com.apple.passd': prior},
                 'loaded': ['gui/501/com.apple.passd'] if gui and loaded else []}
        (tmp / 'launchd/model.json').write_text(json.dumps(state))
        rig.files(self.units())
        return rig

    def units(self, on=True):
        """The unit of the kits up to Step 3.6.94, which a rollback installs: with an agent in Piano Monitor's bundle. (The unit of
        this tree has no agent; test-startup-jobs.py installs it.)"""
        return [('piano-passd-policy', on, [
            ('/usr/local/libexec/piano-passd-policy', '0755', (HERE / 'piano-passd-policy.sh').read_bytes()),
            ('/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist', '0644',
             AGENT)])]

    def model(self, rig, **changes):
        p = rig.tmp / 'launchd/model.json'
        state = json.loads(p.read_text())
        if changes:
            state.update(changes)
            p.write_text(json.dumps(state))
        return state

    def policy(self, rig, mode, uid='501'):
        return subprocess.run([rig.shell, str(rig.root('/usr/local/libexec/piano-passd-policy')), mode],
                              env={**rig.env, 'TEST_UID': uid}, capture_output=True, text=True, timeout=10)

    def state(self, rig, name):
        return rig.root('/private/var/db/piano-userland/passd-policy') / name

    def test_boot_and_live_repair_restrictive_state_parent(self):
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell, gui=False)
                state_parent = self.state(rig, 'status').parent.parent
                for mode in ('--boot', '--live'):
                    if mode == '--live':
                        state_parent.chmod(0o700)
                    command = 'umask 077; exec "$@"' if mode == '--boot' else 'exec "$@"'
                    r = subprocess.run([shell, '-c', command, 'fixture', shell,
                                        str(rig.tmp / 'stage/install.sh'), mode],
                                       env=rig.env, capture_output=True, text=True, timeout=15)
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertIn(f'{mode} done: ok', r.stdout)
                    self.assertEqual(state_parent.stat().st_mode & 0o777, 0o711)
                    self.assertEqual(self.state(rig, 'status').parent.stat().st_mode & 0o777, 0o700)
                    self.assertIn('PENDING gui/501 absent', self.state(rig, 'status').read_text())

    def test_installer_matrix(self):
        for shell in base.SHELLS:
            for gui in (False, True):
                for prior in (None, False, True):
                    for loaded in (False, True):
                        with self.subTest(shell=shell, gui=gui, prior=prior, loaded=loaded), tempfile.TemporaryDirectory() as d:
                            rig = self.rig(Path(d), shell, gui=gui, prior=prior, loaded=loaded)
                            rc, out = rig.run('--live')
                            self.assertEqual(rc, 0, out)
                            if not gui:
                                self.assertIn('PENDING', self.state(rig, 'status').read_text())
                                self.assertFalse(self.state(rig, 'original').exists())
                                self.model(rig, gui=True)
                                p = self.policy(rig, '--apply')
                                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                            self.assertEqual(self.state(rig, 'original').read_text().strip(),
                                             'default' if prior is None else str(prior).lower())
                            self.assertTrue(self.model(rig)['overrides']['com.apple.passd'])
                            self.assertNotIn('gui/501/com.apple.passd', self.model(rig)['loaded'])
                            self.assertIn('PASS disabled=true loaded=false', self.state(rig, 'status').read_text())
                            rc, out = rig.run('--live')
                            self.assertEqual(rc, 0, out)
                            p = self.policy(rig, '--apply', '502')
                            self.assertIn('SKIP uid=502', p.stdout)
                            rc, out = rig.run('--check')
                            self.assertEqual(rc, 0, out)
                            rig.files([])
                            rc, out = rig.run('--live')
                            self.assertEqual(rc, 0, out)
                            self.assertFalse(rig.root('/usr/local/libexec/piano-passd-policy').exists())
                            self.assertEqual(self.model(rig)['overrides']['com.apple.passd'], prior is True)
                            self.assertEqual('gui/501/com.apple.passd' in self.model(rig)['loaded'], prior is not True)
                            self.assertFalse(self.state(rig, 'original').exists())
                            self.assertEqual(rig.root('/private/var/db/piano-userland/receipt.tsv').read_text(), '')

    def test_logged_out_removal_retains_unit_until_retry(self):
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell)
                self.assertEqual(rig.run()[0], 0)
                self.model(rig, gui=False, loaded=[])
                rig.files([])
                rc, out = rig.run('--live')
                self.assertEqual(rc, 1, out)
                self.assertTrue(rig.root('/usr/local/libexec/piano-passd-policy').is_file())
                self.assertTrue(rig.root('/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist').is_file())
                self.assertEqual(len(rig.root('/private/var/db/piano-userland/receipt.tsv').read_text().splitlines()), 2)
                self.assertEqual(self.state(rig, 'original').read_text(), 'default\n')
                self.model(rig, gui=True)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertFalse(rig.root('/usr/local/libexec/piano-passd-policy').exists())

    def launchctl_calls(self, rig):
        """Every launchctl call the stub has logged so far (rig.run() resets its own list; a direct --apply does not)."""
        path = rig.tmp / 'launchd/calls'
        return path.read_text().splitlines() if path.exists() else []

    def test_owner_enable_stands(self):
        # A8 (defaults audit, 2026-12-09): once the policy is applied, `launchctl enable gui/501/com.apple.passd` is the owner's
        # switch. Until then the next boot (the installer's --install) and the next login (the Aqua agent's --apply) disabled passd
        # again, so the enable lasted only until the next one.
        for shell in base.SHELLS:
            for prior in (None, False):
                with self.subTest(shell=shell, prior=prior), tempfile.TemporaryDirectory() as d:
                    rig = self.rig(Path(d), shell, prior=prior)
                    rc, out = rig.run('--live')
                    self.assertEqual(rc, 0, out)
                    self.assertTrue(self.state(rig, 'applied').is_file())
                    # the owner runs launchctl enable, and passd is loaded again
                    self.model(rig, overrides={'com.apple.passd': False}, loaded=['gui/501/com.apple.passd'])
                    p = self.policy(rig, '--apply')                 # the Aqua agent at the next login
                    self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                    self.assertIn('policy=owner', p.stdout)
                    self.assertEqual(self.model(rig)['overrides']['com.apple.passd'], False)
                    self.assertIn('gui/501/com.apple.passd', self.model(rig)['loaded'])
                    rc, out = rig.run('--live')                     # the next boot: the installer's --install runs --apply
                    self.assertEqual(rc, 0, out)
                    self.assertEqual(self.model(rig)['overrides']['com.apple.passd'], False)
                    self.assertIn('gui/501/com.apple.passd', self.model(rig)['loaded'])
                    self.assertFalse([c for c in rig.calls if c.startswith('disable ')], rig.calls)
                    rc, out = rig.run('--check')
                    self.assertEqual(rc, 0, out)
                    self.assertIn('policy=owner', self.state(rig, 'status').read_text())
                    rc, out = rig.run('--live')                     # a later install changes nothing either
                    self.assertEqual(rc, 0, out)
                    self.assertFalse([c for c in rig.calls if c.startswith('disable ')], rig.calls)
                    self.assertEqual(self.state(rig, 'original').read_text().strip(), 'default' if prior is None else 'false')
                    # the unit removed from the owner's state: passd stays enabled and loaded, both receipts are gone
                    rig.files([])
                    rc, out = rig.run('--live')
                    self.assertEqual(rc, 0, out)
                    self.assertEqual(self.model(rig)['overrides']['com.apple.passd'], False)
                    self.assertIn('gui/501/com.apple.passd', self.model(rig)['loaded'])
                    self.assertFalse(self.state(rig, 'applied').exists())
                    self.assertFalse(self.state(rig, 'original').exists())

    def test_a_policy_in_force_writes_nothing_again(self):
        # launchd's override database is written once to apply: neither a login nor a boot runs launchctl disable a second time.
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell)
                self.assertEqual(rig.run('--live')[0], 0)
                self.assertEqual([c for c in rig.calls if c.startswith('disable ')], ['disable gui/501/com.apple.passd'])
                self.assertEqual(self.policy(rig, '--apply').returncode, 0)   # the next login
                self.assertEqual(self.policy(rig, '--apply').returncode, 0)   # and the one after
                self.assertEqual([c for c in self.launchctl_calls(rig) if c.startswith('disable ')], ['disable gui/501/com.apple.passd'])
                self.assertEqual(self.policy(rig, '--check').returncode, 0)
                self.assertIn('policy=passd1', self.state(rig, 'status').read_text())

    def test_a_policy_of_an_earlier_version_is_adopted(self):
        # A tablet updated from an earlier layer: the receipt of the original state is there and the policy is in force, but the
        # "applied" receipt is new. The first run of this version adopts the policy without writing launchd's override database.
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell)
                self.assertEqual(rig.run('--live')[0], 0)
                self.state(rig, 'applied').unlink()             # what the earlier version left
                self.assertEqual(self.policy(rig, '--apply').returncode, 0)
                self.assertTrue(self.state(rig, 'applied').is_file())
                self.assertTrue(self.model(rig)['overrides']['com.apple.passd'])
                self.assertEqual(self.policy(rig, '--check').returncode, 0)
                self.assertEqual([c for c in self.launchctl_calls(rig) if c.startswith('disable ')], ['disable gui/501/com.apple.passd'])

    def test_before_the_policy_was_applied_an_enabled_passd_is_no_choice(self):
        # No "applied" receipt: this unit has not acted on the system yet, so an enabled passd is not the owner's answer to it.
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell, prior=False)
                self.assertEqual(rig.run('--live')[0], 0)
                self.assertTrue(self.model(rig)['overrides']['com.apple.passd'])
                self.assertIn('policy=passd1', self.state(rig, 'status').read_text())
                self.assertEqual(self.policy(rig, '--check').returncode, 0)

    def test_failures_do_not_claim_success_or_lose_receipt(self):
        for failure in ('print-disabled', 'disable', 'bootout'):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), '/bin/sh')
                self.model(rig, fail=failure)
                rc, out = rig.run()
                self.assertEqual(rc, 1, out)
                self.assertIn('FAIL', self.state(rig, 'status').read_text())
                if failure != 'bootout':
                    self.assertNotIn('bootout gui/501/com.apple.passd', rig.calls)
        for failure in ('enable', 'bootstrap'):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), '/bin/sh')
                self.assertEqual(rig.run()[0], 0)
                self.model(rig, fail=failure)
                rig.files([])
                rc, out = rig.run('--live')
                self.assertEqual(rc, 1, out)
                self.assertTrue(self.state(rig, 'original').is_file())
                self.assertTrue(rig.root('/usr/local/libexec/piano-passd-policy').is_file())

    def test_apply_tolerates_passd_disappearing_during_bootout(self):
        target = 'gui/501/com.apple.passd'
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh')
            self.model(rig, bootout_races=[target])
            rc, out = rig.run('--live')
            self.assertEqual(rc, 0, out)
            self.assertIn('PASS disabled=true loaded=false', out)
            self.assertNotIn(target, self.model(rig)['loaded'])

    def test_check_rejects_service_io_error_despite_pass_stamp(self):
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell)
                self.assertEqual(rig.run()[0], 0)
                stamp = self.state(rig, 'status')
                self.assertEqual(stamp.read_text(), 'PASS disabled=true loaded=false uid=501 policy=passd1\n')
                self.model(rig, print_error='gui/501/com.apple.passd')
                check = self.policy(rig, '--check')
                rc, log = rig.run('--check')
                self.assertEqual((check.returncode, rc), (1, 1), check.stdout + log)
                self.assertNotIn('PASS', check.stdout + log)
                self.assertNotIn('loaded=false', check.stdout + log)
                self.assertIn('--check done: failed', log)
                self.assertTrue(stamp.read_text().startswith('PASS '))  # --check is read-only
                self.model(rig, print_error=None)
                self.assertEqual(rig.run('--check')[0], 0)

    def assert_read_failed(self, result):
        log = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, log)
        self.assertIn('FAIL', log)
        for word in ('PENDING', 'PASS', 'loaded=false'):
            self.assertNotIn(word, log)

    def test_indeterminate_reads_cannot_certify_a_login(self):
        domain, target = 'gui/501', 'gui/501/com.apple.passd'
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh')
            self.assertEqual(rig.run()[0], 0)
            stamp = self.state(rig, 'status')
            before = stamp.read_bytes()
            for name in (domain, target):
                for failure in ((5, '5: Input/output error'), (13, 'Permission denied'), (1, 'Operation not permitted'),
                                (113, 'Permission denied'), (124, 'Timed out'), ('interrupt', name + ' = {'),
                                (0, ''), (0, name + ' = {\n'), (0, 'gui/502 = {\n}')):
                    with self.subTest(name=name, failure=failure):
                        self.model(rig, reads={'print ' + name: failure})
                        self.assert_read_failed(self.policy(rig, '--check'))
                        self.assertEqual(stamp.read_bytes(), before)
            for body in ('', 'not a listing', 'disabled services = {\n"com.apple.passd" => true',
                         'disabled services = {\n"com.apple.passd" => maybe\n}',
                         'disabled services = {\n"com.apple.passd" => true\n"com.apple.passd" => false\n}'):
                with self.subTest(body=body):
                    self.model(rig, reads={'print-disabled gui/501': [0, body]})
                    self.assert_read_failed(self.policy(rig, '--check'))
                    self.assertEqual(stamp.read_bytes(), before)
            self.model(rig, reads={'print gui/501': [5, '5: Input/output error']})
            for mode in ('--check', '--boot'):
                rc, log = rig.run(mode)
                self.assertEqual(rc, 1, log)
                self.assertNotIn('PENDING', log)
                self.assertNotIn('PASS', log)
            self.assertTrue(stamp.read_text().startswith('FAIL '))
            self.assertFalse(self.state(rig, 'lock').exists())

    def test_missing_targets_and_logout_during_read(self):
        domain, target = 'gui/501', 'gui/501/com.apple.passd'
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh', gui=False)
            missing = [113, 'Bad request.\nCould not find domain for user gui: 501']
            self.model(rig, reads={'print ' + domain: missing})
            for mode in ('--boot', '--check'):
                rc, log = rig.run(mode)
                self.assertEqual(rc, 0, log)
                self.assertIn('PENDING gui/501 absent', log)
                self.assertNotIn('PASS', log)
            self.model(rig, gui=True, reads={'print ' + target: [113, 'Could not find service "com.apple.passd" in domain for user gui: 501']})
            self.assertEqual(self.policy(rig, '--apply').returncode, 0)
            self.model(rig, reads={'print ' + target: [3, ''],
                                   'print-disabled gui/501': [0, 'disabled services = {\n"com.apple.passd" => disabled; extra\n}']})
            self.assertEqual(rig.run('--check')[0], 0)
            for reply in (missing, [5, 'Could not find service "com.apple.passd"'],
                          [113, 'Could not find service "com.apple.passd" in domain for user gui: 502'],
                          [113, 'Could not find service "com.apple.passd"\n5: Input/output error'],
                          [113, 'Could not find service "com.apple.other"']):
                with self.subTest(reply=reply):
                    self.model(rig, reads={'print ' + target: reply})
                    self.assert_read_failed(self.policy(rig, '--check'))
            self.model(rig, reads={'print ' + domain: [113, 'Could not find domain for user gui: 502']})
            self.assert_read_failed(self.policy(rig, '--check'))
            for mode in ('--check', '--apply'):
                self.model(rig, gui=True, reads={}, logout_on=target)
                self.assert_read_failed(self.policy(rig, mode))
                self.assertFalse(self.model(rig)['gui'])
                self.assertEqual(self.launchctl_calls(rig)[-2:], ['print ' + target, 'print ' + domain])
            self.assertTrue(self.state(rig, 'status').read_text().startswith('FAIL '))

    def test_owner_unloaded_and_unreadable_are_different(self):
        target = 'gui/501/com.apple.passd'
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh')
            self.assertEqual(rig.run()[0], 0)
            self.model(rig, overrides={'com.apple.passd': False})
            rc, log = rig.run('--check')
            self.assertEqual(rc, 0, log)
            self.assertIn('PASS disabled=false loaded=false uid=501 policy=owner', log)
            self.model(rig, print_error=target)
            for mode in ('--check', '--apply'):
                self.assert_read_failed(self.policy(rig, mode))
            self.assertTrue(self.state(rig, 'status').read_text().startswith('FAIL '))
            self.assertFalse(any(c.startswith(('disable ', 'bootout ')) for c in self.launchctl_calls(rig)))
            self.model(rig, print_error=None, loaded=[target], overrides={'com.apple.passd': True})
            rc, log = rig.run('--check')
            self.assertEqual(rc, 1, log)
            self.assertIn('FAIL passd remains loaded', log)

    def test_hung_read_is_bounded_and_releases_lock(self):
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh')
            self.assertEqual(rig.run()[0], 0)
            self.model(rig, reads={'print gui/501/com.apple.passd': ['hang', '']})
            self.assert_read_failed(self.policy(rig, '--apply'))  # outer timeout is 10 s
            self.assertFalse(self.state(rig, 'lock').exists())
            self.model(rig, reads={})
            self.assertEqual(self.policy(rig, '--apply').returncode, 0)

    def test_failed_read_after_bootout_and_during_restore_keeps_receipts(self):
        target = 'gui/501/com.apple.passd'
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh', prior=False)
            self.model(rig, error_after_bootout=True)
            rc, log = rig.run()
            self.assertEqual(rc, 1, log)
            self.assertNotIn('PASS', log)
            self.assertFalse(self.state(rig, 'applied').exists())
            self.assertEqual(self.state(rig, 'original').read_text(), 'false\n')
            self.model(rig, print_error=None, error_after_bootout=False)
            self.assertEqual(rig.run()[0], 0)
            receipt = rig.root('/private/var/db/piano-userland/receipt.tsv')
            rows = receipt.read_bytes()
            rig.files([])
            self.model(rig, print_error=target)
            rc, log = rig.run('--live')
            self.assertEqual(rc, 1, log)
            self.assertFalse(any(c.startswith('bootstrap ') for c in rig.calls))
            self.assertEqual(receipt.read_bytes(), rows)
            self.assertTrue(self.state(rig, 'applied').exists())
            self.assertEqual(self.state(rig, 'original').read_text(), 'false\n')
            self.model(rig, print_error=None)
            self.assertEqual(rig.run('--live')[0], 0)
            self.assertIn(target, self.model(rig)['loaded'])
            self.assertEqual(receipt.read_bytes(), b'')

    def test_initial_print_errors_keep_policy_state(self):
        target = 'gui/501/com.apple.passd'
        agent = 'gui/501/com.unixnu.piano-passd-policy'
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell)
                self.model(rig, print_error=target)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 1, out)
                self.assertIn('5: Input/output error', out)
                self.assertIn(target, self.model(rig)['loaded'])
                self.assertNotIn(f'bootout {target}', rig.calls)
                self.assertFalse(self.state(rig, 'applied').exists())
                self.assertEqual(self.state(rig, 'original').read_text(), 'default\n')

                self.model(rig, print_error=None)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                receipt = rig.root('/private/var/db/piano-userland/receipt.tsv')
                rows = receipt.read_bytes()
                self.model(rig, loaded=[agent], print_error=agent)
                rig.files([])
                rc, out = rig.run('--live')
                self.assertEqual(rc, 1, out)
                self.assertIn('5: Input/output error', out)
                self.assertIn(agent, self.model(rig)['loaded'])
                self.assertNotIn(f'bootout {agent}', rig.calls)
                self.assertEqual(receipt.read_bytes(), rows)
                self.assertTrue(self.state(rig, 'applied').is_file())
                self.assertEqual(self.state(rig, 'original').read_text(), 'default\n')

                self.model(rig, print_error=None)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertEqual(receipt.read_bytes(), b'')

    def test_remove_tolerates_agent_and_passd_disappearing_during_bootout(self):
        target = 'gui/501/com.apple.passd'
        agent = 'gui/501/com.unixnu.piano-passd-policy'
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh', prior=True)
            rc, out = rig.run('--live')
            self.assertEqual(rc, 0, out)
            self.model(rig, loaded=[target, agent], bootout_races=[target, agent])
            rig.files([])
            rc, out = rig.run('--live')
            self.assertEqual(rc, 0, out)
            self.assertIn('RESTORED original=true', out)
            self.assertEqual([c for c in rig.calls if c.startswith('bootout ')], [f'bootout {agent}', f'bootout {target}'])
            self.assertEqual(self.model(rig)['loaded'], [])
            self.assertFalse(self.state(rig, 'original').exists())

    def test_removal_before_first_login_and_off_profile(self):
        for shell in base.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell, gui=False)
                self.assertEqual(rig.run()[0], 0)
                rig.files([])
                self.assertEqual(rig.run('--live')[0], 0)
                self.assertNotIn('com.apple.passd', self.model(rig)['overrides'])
            with self.subTest(shell=shell, off=True), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), shell)
                self.assertEqual(rig.run()[0], 0)
                rig.files(self.units(on=False))
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertFalse(self.model(rig)['overrides']['com.apple.passd'])

    def test_first_install_receipt_write_failure_does_not_disable(self):
        with tempfile.TemporaryDirectory() as d:
            rig = self.rig(Path(d), '/bin/sh', prior=False)
            rig.root('/private/var/db/piano-userland/receipt.tsv.new').mkdir(parents=True)
            rc, out = rig.run('--live')
            self.assertEqual(rc, 1, out)
            self.assertIn('receipt.tsv.new', out)
            self.assertFalse(self.model(rig)['overrides']['com.apple.passd'])
            self.assertNotIn('disable gui/501/com.apple.passd', rig.calls)

    def test_partial_or_inconsistent_unit_does_not_change_override(self):
        unit, on, files = self.units()[0]
        for staged in ([(unit, on, files[:1])],
                       [(unit, on, files[1:])],
                       [(unit, on, files[:1]), (unit, False, files[1:])]):
            with self.subTest(staged=[(name, enabled, [f[0] for f in rows])
                                      for name, enabled, rows in staged]), tempfile.TemporaryDirectory() as d:
                rig = self.rig(Path(d), '/bin/sh', prior=False)
                rig.files(staged)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 1, out)
                self.assertIn('incomplete or invalid unit', out)
                self.assertFalse(self.model(rig)['overrides']['com.apple.passd'])
                self.assertEqual(rig.calls, [])


if __name__ == '__main__':
    unittest.main()
