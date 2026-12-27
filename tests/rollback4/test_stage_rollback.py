#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The two apply scripts of a release on a scratch tablet: which stage a rollback archive may replace, and what comes back."""
import fcntl
import shutil
import subprocess
import sys
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from support import STAGING, STATE, TOOL, ScratchTest, fixtures, job, stage, tool  # noqa: E402

JOB = 'com.test.helper'


class StageRollback(ScratchTest):
    def setUp(self):
        super().setUp()
        self.tablet = self.rig()
        self.active = self.tablet.root(STAGING)
        self.prev = self.active.with_name('userland.prev')
        self.trees = {}
        for name in 'abc':
            self.trees[name] = self.tablet.files([tool(b'version ' + name.encode()), job(JOB, True, note=name)])

    def id(self, name):
        return stage.sha(self.trees[name]['SHA256SUMS'][0])

    def running(self):
        """The stage in place, when the files are its files."""
        name = next(n for n in self.trees if self.trees[n]['SHA256SUMS'][0] == (self.active / 'SHA256SUMS').read_bytes())
        self.assertEqual(self.tablet.root(TOOL).read_bytes(), b'version ' + name.encode())
        return name

    def run_script(self, script):
        result = subprocess.run(['/bin/sh', str(script)], env=self.tablet.env, capture_output=True, text=True, timeout=60)
        lock = self.tablet.root(STATE + '/install.lock')
        deadline = time.monotonic() + 30
        with lock.open('rb') as stream:
            while True:
                try:
                    fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    self.assertLess(time.monotonic(), deadline, 'the installer kept its lock')
                    time.sleep(0.02)
        return result

    def apply(self, name):
        folder = self.tmp / f'apply-{name}'
        archive = stage.deterministic_tar(self.trees[name], 'userland')
        fixtures.write(folder / 'userland-update.tar', archive)
        script = fixtures.write(folder / 'apply-update.sh', stage.APPLY.format(staging=STAGING, tar_sha=stage.sha(archive)))
        result = self.run_script(script)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.running(), name)

    def rollback(self, target, takes_back=None, *, stale=''):
        """The rollback archive holding TARGET, made for the update TAKES_BACK; STALE: refused with this in the message."""
        folder = self.tmp / f'rollback-{target}-{takes_back}'
        archive = stage.deterministic_tar(self.trees[target], 'userland')
        fixtures.write(folder / 'userland-update.tar', archive)
        shutil.copy2(stage.INSTALLER, folder / 'install-rollback.sh')
        installer = stage.sha((folder / 'install-rollback.sh').read_bytes())
        selection = [self.id(takes_back)] if takes_back else []
        script = fixtures.write(folder / 'apply-update.sh', stage.rollback_apply(STAGING, stage.sha(archive), installer, *selection))
        before = self.snapshot()
        result = self.run_script(script)
        if stale:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('stale rollback', result.stderr)
            self.assertIn(stale, result.stderr)
            self.assertEqual(self.snapshot(), before)
        else:
            log = self.tablet.root(STATE + '/live.log').read_text()
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr + log)
            self.assertEqual(self.running(), target)
        self.assertEqual(list(self.active.parent.glob('.piano-update.*')), [])
        return result.stdout

    def snapshot(self):
        root = self.tablet.root('/')
        return {p.relative_to(root).as_posix(): p.read_bytes() for p in root.rglob('*')
                if p.is_file() and p.name not in ('install.lock', 'live.log')}

    def test_complete_restore_and_replay(self):
        self.apply('a')
        self.apply('b')
        self.assertEqual((self.active / 'previous-stage').read_text().strip(), self.id('a'))
        self.rollback('a', 'b')
        self.rollback('a', 'b')
        self.assertEqual((self.prev / 'SHA256SUMS').read_bytes(), self.trees['b']['SHA256SUMS'][0])

    def test_two_steps_back(self):
        for name in 'abc':
            self.apply(name)
        self.rollback('b', 'c')
        self.assertEqual((self.active / 'previous-stage').read_text().strip(), self.id('a'))
        self.rollback('a', 'b')

    def test_an_archive_of_an_earlier_update_is_stale(self):
        for name in 'abc':
            self.apply(name)
        self.rollback('a', 'b', stale=self.id('b'))
        self.rollback('a', stale=self.id('b'))   # an archive that does not name its update: the stage's own record tells
        self.assertEqual(self.running(), 'c')

    def test_an_archive_made_for_another_predecessor_is_stale(self):
        self.apply('b')
        self.apply('c')
        self.rollback('a', 'c', stale=self.id('b'))

    def test_a_predecessor_without_a_kept_stage_or_a_record(self):
        self.apply('a')
        self.apply('b')
        shutil.rmtree(self.prev)
        self.rollback('a', 'b')
        self.apply('b')
        (self.active / 'previous-stage').unlink()
        self.assertIn('no record of the stage before', self.rollback('a', 'b'))

    def test_an_apply_cut_between_its_renames(self):
        self.apply('a')
        self.apply('b')
        for name in ('b', 'a'):   # .prev holds what ran: only an archive of that stage fits
            shutil.rmtree(self.prev)
            self.active.rename(self.prev)
            if name == 'b':
                self.rollback('a', 'c', stale=self.id('b'))
                self.rollback('b', 'c')
                self.apply('a')
            else:
                self.rollback('a', 'c')

    def test_a_forward_apply_after_a_cut_names_the_stage_that_ran(self):
        self.apply('a')
        shutil.rmtree(self.prev, ignore_errors=True)
        self.active.rename(self.prev)
        self.apply('b')
        self.assertEqual((self.active / 'previous-stage').read_text().strip(), self.id('a'))
        self.rollback('a', 'b')

    def test_a_damaged_update_can_be_taken_back(self):
        self.apply('a')
        self.apply('b')
        (self.active / 'files/fixture/fixture').write_bytes(b'torn')
        self.assertIn('is damaged', self.rollback('a', 'b'))

    def test_the_owners_choices_survive_the_way_there_and_back(self):
        self.apply('a')
        off = self.tablet.tmp / 'launchd/disabled'
        off.write_text(f'system/{JOB}\n')
        (self.tablet.tmp / 'launchd/loaded').write_text('')
        self.apply('b')
        self.assertEqual(self.tablet.loaded(), set())
        self.rollback('a', 'b')
        self.assertEqual((self.tablet.loaded(), off.read_text()), (set(), f'system/{JOB}\n'))
        off.write_text('')   # turned on again between the update and its rollback
        self.apply('b')
        self.assertEqual(self.tablet.loaded(), {f'system/{JOB}'})
        self.rollback('a', 'b')
        self.assertEqual(self.tablet.loaded(), {f'system/{JOB}'})


if __name__ == '__main__':
    unittest.main()
