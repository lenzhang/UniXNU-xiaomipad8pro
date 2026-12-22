#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the release rehearsal's sequential checkpoint and budget controls."""
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import runpy
import signal
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

REHEARSAL = runpy.run_path(str(Path(__file__).with_name('rehearse-startup-rows.py')))
ReplayBudget = REHEARSAL['ReplayBudget']


class ReplayControls(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.scratch = Path(temporary.name)
        # The exercising command uses a dedicated volume. Isolate these
        # unit-test fixtures from other activity on the unit test's volume.
        def used_bytes(budget):
            return sum(path.stat().st_blocks * 512 for path in budget.scratch.rglob('*') if path.is_file())

        mounted_usage = patch.object(ReplayBudget, 'used_bytes', used_bytes)
        mounted_usage.start()
        self.addCleanup(mounted_usage.stop)

    def test_one_root_and_cleanup_before_every_progress_report(self):
        budget = ReplayBudget(self.scratch)
        output = io.StringIO()
        with redirect_stdout(output):
            for _ in range(51):
                self.assertEqual(list(self.scratch.iterdir()), [])
                with budget.root(self.scratch) as replay:
                    self.assertEqual(list(self.scratch.iterdir()), [replay])
                    with self.assertRaisesRegex(RuntimeError, 'already active'):
                        with budget.root(self.scratch):
                            self.fail('opened a second replay root')
                self.assertFalse(replay.exists())
        self.assertEqual(budget.count, 51)
        self.assertIn('budget after 50 replays: 0 bytes', output.getvalue())
        self.assertEqual(len(output.getvalue().splitlines()), 1)

    def test_over_budget_aborts_and_removes_the_current_root(self):
        budget = ReplayBudget(self.scratch, limit=65_536)
        with redirect_stdout(io.StringIO()), self.assertRaisesRegex(RuntimeError, 'exceeds'):
            with budget.root(self.scratch) as replay:
                (replay / 'allocated').write_bytes(os.urandom(262_144))
                budget.check()
        self.assertFalse(replay.exists())
        self.assertEqual(budget.count, 0)
        self.assertFalse(budget.active)

    def test_checkpoint_waits_for_replay_before_continuing(self):
        checkpoint = self.scratch / 'checkpoint'
        checkpoint.write_text(REHEARSAL['CHECKPOINT'])
        state = self.scratch / 'root' / REHEARSAL['STATE']
        state.mkdir(parents=True)
        (state / 'install.lock').touch()
        wrapper = self.scratch / 'wrapper'
        wrapper.write_text('''set -eu
sh "$CHECKPOINT" one "$$"
touch "$FIRST_DONE"
sh "$CHECKPOINT" two "$$"
printf '%s\\n' '--live done: ok' 'startup handoff complete' > "$LIVE_LOG"
''')
        marker = self.scratch / 'one-done'
        budget = ReplayBudget(self.scratch)
        seen_roots = []

        def on_cut(number, event):
            self.assertEqual(event, ('one', 'two')[number - 1])
            self.assertEqual(marker.exists(), number == 2)
            self.assertTrue(all(not old.exists() for old in seen_roots))
            with budget.root(self.scratch) as replay:
                seen_roots.append(replay)
                self.assertEqual(marker.exists(), number == 2)

        env = dict(os.environ, CHECKPOINT=str(checkpoint), FIRST_DONE=str(marker),
                   LIVE_LOG=str(state / 'live.log'))
        self.assertEqual(REHEARSAL['trace'](self.scratch, env, wrapper, on_cut), ['one', 'two'])
        self.assertEqual(budget.count, 2)
        self.assertTrue(all(not old.exists() for old in seen_roots))

    def test_selected_cut_failure_records_state_and_continues(self):
        exercise = REHEARSAL['exercise_direction']
        work = self.scratch / 'rollback'
        work.mkdir()
        replayed = []
        events = ['bootout system/com.unixnu.piano-system-support',
                  'exchange /Applications/PianoMonitor.app',
                  'stage save previous', 'stage move active', 'stage publish']

        def trace(_snapshot, _env, _wrapper, on_cut):
            for index, event in enumerate(events, 1):
                on_cut(index, event)
            return events

        def replay(_work, _snapshot, event, *_args):
            replayed.append(event)
            if event == 'stage save previous':
                raise AssertionError('interrupted fixture')

        output = io.StringIO()
        with patch.dict(exercise.__globals__, {
            'SCRATCH': self.scratch,
            'traced_wrapper': lambda *_args, **_kwargs: ('wrapper', None),
            'rig': lambda *_args, **_kwargs: {},
            'trace': trace,
            'verify': lambda *_args, **_kwargs: None,
            'replay_cut': replay,
        }), redirect_stdout(output), self.assertRaisesRegex(AssertionError, r'failed cuts \[3\]'):
            exercise('pad1', False, None, None, None, None, [], ReplayBudget(self.scratch),
                     {}, set(events), False, REHEARSAL['cut_range']('3-4'), True)

        self.assertEqual(replayed, ['stage save previous', 'stage move active'])
        self.assertIn('pad1 rollback cut 3: FAIL stage save previous', output.getvalue())
        self.assertIn('"cut_state"', output.getvalue())
        self.assertIn('pad1 rollback cut 4: PASS stage move active', output.getvalue())
        self.assertFalse(work.exists())

    def test_resume_requires_the_same_release_inputs(self):
        args = SimpleNamespace(previous=self.scratch / 'previous', live=self.scratch / 'live',
                               rollback=self.scratch / 'rollback', label='pad1', resume_log=None)
        for directory, names in ((args.previous, ['SHA256SUMS']),
                                 (args.live, ['userland-update.tar', 'apply-update.sh']),
                                 (args.rollback, ['userland-update.tar', 'apply-update.sh', 'install-rollback.sh'])):
            directory.mkdir()
            for name in names:
                (directory / name).write_text(name)
        output = io.StringIO()
        with redirect_stdout(output):
            read_completed = REHEARSAL['read_completed']
            read_completed(args)
            args.resume_log = self.scratch / 'progress.log'
            args.resume_log.write_text(output.getvalue() + 'pad1 apply cut 1: PASS stage publish\n'
                                       'pad1 apply cut 2: FAIL exchange /Applications/PianoMonitor.app\n'
                                       'pad1 rollback SIGKILL: PASS stage move active\n'
                                       'pad2 apply cut 1: PASS stage publish\n')
            self.assertEqual(read_completed(args), (
                {'apply': {1: 'stage publish'}, 'rollback': {}},
                {'apply': set(), 'rollback': {'stage move active'}},
            ))
            (args.live / 'apply-update.sh').write_text('another release')
            with self.assertRaisesRegex(ValueError, 'release input identity differs'):
                read_completed(args)

    def test_rollback_retries_the_verified_target_among_stale_work(self):
        wanted = self.scratch / 'wanted'
        wanted.mkdir()
        (wanted / 'SHA256SUMS').write_text('predecessor pins')
        stage = self.scratch / 'userland'
        stage.mkdir()
        for name, pins in (('stale', 'successor pins'), ('rollback', 'predecessor pins')):
            update = self.scratch / f'.piano-update.{name}'
            (update / 'new').mkdir(parents=True)
            (update / 'new/SHA256SUMS').write_text(pins)
            (update / 'publish.sh').touch()
        (self.scratch / '.piano-update.empty').mkdir()
        self.assertEqual(REHEARSAL['rollback_target'](stage, wanted), self.scratch / '.piano-update.rollback')

    def test_rollback_holds_the_installers_lock_through_publication(self):
        root = self.scratch / 'root'
        active = root / REHEARSAL['STAGING']
        work = active.parent / '.piano-update.target'
        wanted = work / 'new'
        wanted.mkdir(parents=True)
        (wanted / 'SHA256SUMS').write_text('predecessor pins')
        (root / REHEARSAL['STATE']).mkdir(parents=True)
        guard = '''set -eu
exec 7>> "$PIANO_USERLAND_LOCK_HELD"
if /usr/bin/lockf -s -t 0 7; then exit 1; fi
/usr/bin/lockf -s -t 0 9
'''
        installer = self.scratch / 'install-rollback.sh'
        installer.write_text(guard + '''test -f "$PIANO_USERLAND_STAGE/SHA256SUMS"
printf '%s\\n' '--live done: ok'
''')
        (work / 'publish.sh').write_text(guard + 'mv "$2/new" "$1"\n')
        REHEARSAL['resume_installer'](self.scratch, dict(os.environ), self.scratch / 'apply-update.sh',
                                      wanted, forward=False)
        self.assertEqual((active / 'SHA256SUMS').read_text(), 'predecessor pins')

    @unittest.skipUnless(Path('/sbin/sha256sum').is_file(), 'native macOS checksum utility')
    def test_native_checksum_adapter_preserves_release_checks(self):
        adapter = self.scratch / 'shasum'
        adapter.write_text(REHEARSAL['SHASUM'])
        commands = (['/usr/bin/shasum'], ['/bin/sh', adapter])
        data = b'release staging checksum fixture\x00'
        payload = self.scratch / 'payload'
        payload.write_bytes(data)
        for args, stdin in ((['payload'], None), ([], data)):
            system, native = [subprocess.check_output([*command, '-a', '256', *args],
                                                       input=stdin, cwd=self.scratch)
                              for command in commands]
            self.assertEqual(system, native)
        sums = self.scratch / 'SHA256SUMS'
        sums.write_bytes(subprocess.check_output(['/usr/bin/shasum', '-a', '256', 'payload'],
                                                 cwd=self.scratch))
        for expected in (0, 1):
            for command in commands:
                checked = subprocess.run([*command, '-a', '256', '-c', '-s', sums],
                                         cwd=self.scratch, capture_output=True)
                self.assertEqual(checked.returncode, expected, checked.stderr)
            payload.write_bytes(b'tampered')

    def test_refused_group_signal_still_requires_a_drained_group(self):
        real, groups = os.killpg, []

        def refused(group, _signal):
            groups.append(group)
            raise PermissionError(1, 'Operation not permitted')

        output = io.StringIO()
        with patch.object(os, 'killpg', refused), redirect_stdout(output):
            self.assertEqual(REHEARSAL['supervise'](['/usr/bin/true'], dict(os.environ)), 0)
            self.assertIn('remaining: []', output.getvalue())
            try:
                with self.assertRaisesRegex(RuntimeError, 'failed to drain'):
                    REHEARSAL['supervise'](['/bin/sh', '-c', '/bin/sleep 60 &'], dict(os.environ))
            finally:
                real(groups[-1], signal.SIGKILL)


if __name__ == '__main__':
    unittest.main()
