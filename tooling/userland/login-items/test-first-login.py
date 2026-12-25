#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise piano-first-login.sh on a scratch root: a request whose registration fails is parked under failed/
and the job exits 0, so the launchd queue empties; a request that succeeds is handled as before."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
WORKER = HERE / 'piano-first-login.sh'
AGENT = 'com.unixnu.piano-camera-default.plist'
BUNDLE = '/Applications/PianoMonitor.app'
MONITOR = BUNDLE + '/Contents/MacOS/PianoMonitor'
# What --queue writes for uid 501: the menu-bar app only. An agent sealed in the bundle is never a login item, even with its
# manifest row on (its task runs as a launchd job from the App-cryptex view, docs/startup-jobs.md).
PROFILE = 'main\n'
MANIFEST = ''.join(
    f'piano-monitor-app\tfile\t1\t0755\troot\twheel\t{"0" * 64}\tfiles/piano-monitor-app/{name}\t{dest}\t-\n'
    for name, dest in (('PianoMonitor', MONITOR), (AGENT, BUNDLE + '/Contents/Library/LaunchAgents/' + AGENT)))
MAIN_OFF = MANIFEST.replace(f'\t1\t0755\troot\twheel\t{"0" * 64}\tfiles/piano-monitor-app/PianoMonitor\t',
                            f'\t0\t0755\troot\twheel\t{"0" * 64}\tfiles/piano-monitor-app/PianoMonitor\t')
SHELLS = ['/bin/sh'] + (['/bin/dash'] if os.path.exists('/bin/dash') else [])
STATE = 'private/var/db/piano-userland/login-items'
STAMP = r'failed \d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ'

# launchctl's stand-in: gui/<uid> lines in $LAUNCHD/loaded are ready domains. asuser runs the bundle
# executable, or open, with the exit code in $LAUNCHD/exit-<monitor|open>, and records the call.
LAUNCHCTL = r'''#!/bin/sh
L=$LAUNCHD
case "$1" in
  print) grep -qxF "$2" "$L/loaded" || exit 113 ;;
  asuser) shift; uid=$1; shift
    [ "$1 $2 $3 $4" = "sudo -H -u #$uid" ] || exit 70
    shift 4
    echo "$uid ${*#"$PIANO_USERLAND_ROOT"}" >> "$L/calls"
    case "$1" in
      /usr/bin/pkill) rm -f "$L/running"; exit 0 ;;
      /usr/bin/pgrep) test -f "$L/running"; exit $? ;;
      /usr/bin/open) key=open ;;
      "$PIANO_USERLAND_ROOT''' + MONITOR + r'''") key=monitor ;;
      *) exit 70 ;;
    esac
    read -r code < "$L/exit-$key"
    [ "$code" = 0 ] || exit "$code"
    if [ "$key" = open ]; then touch "$L/running"; fi
    case "$*" in *--configure-login-items*) echo main-enabled ;; esac ;;
  *) exit 64 ;;
esac
'''


