# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The screen moves on work reported by the installer, including its real file and link callbacks."""
import io
import json
from pathlib import Path
import sys
import tarfile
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

    def test_write_and_readback_are_counted(self):
        source, dest = self.root / 'source', self.root / 'dest'
        source.write_bytes(b'123456')
        dest.write_bytes(bytes(6))
        with mock.patch.object(local, 'CHUNK', 4):
            local.write_image(source, dest, self.report)
        self.assertEqual(self.events, [(phase, count, 6, 'bytes') for phase in ('write', 'verify') for count in (0, 4, 6)])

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

    def test_after_wrong_data_the_scan_of_the_code_must_come_out_twice(self):
        scans = iter((b'a', b'b', b'b'))
        making = object.__new__(assembly.Making)
        making.release, making.kept = types.SimpleNamespace(status=self.report, programs=self.root), self.root
        making.output = making.apple = making.kernelcache = None
        with mock.patch.object(assembly.build_volumes, 'inventory', lambda *args: args[-1].write_bytes(next(scans))), \
                mock.patch.object(assembly.trust_gate, 'inventory_records', lambda stream: stream.read_bytes()), \
                mock.patch.object(assembly, 'boot_tree', lambda *args: dict(esp=None, roots=args[5])), \
                mock.patch.object(assembly, 'boot_contents', str), mock.patch.object(assembly, 'esp_files'), \
                mock.patch.multiple(assembly.memory_check, doubtful=True, repairing=lambda: None):
            making.prepare(None, None, None, None)
        self.assertEqual((making.result['roots'], next(scans, None)), (b'b', None))

    def test_two_overlays_of_one_account_compare_equal(self):
        """Each has a salt and an identifier of its own; what came out of the system image must be alike."""
        found = []
        for count, word in enumerate((b'one', b'one', b'two')):
            originals, overlay = self.root / 'originals.tar', self.root / f'{count}.tar'
            with tarfile.open(originals, 'w') as tar:
                pass
            assembly.account_seed.overlay(overlay, dict(user='local', password='word word'), originals)
            with tarfile.open(overlay, 'a') as tar:
                entry = tarfile.TarInfo('usr/local/program')
                entry.size = 3
                tar.addfile(entry, io.BytesIO(word))
            found.append((assembly.transfer.digest(overlay), assembly.overlay_contents(overlay)))
        self.assertNotEqual(found[0][0], found[1][0])
        self.assertEqual(found[0][1], found[1][1])
        self.assertNotEqual(found[1][1], found[2][1])

    def test_relocation_counts_pages_without_guessing_a_total(self):
        making = assembly.Making.__new__(assembly.Making)
        making.release = types.SimpleNamespace(status=self.report)
        making.copied(10)
        making.copied(3)
        self.assertEqual(self.events[-1], ('relocate', 13 * assembly.PAGE, None, 'bytes'))

    def test_clearing_the_space_is_shown_in_bytes(self):
        making = assembly.Making.__new__(assembly.Making)
        making.release = types.SimpleNamespace(status=self.report)
        making.clearing(1 << 30, 40 << 30)
        self.assertEqual(self.events[-1], ('clear', 1 << 30, 40 << 30, 'bytes'))
        self.assertIn('1024.0 / 40960.0 MiB', progress.labels(*self.events[-1])[1]['en'])

    def test_uefi_modules_are_prefetched_during_download_and_built_offline_with_cancel_support(self):
        import hashlib
        import io
        import subprocess
        import tarfile
        if str(Path(__file__).resolve().parent) not in sys.path:
            sys.path.insert(0, str(Path(__file__).resolve().parent))
        from test_boot_image import v4

        blob = b'remote-dxe-driver-module'
        blob_sha = hashlib.sha256(blob).hexdigest()
        stock_blob = b'stock-pmic'
        stock_sha = hashlib.sha256(stock_blob).hexdigest()
        recipe = dict(
            sources={'gh': 'https://raw.githubusercontent.com/org/repo/commit', 'stock': 'tablet://stock'},
            files=[
                dict(source='gh', path='Drivers/Usb.efi', sha256=blob_sha, bytes=len(blob)),
                dict(source='gh', path='Drivers/UsbCopy.efi', sha256=blob_sha, bytes=len(blob)),
                dict(source='stock', path='pmic.bin', sha256=stock_sha, bytes=len(stock_blob)),
            ],
        )
        cache = self.root / 'cache'
        pub = self.root / 'published'
        (pub / 'org/repo/commit/Drivers').mkdir(parents=True)
        (pub / 'org/repo/commit/Drivers/Usb.efi').write_bytes(blob)
        cache.mkdir()
        raw_tar = self.root / 'setup.tar'
        rec_name, own_name = assembly.release_files.RECIPE
        with tarfile.open(raw_tar, 'w') as tar:
            for rel, payload in ((f'setup/{rec_name}', json.dumps(recipe).encode()), (f'setup/{own_name}', b'own')):
                info = tarfile.TarInfo(rel)
                info.size = len(payload)
                tar.addfile(info, io.BytesIO(payload))
        setup_zst = cache / 'piano-prebuilt-setup.tar.zst'
        subprocess.run(['zstd', '-q', '-f', raw_tar, '-o', setup_zst], check=True)

        # 1) User tapping "Change network or proxy" during UEFI prefetch interrupts immediately.
        cancel_rel = types.SimpleNamespace(published=str(pub), shell=None, status=self.report, progress=lambda *a: False)
        with self.assertRaises(InterruptedError):
            assembly.prefetch_uefi(cancel_rel, cache, assembly.transfer.Progress(lambda *a: False, 'download', 100))

        # 2) Normal prefetch populates cache/uefi during download, then unpacked() at 65% runs 100% offline.
        prog = assembly.transfer.Progress(None, 'download', 100)
        rel = types.SimpleNamespace(published=str(pub), shell=None, status=self.report, progress=None, programs=self.root, out=self.root / 'out')
        assembly.prefetch_uefi(rel, cache, prog)
        self.assertEqual((prog.total, prog.done), (100 + len(blob), len(blob)))
        self.assertEqual((cache / 'uefi' / blob_sha).read_bytes(), blob)

        from contextlib import contextmanager

        @contextmanager
        def fake_stock(_shell):
            yield object()

        def unpack_only(c, out, roles):
            if 'setup' in roles:
                (out / 'setup').mkdir(parents=True, exist_ok=True)
                (out / 'setup' / rec_name).write_text(json.dumps(recipe))
                (out / 'setup' / own_name).write_bytes(b'own')

        with mock.patch.object(assembly.transfer, 'get', side_effect=AssertionError('network used during assemble!')), \
                mock.patch.object(assembly, 'tool', return_value=dict(unpack=unpack_only, ARCHIVE_NAMES={'setup': setup_zst.name})), \
                mock.patch.object(assembly.stock_firmware, 'stock', fake_stock), \
                mock.patch.object(assembly.stock_firmware, 'find', lambda reader, name: {'pmic.bin': stock_blob}[name]), \
                mock.patch.object(assembly.release_files.uefi_recipe, 'rebuild',
                                  lambda r, own, files, enc: v4(own + b''.join(files))):
            out = assembly.unpacked(rel, cache, self.root / 'work')
        self.assertEqual((out / 'setup' / assembly.release_files.UEFI).read_bytes(), v4(b'own' + blob + blob + stock_blob))
        self.assertEqual((rel.out / assembly.KEPT_MODULES / blob_sha).read_bytes(), blob)

    def test_one_lost_file_among_many_is_asked_for_again_and_what_arrived_stays(self):
        """W-469: one reset connection among 175 small files ended an update after 17 minutes."""
        import hashlib
        import urllib.error
        files = [b'module %d' % i for i in range(20)]
        rows = [(f'https://raw.githubusercontent.com/o/r/c/{i}', hashlib.sha256(b).hexdigest(), len(b)) for i, b in enumerate(files)]
        release = types.SimpleNamespace(published=None, shell=None, progress=None)
        asked = []

        def get(broken):
            def fetch(url, path, track, digest):
                asked.append(url)
                if broken(url):
                    raise urllib.error.URLError(ConnectionResetError(104, 'Connection reset by peer'))
                path.write_bytes(files[int(url.rsplit('/', 1)[1])])
            return fetch
        with mock.patch.object(assembly.transfer, 'get', get(lambda url: url == rows[7][0] and asked.count(url) == 1)):
            self.assertEqual(assembly.published(release, self.root / 'uefi', rows), files)
        self.assertEqual((len(asked), asked[-1]), (21, rows[7][0]))
        asked.clear()
        with mock.patch.object(assembly.transfer, 'get', get(lambda url: url in (rows[3][0], rows[7][0]))), \
                self.assertRaisesRegex(OSError, '2 of 20 files did not arrive'):
            assembly.published(release, self.root / 'second', rows)
        self.assertEqual(len(list((self.root / 'second').iterdir())), 18)


if __name__ == '__main__':
    unittest.main()
