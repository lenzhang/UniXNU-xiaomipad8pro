#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/image/test_tablet_assembly.py.
# Changed: this repository's module; the last class.
"""The place of the downloads on the macOS partition, and what a failed attempt leaves there for the next."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import scratch  # noqa: E402


class ScratchReuse(unittest.TestCase):
    KEY = {'offset': 1 << 30, 'bytes': 30 << 30, 'macos': '26C62'}

    def mount(self, fsck, key):
        """mount_scratch over a directory standing for the filesystem, its marker from KEY; e2fsck exits FSCK."""
        with tempfile.TemporaryDirectory() as folder:
            directory = Path(folder)
            (directory / scratch.MARKER).write_text(json.dumps(key))
            (directory / 'apple').mkdir()
            calls = []

            def run(command, **options):
                calls.append(command[0])
                if command[0] == 'mkfs.ext4':
                    for path in directory.iterdir():
                        (path.rmdir if path.is_dir() else path.unlink)()
                return mock.Mock(returncode=fsck if command[0] == 'e2fsck' else 0)
            with mock.patch.object(scratch.subprocess, 'run', run):
                result = scratch.mount_scratch('/dev/loop9', directory, self.KEY)
            return result, calls, json.loads((directory / scratch.MARKER).read_text()), (directory / 'apple').is_dir()

    def test_same_geometry_and_build_is_mounted_again(self):
        for fsck in (0, 1):
            self.assertEqual(self.mount(fsck, self.KEY), ('reused', ['e2fsck', 'mount'], self.KEY, True))

    def test_other_build_or_geometry_or_damage_is_made_anew(self):
        for fsck, key in [(0, dict(self.KEY, macos='26D50')), (0, dict(self.KEY, bytes=31 << 30)),
                          (0, dict(self.KEY, offset=2 << 30)), (4, self.KEY), (8, self.KEY)]:
            with self.subTest(fsck=fsck, key=key):
                result, calls, marker, kept = self.mount(fsck, key)
                self.assertEqual((result, calls[-2:], marker, kept), ('new', ['mkfs.ext4', 'mount'], self.KEY, False))


class Place(unittest.TestCase):
    def test_a_small_partition_leaves_the_downloads_their_room_and_a_large_one_the_whole_workspace(self):
        for gib in (64, 65, 100, 400):
            first = 1 + gib * 8   # the header and the bitmap: a block of it covers 128 MiB
            pages = scratch.workspace_of(gib << 30, first)
            self.assertGreaterEqual((gib << 30) - (first + pages) * scratch.PAGE, scratch.SCRATCH)
            self.assertGreater(pages * scratch.PAGE, 32 << 30)   # macOS with the default account ends at 22.2 GiB
        self.assertEqual(pages * scratch.PAGE, scratch.WORKSPACE)

    def test_a_failure_leaves_the_marker_and_an_installation_that_ends_takes_it_away(self):
        with tempfile.TemporaryDirectory() as folder:
            directory, calls = Path(folder), []

            def run(command, **options):
                calls.append(command)
                return mock.Mock(returncode=8 if command[0] == 'e2fsck' and len(calls) == 1 else 0)
            with mock.patch.object(scratch.subprocess, 'run', run), \
                    mock.patch.object(scratch.subprocess, 'check_output', return_value='/dev/loop3\n'):
                states = []
                for failure in (OSError('the network went away'), None):
                    try:
                        with scratch.scratch_filesystem('/dev/x', 4096, 8192, directory, dict(macos='26C60')) as state:
                            states.append(state)
                            if failure:
                                raise failure
                    except OSError:
                        self.assertEqual(json.loads((directory / scratch.MARKER).read_text()),
                                         dict(macos='26C60', offset=4096, bytes=8192))
            self.assertEqual(states, ['new', 'reused'])
            self.assertFalse((directory / scratch.MARKER).exists())
            self.assertEqual([c for c in calls if c[0] == 'losetup'], [['losetup', '--detach', '/dev/loop3']] * 2)


if __name__ == '__main__':
    unittest.main()