def write(path, text, mode=0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    path.chmod(mode)


class FirstLogin(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='piano-first-login-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def fixture(self, name):
        """A scratch root with the queue holding one request for uid 501 and a ready GUI domain."""
        tmp = self.tmp / name
        for name_, text in (('launchctl', LAUNCHCTL), ('logger', '#!/bin/sh\nshift 2\necho "$*" >> "$LAUNCHD/logged"\n')):
            write(tmp / 'bin' / name_, text, 0o755)
        write(tmp / 'launchd/loaded', 'gui/501\n')
        write(tmp / 'launchd/exit-monitor', '0\n')
        write(tmp / 'launchd/exit-open', '0\n')
        write(tmp / 'manifest.tsv', MANIFEST)
        write(tmp / 'main-off.tsv', MAIN_OFF)
        write(tmp / 'root' / STATE / 'pending/501', PROFILE)
        self.root, self.launchd = tmp / 'root', tmp / 'launchd'
        self.env = {**os.environ, 'PATH': f'{tmp / "bin"}:{os.environ["PATH"]}', 'LAUNCHD': str(self.launchd),
                    'PIANO_USERLAND_ROOT': str(self.root)}
        return tmp

    def exit_code(self, key, code):
        write(self.launchd / f'exit-{key}', f'{code}\n')

    def entries(self, folder):
        return sorted(p.name for p in (self.root / STATE / folder).iterdir()) if (self.root / STATE / folder).is_dir() else []

    def run_worker(self, shell, *args, status=0):
        proc = subprocess.run([shell, str(WORKER), *args], env=self.env, text=True, capture_output=True, timeout=60)
        self.assertEqual(proc.returncode, status, proc.stdout + proc.stderr)
        return proc

    def calls(self):
        return self.launchd.joinpath('calls').read_text().splitlines()

    def menu_query(self):
        return ('501 /usr/bin/pgrep -q -f -x -u 501 '
                '(/System/Volumes/Data)?/Applications/PianoMonitor[.]app/Contents/MacOS/PianoMonitor( -psn_[0-9_]+)?')

    def logged(self):
        path = self.launchd / 'logged'
        return path.read_text().splitlines() if path.exists() else []

    def parked(self, what, code):
        note = (self.root / STATE / 'failed/501').read_text()
        self.assertRegex(note.splitlines()[0], f'{STAMP} exit {code}$')
        self.assertEqual(note.splitlines()[1:], PROFILE.splitlines())
        # One line per failure to the system log, tagged piano-first-login.
        self.assertEqual(self.logged(), [f'{what} for uid 501 (exit {code}); request parked in failed/501 '
                                         'until the next install or boot'])
        self.assertEqual(self.entries('pending'), [])
        self.assertFalse((self.root / STATE / 'done/501').exists())

    def test_failed_registration_is_parked_once_and_retried_only_after_a_new_request(self):
        for shell in SHELLS:
            with self.subTest(shell=shell):
                tmp = self.fixture(Path(shell).name)
                self.exit_code('monitor', 1)
                proc = self.run_worker(shell, '--run')
                self.assertEqual(proc.stderr.splitlines()[-1],
                                 'piano-first-login: registration failed for uid 501 (exit 1); request parked in failed/501 '
                                 'until the next install or boot')
                self.parked('registration failed', 1)
                # A partially registered account is still reverted by --revert.
                self.assertEqual(self.entries('started'), ['501'])
                configure = f'501 {MONITOR} --configure-login-items main'
                self.assertEqual(self.calls(), [configure])
                # The queue is empty: a second launchd activation makes no second attempt.
                self.run_worker(shell, '--run')
                self.assertEqual(self.calls(), [configure])
                # The installer waits for this exact line and treats any other --check failure as final.
                proc = self.run_worker(shell, '--check', str(tmp / 'manifest.tsv'), status=1)
                self.assertEqual(proc.stderr, 'piano-first-login: registration pending for uid 501\n')
                proc = self.run_worker(shell, '--check', str(tmp / 'main-off.tsv'), status=1)
                self.assertEqual(proc.stderr, f'piano-first-login: stale profile: {self.root / STATE}/failed/501\n')
                # What the next install or boot does: one new request replaces the parked one.
                self.run_worker(shell, '--queue', str(tmp / 'manifest.tsv'))
                self.assertEqual(self.entries('pending'), ['501'])
                self.assertEqual((self.root / STATE / 'pending/501').read_text(), PROFILE)
                self.assertEqual(self.entries('failed'), [])
                self.exit_code('monitor', 0)
                self.run_worker(shell, '--run')
                self.assertEqual((self.root / STATE / 'done/501').read_text(), PROFILE)
                self.assertEqual(self.entries('pending'), [])
                self.run_worker(shell, '--check', str(tmp / 'manifest.tsv'))

    def test_failed_registration_without_a_gui_domain_reads_as_queued(self):
        for shell in SHELLS:
            with self.subTest(shell=shell):
                tmp = self.fixture(Path(shell).name)
                self.exit_code('monitor', 1)
                self.run_worker(shell, '--run')
                self.parked('registration failed', 1)
                write(self.launchd / 'loaded', 'gui/0\n')
                proc = self.run_worker(shell, '--check', str(tmp / 'manifest.tsv'))
                self.assertEqual(proc.stdout + proc.stderr, 'Piano Monitor: queued for first login of uid 501\n')

    def test_failed_first_open_is_parked_with_its_request(self):
        for shell in SHELLS:
            with self.subTest(shell=shell):
                self.fixture(Path(shell).name)
                self.exit_code('open', 1)
                self.run_worker(shell, '--run')
                self.parked('first open failed', 1)
                self.assertEqual(self.calls(), [f'501 {MONITOR} --configure-login-items main',
                                                f'501 /usr/bin/open -g {BUNDLE}'])
                # The registration itself may have succeeded: --revert still unregisters and drops the note.
                self.run_worker(shell, '--revert')
                self.assertEqual(self.calls()[-1], f'501 {MONITOR} --revert-login-items')
                for folder in ('pending', 'done', 'started', 'failed'):
                    self.assertEqual(self.entries(folder), [])

    def test_successful_registration_is_unchanged(self):
        for shell in SHELLS:
            with self.subTest(shell=shell):
                self.fixture(Path(shell).name)
                proc = self.run_worker(shell, '--run')
                self.assertEqual((proc.stdout + proc.stderr), '')
                self.assertEqual((self.root / STATE / 'done/501').read_text(), PROFILE)
                self.assertEqual(self.calls(), [f'501 {MONITOR} --configure-login-items main',
                                                f'501 /usr/bin/open -g {BUNDLE}', self.menu_query()])
                for folder in ('pending', 'started', 'failed'):
                    self.assertEqual(self.entries(folder), [])
                self.assertEqual(self.logged(), [])

    def test_live_update_refreshes_an_initialized_gui_and_retries_failed_open(self):
        for shell in SHELLS:
            with self.subTest(shell=shell):
                tmp = self.fixture(Path(shell).name)
                self.run_worker(shell, '--run')
                changed = MANIFEST.replace("0" * 64, "a" * 64, 1)
                write(tmp / 'new.tsv', changed)
                write(self.launchd / 'calls', '')
                self.run_worker(shell, '--queue', str(tmp / 'new.tsv'))
                self.exit_code('open', 1)
                self.run_worker(shell, '--run-live', status=1)
                proc = self.run_worker(shell, '--check', str(tmp / 'new.tsv'), status=1)
                self.assertIn('registration pending for uid 501', proc.stderr)
                self.assertEqual(self.entries('failed'), ['501'])
                self.assertEqual(self.entries('pending'), [])
                self.exit_code('open', 0)
                self.run_worker(shell, '--queue', str(tmp / 'new.tsv'))
                self.run_worker(shell, '--run-live')
                pattern = '(/System/Volumes/Data)?/Applications/PianoMonitor[.]app/Contents/MacOS/PianoMonitor( -psn_[0-9_]+)?'
                cycle = [f'501 {MONITOR} --configure-login-items main',
                         f'501 /usr/bin/pkill -TERM -f -x -u 501 {pattern}',
                         f'501 /usr/bin/pgrep -q -f -x -u 501 {pattern}',
                         f'501 /usr/bin/open -g {BUNDLE}']
                self.assertEqual(self.calls(), cycle * 2 + [self.menu_query()])
                self.run_worker(shell, '--queue', str(tmp / 'new.tsv'))
                self.run_worker(shell, '--run-live')
                self.assertEqual(self.calls(), cycle * 2 + [self.menu_query()])

    def test_sealed_agents_are_never_login_items(self):
        # The bundled agent's row is on and a plain /Library twin exists: neither makes it a login item any more.
        for shell in SHELLS:
            with self.subTest(shell=shell):
                tmp = self.fixture(Path(shell).name + '-sealed')
                write(self.root / BUNDLE.lstrip('/') / 'Contents/Library/LaunchAgents' / AGENT, '<plist/>\n')
                write(self.root / 'Library/LaunchAgents' / AGENT, '<plist/>\n')
                self.run_worker(shell, '--queue', str(tmp / 'manifest.tsv'))
                self.assertEqual((self.root / STATE / 'pending/501').read_text(), PROFILE)

    def test_the_passd_policy_runs_after_the_registration_unless_it_is_switched_off(self):
        """The step was a login job of its own. Its owner's choice still counts, in either form an earlier layout left it."""
        label, preferences = 'com.unixnu.piano-passd-policy', 'Library/Preferences/com.unixnu.piano.startup-'
        cases = (('on', None, None, ['--install']),
                 ('disabled', 'disabled', f'{label}\n', []),
                 ('migrated', 'migrated', f'gui/501 {label} disabled\n', []),
                 ('migrated-on', 'migrated', f'gui/501 {label} enabled\n', ['--install']),
                 ('other-label', 'disabled', f'{label}-other\n', ['--install']))
        for name, file, text, expected in cases:
            with self.subTest(name=name):
                self.fixture(name)
                write(self.root / 'usr/local/libexec/piano-passd-policy',
                      '#!/bin/sh\necho "$*" >> "$LAUNCHD/passd"\nexit 3\n', 0o755)
                if file:
                    write(self.root / (preferences + file), text)
                self.run_worker('/bin/sh', '--run')   # the step's own failure does not park the registration
                ran = self.launchd / 'passd'
                self.assertEqual(ran.read_text().splitlines() if ran.exists() else [], expected)
                self.assertEqual((self.entries('done'), self.entries('failed')), (['501'], []))
        self.fixture('parked')   # no policy step when the registration itself failed
        write(self.root / 'usr/local/libexec/piano-passd-policy', '#!/bin/sh\necho "$*" >> "$LAUNCHD/passd"\n', 0o755)
        self.exit_code('monitor', 1)
        self.run_worker('/bin/sh', '--run')
        self.assertFalse((self.launchd / 'passd').exists())


if __name__ == '__main__':
    unittest.main()
