#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/build/test_build_cache.py
# (test_checkout_failed_fetch_leaves_nothing_at_destination). Changed: the pinned files and the stale cache are tested here too.
"""The pinned inputs of the environment builder: each fetched once, and a fetch that stops leaves nothing in the way of the next."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import inputs  # noqa: E402

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}


class Inputs(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.inputs = self.root / 'inputs'

    def repository(self, name, text):
        path = self.root / name
        subprocess.run(['git', 'init', '-q', path], check=True, env=GIT_ENV)
        (path / 'a.txt').write_text(text)
        subprocess.run(['git', '-C', path, 'add', 'a.txt'], check=True, env=GIT_ENV)
        subprocess.run(['git', '-C', path, '-c', 'user.name=t', '-c', 'user.email=t@t', '-c', 'commit.gpgsign=false', '-c',
                        'core.hooksPath=/dev/null', 'commit', '-q', '-m', 'pin'], check=True, env=GIT_ENV)
        return path, subprocess.check_output(['git', '-C', path, 'rev-parse', 'HEAD'], text=True, env=GIT_ENV).strip()

    def test_a_failed_fetch_leaves_nothing_at_the_destination(self):
        upstream, commit = self.repository('upstream', 'pinned')
        destination = self.root / 'sources/Lib'
        unreachable = dict(url=str(self.root / 'missing'), commit=commit)
        with self.assertRaises(subprocess.CalledProcessError):
            inputs.checkout('Lib', unreachable, self.inputs, destination)
        self.assertFalse(destination.exists())
        pin = dict(unreachable, url=f'file://{upstream}')
        for _ in range(2):
            inputs.checkout('Lib', pin, self.inputs, destination)
            self.assertEqual((destination / 'a.txt').read_text(), 'pinned')
        self.assertFalse(destination.with_name('Lib.partial').exists())

    def test_a_cache_made_for_an_earlier_pin_does_not_stop_the_build(self):
        upstream, commit = self.repository('upstream', 'pinned')
        self.repository('inputs/git/Lib', 'earlier')
        inputs.checkout('Lib', dict(url=f'file://{upstream}', commit=commit), self.inputs, self.root / 'Lib')
        self.assertEqual((self.root / 'Lib/a.txt').read_text(), 'pinned')

    def test_a_pinned_file_is_fetched_once_and_kept(self):
        data = os.urandom(1000)
        (self.root / 'served').write_bytes(data)
        pin = dict(url=str(self.root / 'served'), filename='a.deb', sha256=hashlib.sha256(data).hexdigest())
        inputs.stage_file(pin, self.inputs, self.root / 'first')
        (self.root / 'served').unlink()
        inputs.stage_file(pin, self.inputs, self.root / 'second')
        self.assertEqual([(self.root / name).read_bytes() for name in ('first', 'second')], [data, data])

    def test_what_is_not_the_pinned_file_is_not_kept(self):
        (self.root / 'served').write_bytes(b'an error page')
        pin = dict(url=str(self.root / 'served'), filename='a.deb', sha256='0' * 64)
        with self.assertRaisesRegex(SystemExit, 'Supply the pinned input at'):
            inputs.stage_file(pin, self.inputs, self.root / 'first')
        self.assertEqual(list(self.inputs.iterdir()), [])

    def test_a_download_cut_short_is_taken_up_by_the_next_build(self):
        pin = dict(url='https://example.invalid/a.deb', filename='a.deb', sha256=hashlib.sha256(b'whole').hexdigest())

        def cut(url, destination, progress, check):
            destination.with_name('a.deb.part').write_bytes(b'who')
            raise OSError('a.deb: the download keeps failing')
        with mock.patch.object(inputs.transfer, 'download', cut), self.assertRaises(SystemExit):
            inputs.stage_file(pin, self.inputs, self.root / 'first')
        self.assertEqual([p.name for p in self.inputs.iterdir()], ['a.deb.part'])


if __name__ == '__main__':
    unittest.main()
