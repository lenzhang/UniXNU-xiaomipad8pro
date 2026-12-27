#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The full-userland fixture must leave an exported caller repository alone."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class CallerRepo(unittest.TestCase):
    def test_caller_unchanged(self):
        test = Path(__file__).with_name('test-full-userland.py').resolve()
        for mode in ('directory', 'directory and worktree', 'index'):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                repo = root / 'caller'
                repo.mkdir()
                env = dict(PATH=os.environ['PATH'], HOME=str(root), TMPDIR=str(root),
                           GIT_CONFIG_NOSYSTEM='1', GIT_CEILING_DIRECTORIES=str(root))

                def git(*args):
                    return subprocess.check_output(['git', '-C', repo, *args], env=env)

                git('init', '-q', '--template=')
                (repo / 'seed').write_text('tracked\n')
                git('add', 'seed')
                git('-c', 'user.name=Fixture', '-c', 'user.email=test@example.org', 'commit', '-qm', 'seed')
                # Give add -A something to commit even with an explicit worktree.
                (repo / 'seed').write_text('caller edit\n')
                refs = git('show-ref')
                index = git('ls-files', '--stage')
                child = env.copy()
                if mode == 'index':
                    child['GIT_INDEX_FILE'] = str(repo / '.git/index')
                else:
                    child['GIT_DIR'] = str(repo / '.git')
                    if mode == 'directory and worktree':
                        child['GIT_WORK_TREE'] = str(repo)
                result = subprocess.run([sys.executable, '-B', test], cwd=root, env=child,
                                        capture_output=True, text=True)
                self.assertEqual(git('show-ref'), refs)
                self.assertEqual(git('ls-files', '--stage'), index)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
