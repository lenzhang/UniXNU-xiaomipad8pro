# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The screen moves on work reported by the installer, including its real file and link callbacks."""
import json
from pathlib import Path
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import assembly  # noqa: E402
import local  # noqa: E402
import progress  # noqa: E402


class Substeps(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.events = []

    def report(self, *args):
        self.events.append(args)

    def test_transfer_correction_stall_and_phase_changes(self):
        p = progress.Progress(progress.STEPS['install'], {}, 'install')
        p.update('download', 5, 10)
        self.assertEqual(p.message()['fraction'], 0.5)
        p.update('download', 5, 20)
        with mock.patch.object(progress.time, 'monotonic', return_value=p.started['download'][0] + 900):
            self.assertEqual(p.message()['fraction'], 0.5)
        p.status('decrypt', 1 << 20, 2 << 20, 'bytes')
        frame = p.message()
        self.assertEqual(p.current, 'assemble')
        self.assertAlmostEqual(frame['fraction'], (3 + 0.5 / len(p.phases['assemble'])) / 5)
        self.assertIn('解密', frame['detail']['zh'])
        self.assertIn('1.0 / 2.0 MiB', frame['detail']['en'])
        p.activate('boot')
        self.assertIsNone(p.message()['stage'])
        p.status('verify', 256, 1024, 'bytes')
        previous = p.message()['fraction']
        p.status('verify', 512, 1024, 'bytes')
        self.assertGreater(p.message()['fraction'], previous)
        self.assertLess(p.message()['percent'], 100)
        p.finish()
        self.assertIsNone(p.message()['detail'])
        self.assertEqual(p.message()['percent'], 100)

    def test_update_paths_and_installer_image_are_distinct(self):
        for mode, first in (('update', 'kernel'), ('new-macos', 'decrypt'), ('update-installer', 'env_files')):
            p = progress.Progress(progress.STEPS[mode], {}, mode)
            p.update('download', 100, 100)
            previous = p.message()['fraction']
            self.assertLess(previous, 1)
            p.status(first, 0, 8)
            self.assertEqual(p.message()['fraction'], previous)
            p.status(first, 4, 8)
            self.assertGreater(p.message()['fraction'], previous)
            self.assertLess(p.message()['fraction'], 1)

    def test_write_and_readback_only_count_matching_chunks(self):
        source, dest = self.root / 'source', self.root / 'dest'
        source.write_bytes(b'123456')
        dest.write_bytes(bytes(6))
        with mock.patch.object(local, 'CHUNK', 4):
            local.write_image(source, dest, self.report)
        self.assertEqual(self.events, [(phase, count, 6, 'bytes') for phase in ('write', 'verify') for count in (0, 4, 6)])
        self.events.clear()
        with mock.patch.object(local.os, 'fsync', lambda fd: dest.write_bytes(b'bad!!!')):
            with self.assertRaisesRegex(ValueError, 'reads back differently'):
                local.write_image(source, dest, self.report)
        self.assertEqual(self.events[-1], ('verify', 0, 6, 'bytes'))

    def test_each_extraction_is_reported_before_it_runs(self):
        release = types.SimpleNamespace(status=self.report, programs=self.root)
        def unpack(cache, output, roles):
            self.assertEqual(self.events[-1], roles)
        with mock.patch.object(assembly, 'tool', return_value=dict(unpack=unpack)), mock.patch.object(assembly.release_files, 'uefi'):
            assembly.unpacked(release, self.root, self.root)
        self.assertEqual(self.events, [(name,) for name in ('kernel', 'kexts', 'setup', 'uefi')])

    def test_only_linked_native_extensions_count_and_failures_propagate(self):
        names = ('native1', 'codeless', 'native2')
        for name in names:
            (self.root / name).write_text(json.dumps({} if name == 'codeless' else {'objects': []}))
        board = dict(MODULES=names, GROUPS={}, descriptor=lambda name: self.root / name)
        def link(*args):
            folder = self.root / 'collection'
            folder.mkdir()
            (folder / 'kernelcollection.log').write_bytes(b'start\na: linked, header at 0\nb: linked, header at 1\n')
            raise RuntimeError('link failed')
        with self.assertRaisesRegex(RuntimeError, 'link failed'):
            assembly.link_collection(link, self.root, self.root, board, {}, self.report)
        self.assertEqual(self.events, [('link', 0, 2), ('link', 2, 2)])

    def test_relocation_counts_pages_without_guessing_a_total(self):
        making = assembly.Making.__new__(assembly.Making)
        making.release = types.SimpleNamespace(status=self.report)
        making.copied(10)
        making.copied(3)
        self.assertEqual(self.events[-1], ('relocate', 13 * assembly.PAGE, None, 'bytes'))


if __name__ == '__main__':
    unittest.main()
