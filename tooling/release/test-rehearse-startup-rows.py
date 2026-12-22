#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the release rehearsal's sequential checkpoint and budget controls."""
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest

REHEARSAL = runpy.run_path(str(Path(__file__).with_name('rehearse-startup-rows.py')))
ReplayBudget = REHEARSAL['ReplayBudget']


class ReplayControls(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.scratch = Path(temporary.name)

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


if __name__ == '__main__':
    unittest.main()
