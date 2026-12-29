#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host test of the translator patches: the tree holds the ones a live recipe reads, and HISTORY.md brings back the rest."""
import hashlib
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
import os

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
REBASE = Path('tooling/metal/translator-rebase')
READER = HERE / 'recipe-inputs.py'
HISTORY = ROOT / REBASE / 'HISTORY.md'
LIVE = [REBASE / 'fork/0010-translator-Ignore-undeclared-function-constant-values.patch',
        REBASE / 'fork/0011-translator-Test-ignoring-undeclared-function-constant-values.patch',
        REBASE / 'sweep/corpus.py']


def read(root):
    return subprocess.run([sys.executable, '-B', READER, root], capture_output=True, text=True)


def git_tree(directory):
    """The git tree id of a directory of plain files."""
    rows = b''
    for path in sorted(directory.iterdir()):
        data = path.read_bytes()
        rows += b'100644 %s\0' % path.name.encode() + hashlib.sha1(b'blob %d\0' % len(data) + data).digest()
    return hashlib.sha1(b'tree %d\0' % len(rows) + rows).hexdigest()


class RecipeInputs(unittest.TestCase):
    def test_every_patch_has_a_live_recipe(self):
        result = read(ROOT)
        self.assertEqual(result.returncode, 0, result.stderr)
        used = {row.split('\t')[3] for row in result.stdout.splitlines()}
        self.assertLessEqual({path.as_posix() for path in LIVE}, used)
        tracked = subprocess.check_output(['git', '-C', ROOT, 'ls-files', '--', f'{REBASE}/*.patch'], text=True, env=GIT_ENV).split()
        unread = [path for path in tracked if path not in used]
        self.assertEqual(unread, [], f'{len(unread)} patches no recipe reads')

    def test_a_missing_live_input_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            metal = root / 'tooling/metal'
            shutil.copytree(ROOT / REBASE, root / REBASE)
            # The recipes find each other through "..", so their own directory is real and its contents are links.
            (metal / 'direct-a830').mkdir()
            for path in (ROOT / 'tooling/metal/direct-a830').iterdir():
                (metal / 'direct-a830' / path.name).symlink_to(path)
            for name in ('metal/build-metal-bridge.py', 'metal/c179', 'metal/nam-ssbo-range', 'metal/turnip-a830', 'release'):
                (root / 'tooling' / name).symlink_to(ROOT / 'tooling' / name)
            (root / 'package').symlink_to(ROOT / 'package')
            for path in [None, *LIVE]:
                with self.subTest(removed=path and path.name):
                    if path:
                        (root / path).rename(root / 'held')
                    result = read(root)
                    if path:
                        (root / 'held').rename(root / path)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(path.name, result.stderr)
                    else:
                        self.assertEqual(result.returncode, 0, result.stderr)

    def test_history_restores_the_retired_files(self):
        text = HISTORY.read_text()
        with tempfile.TemporaryDirectory() as tmp:
            command = re.search(r'^```sh\n(.*?)^```', text, re.S | re.M)[1]
            subprocess.run(['/bin/bash', '-euo', 'pipefail', '-c', command], cwd=ROOT, env={'PATH': '/usr/bin:/bin', 'OLD': tmp},
                           check=True)
            old = Path(tmp) / REBASE
            rows = re.findall(r'^\| `([^`]+)/`[^|]*\| ([\d,]+) \| ([\d,]+) \| ([\d,]+) \| `([0-9a-f]{40})`', text, re.M)
            self.assertEqual([row[0] for row in rows], ['nam2-r1', 'nam2-r4a', 'fork'])
            for name, files, lines, size, tree in rows:
                self.assertEqual(git_tree(old / name), tree, name)
                kept = {path.name for path in LIVE}
                data = [path.read_bytes() for path in (old / name).iterdir() if path.name not in kept]
                self.assertEqual([f'{n:,}' for n in (len(data), sum(d.count(b'\n') for d in data), sum(map(len, data)))],
                                 [files, lines, size], name)
            # The harness that needed them starts from the archive alone.
            for script in sorted((Path(tmp) / 'build/translator-rebase').glob('*.sh')):
                subprocess.run(['/bin/bash', '-n', script], check=True)
            self.assertEqual(len(list((Path(tmp) / 'build/translator-rebase').glob('*.sh'))), 4)
            subprocess.run([sys.executable, '-B', old / 'part6-system-item/prepare.py', '--help'], check=True, capture_output=True)
            subprocess.run([sys.executable, '-B', Path(tmp) / 'tooling/metal/check-bundle-paths.py', '--self-test'], check=True,
                           capture_output=True)
            for helper, name in (('persist/c179/mk-esp-c179.py', 'build_trust'), ('k27/stage-soft-metal.py', 'trust_bundle')):
                self.assertIn(name, runpy.run_path(str(Path(tmp) / 'tooling' / helper)))


if __name__ == '__main__':
    unittest.main()
