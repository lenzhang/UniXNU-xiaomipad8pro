#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only picker discovery and byte provenance checks. No artwork or Pillow required."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from picker_assets import MASTERS, PUBLIC, private_output, sprite_arrays, verify_volume


class Discovery(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.main, self.work = root / 'main', root / 'linked tree'
        self.icons = self.main / 'private/assets/bootmenu-v4-icons'
        self.env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
        self.env.pop('PIANO_PRIVATE_BOOTMENU_ICONS', None)
        subprocess.run(['git', 'init', '-q', self.main], check=True, env=self.env)
        git = ['git', '-C', self.main, '-c', 'user.name=fixture', '-c', 'user.email=fixture@example.org']
        subprocess.run([*git, 'commit', '-q', '--allow-empty', '-m', 'fixture'], check=True, env=self.env)
        subprocess.run([*git, 'worktree', 'add', '-q', '--detach', self.work], check=True, env=self.env)
        self.tool = self.work / 'tooling/bootmenu/bake-assets.py'
        self.tool.parent.mkdir(parents=True)
        for name in ('bake-assets.py', 'picker_assets.py'):
            shutil.copyfile(HERE / name, self.tool.parent / name)

    def discover(self, *args):
        return subprocess.run([sys.executable, '-IB', self.tool, '--discover', *args],
                              cwd=self.main, env=self.env, capture_output=True, text=True)

    def masters(self):
        self.icons.mkdir(parents=True)
        for name in MASTERS.values():
            (self.icons / f'v4-logo-{name}.png').touch()

    def test_linked_tree_uses_common_dir(self):
        self.masters()
        result = self.discover('--require-private-sprites')
        self.assertEqual((result.returncode, result.stdout.strip()), (0, 'private-v4'), result.stderr)
        self.assertEqual(self.discover('--allow-neutral-sprites').stdout.strip(), 'neutral')

    def test_missing_private_refused(self):
        self.assertEqual(self.discover().stdout.strip(), 'neutral')
        result = subprocess.run([sys.executable, '-IB', self.tool, '--require-private-sprites'],
                                cwd=self.main, env=self.env, capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.work / 'out').exists())
        self.assertIn('v4-logo-windows.png', result.stderr)

    def test_tracked_output_refused(self):
        with patch.dict(os.environ, self.env, clear=True), self.assertRaisesRegex(ValueError, 'Git-ignored'):
            private_output(PUBLIC.parent / 'picker_private_sprites.h')

    def test_partial_set_never_mixes_in_a_placeholder(self):
        self.masters()
        (self.icons / 'v4-logo-windows.png').unlink()
        result = self.discover()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('v4-logo-windows.png', result.stderr)

    def test_explicit_override_never_falls_back(self):
        self.masters()
        self.env['PIANO_PRIVATE_BOOTMENU_ICONS'] = str(self.work / 'missing')
        self.assertNotEqual(self.discover().returncode, 0)
        self.assertEqual(self.discover('--icon-dir', self.icons).stdout.strip(), 'private-v4')


class Payload(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.arrays = sprite_arrays(PUBLIC.read_text())
        cls.volume = b'picker: neutral sprites\0' + b''.join(
            data for sprite in cls.arrays.values() for data in sprite.values())

    def test_neutral_requires_explicit_permission(self):
        with self.assertRaisesRegex(ValueError, 'neutral picker refused'):
            verify_volume(self.volume)
        record = verify_volume(self.volume, allow_neutral=True)
        self.assertEqual(record['sprites'], 'neutral')
        self.assertEqual(set(record['sprite_sha256']), set(MASTERS))

    def test_marker_alone_cannot_attest_missing_tile(self):
        for name, arrays in self.arrays.items():
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, f'{name} indices'):
                verify_volume(self.volume.replace(arrays['indices'], b''), allow_neutral=True)

    def test_conflicting_markers(self):
        with self.assertRaisesRegex(ValueError, 'conflicting'):
            verify_volume(self.volume + b'picker: private sprites\0', allow_neutral=True)


if __name__ == '__main__':
    unittest.main()
