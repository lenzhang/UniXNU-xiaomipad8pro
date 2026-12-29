#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only picker discovery and byte provenance checks. Rebaking additionally uses Pillow 13."""
import os
import runpy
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
        self.assertEqual(self.discover().stdout.strip(), 'bundled-v4')
        self.assertEqual(self.discover('--allow-neutral-sprites').stdout.strip(), 'bundled-v4')

    def test_missing_private_refused(self):
        self.assertEqual(self.discover().stdout.strip(), 'bundled-v4')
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
        self.assertEqual(self.discover().stdout.strip(), 'bundled-v4')
        result = self.discover('--require-private-sprites')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('v4-logo-windows.png', result.stderr)

    def test_explicit_override_never_falls_back(self):
        self.masters()
        self.env['PIANO_PRIVATE_BOOTMENU_ICONS'] = str(self.work / 'missing')
        self.assertNotEqual(self.discover().returncode, 0)
        self.assertEqual(self.discover('--bundled-sprites').stdout.strip(), 'bundled-v4')
        self.assertEqual(self.discover('--icon-dir', self.icons).stdout.strip(), 'private-v4')


class Payload(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.arrays = sprite_arrays(PUBLIC.read_text())
        cls.volume = b'picker: bundled sprites\0' + b''.join(
            data for sprite in cls.arrays.values() for data in sprite.values())

    def test_default_is_the_five_bundled_logos(self):
        record = verify_volume(self.volume)
        self.assertEqual(record['sprites'], 'bundled-v4')
        self.assertEqual(set(record['sprite_sha256']), set(MASTERS))

    def test_inherited_matching_artwork_needs_no_private_directory(self):
        with patch.dict(os.environ, {}, clear=True):
            self.assertEqual(verify_volume(self.volume.replace(b'bundled', b'private'))['sprite_sha256'],
                             verify_volume(self.volume)['sprite_sha256'])

    def test_wrong_flavor_refused(self):
        with self.assertRaisesRegex(ValueError, 'neutral picker refused'):
            verify_volume(self.volume.replace(b'bundled', b'neutral'))
        with self.assertRaisesRegex(ValueError, 'expected private'):
            verify_volume(self.volume, policy='private')
        with self.assertRaisesRegex(ValueError, 'expected bundled'):
            verify_volume(self.volume.replace(b'bundled', b'private'), policy='bundled')

    def test_rebake_committed_masters(self):
        try:
            from PIL import Image
        except ImportError:
            self.skipTest('rebake needs Pillow 13')
        if not hasattr(Image.Image, 'get_flattened_data'):
            self.skipTest('rebake needs Pillow 13')
        baker = runpy.run_path(str(HERE / 'bake-assets.py'))
        sprites = baker['load_sprites'](PUBLIC.parent / 'icons')
        self.assertTrue(baker['header_text'](sprites) == PUBLIC.read_text(), 'rebake picker_sprites.h')
        self.assertTrue(baker['boot_logo'](sprites['macos']) == baker['BOOT_LOGO'].read_bytes(), 'rebake boot-logo.pblg')
        for name in tuple(MASTERS)[:-1]:
            with Image.open(baker['RESOURCES'] / f'icon-{name}.png') as icon:
                self.assertEqual(icon.tobytes(), sprites[name].tobytes(), name)

    def test_marker_alone_cannot_attest_missing_tile(self):
        for name, arrays in self.arrays.items():
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, f'{name} indices'):
                verify_volume(self.volume.replace(arrays['indices'], b''))

    def test_conflicting_markers(self):
        with self.assertRaisesRegex(ValueError, 'conflicting'):
            verify_volume(self.volume + b'picker: private sprites\0')


if __name__ == '__main__':
    unittest.main()
