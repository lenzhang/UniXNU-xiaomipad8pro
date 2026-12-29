#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the same parser and extraction path as the release consumer, offline."""
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('packs', Path(__file__).with_name('fetch-enhancement-packs.py'))
packs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(packs)

BUNDLE = 'NativeAdrenoMetal6.bundle'
MEMBER = f'{BUNDLE}/Contents/MacOS/NativeAdrenoMetal'


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Packs(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cache = self.root / 'cache'
        self.local = self.root / 'local'
        self.local.mkdir()
        env = patch.dict(os.environ, PIANO_PACKS_DIR=str(self.local))
        env.start()
        self.addCleanup(env.stop)
        network = patch('urllib.request.urlopen', side_effect=AssertionError('unexpected network'))
        self.download = network.start()
        self.addCleanup(network.stop)
        self.pin = dict(packs.pins()['directmetal'])
        self.files = {
            f'{BUNDLE}/Contents/Info.plist': b'<plist/>',
            f'{BUNDLE}/Contents/MacOS/NativeAdrenoMetal': b'plugin',
            f'{BUNDLE}/Contents/MacOS/libpiano_a830_direct.dylib': b'direct',
            f'{BUNDLE}/Contents/MacOS/libpiano_a830_compiler.dylib': b'compiler',
            'metallib/vector_add.metallib': b'shader',
        }

    def fixture(self, folder=None, extra=None, tamper=False, abi=6, link=None):
        folder = folder or self.local
        folder.mkdir(exist_ok=True)
        archive = folder / Path(self.pin['archive_url']).name
        with tarfile.open(archive, 'w:gz') as tar:
            for name, data in self.files.items():
                if link and name == link.name:
                    tar.addfile(link)
                    continue
                info = tarfile.TarInfo(name)
                info.size = len(data)
                info.mode = 0o755 if '/MacOS/' in name else 0o644
                tar.addfile(info, io.BytesIO(b'x' * len(data) if tamper else data))
            if extra:
                tar.addfile(extra)
        self.pin['pack_sha256'] = sha(archive.read_bytes())
        meta = folder / 'directmetal.manifest.json'
        meta.write_text(json.dumps(dict(name='directmetal', version=self.pin['version'], arch='arm64e',
            archive_format='tar.gz', abi_requirements={'a830_user_client': abi}, pack_sha256=self.pin['pack_sha256'],
            files=[dict(path=name, size=len(data), sha256=sha(data)) for name, data in self.files.items()])))
        self.pin['manifest_sha256'] = sha(meta.read_bytes())

    def fetch(self):
        return packs.fetch(self.pin, self.cache)

    def test_feeds_retire_directinfer_and_keep_directmetal(self):
        self.assertEqual(set(packs.pins()), {'directmetal'})
        res = subprocess.run([sys.executable, '-B', str(Path(__file__).with_name('fetch-enhancement-packs.py')),
                              '--pack', 'directinfer', '--cache-dir', str(self.cache)],
                             capture_output=True, text=True)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn('directinfer is retired', res.stderr)

    def test_flat_and_reuse_clean_tree(self):
        self.fixture()
        root = self.fetch()
        (root / 'stale').touch()
        for path in self.local.iterdir():
            path.unlink()
        self.assertEqual(self.fetch(), root)
        self.assertFalse((root / 'stale').exists())
        for name, data in self.files.items():
            self.assertEqual((root / name).read_bytes(), data)

    def test_nested(self):
        self.fixture(self.local / 'directmetal')
        self.assertTrue((self.fetch() / MEMBER).stat().st_mode & 0o111)

    def test_shared_tree_stays_put_but_damage_is_repaired(self):
        self.fixture()
        path = self.fetch() / MEMBER
        with path.open('rb') as reader:
            self.assertTrue(os.path.samestat(os.fstat(reader.fileno()), (self.fetch() / MEMBER).stat()))
        path.write_bytes(b'broken')
        self.assertEqual((self.fetch() / MEMBER).read_bytes(), self.files[MEMBER])
        outside = self.root / 'outside'
        outside.write_bytes(self.files[MEMBER])
        path.unlink()
        path.symlink_to(outside)
        self.assertFalse((self.fetch() / MEMBER).is_symlink())
        self.assertEqual(outside.read_bytes(), self.files[MEMBER])

    def test_repairs_cache_and_exports_original_bytes(self):
        self.fixture(self.cache)
        archive = next(self.cache.glob('*.gz'))
        good = archive.read_bytes()
        archive.write_bytes(b'bad')
        self.download.side_effect = lambda *a, **kw: io.BytesIO(good)
        dist = self.root / 'dist'
        packs.fetch(self.pin, self.cache, dist)
        self.download.assert_called_once_with(self.pin['archive_url'], timeout=90)
        self.assertEqual((dist / archive.name).read_bytes(), good)
        self.assertEqual(sha((dist / 'directmetal.manifest.json').read_bytes()), self.pin['manifest_sha256'])
        self.fetch()
        self.download.assert_called_once()

    def test_bad_manifest_sha(self):
        self.fixture()
        self.pin['manifest_sha256'] = '0' * 64
        self.download.side_effect = lambda *a, **kw: io.BytesIO(b'invalid')
        with self.assertRaisesRegex(ValueError, 'SHA-256'):
            self.fetch()
        self.download.assert_called_once()

    def test_bad_pack_sha(self):
        self.fixture()
        next(self.local.glob('*.gz')).write_bytes(b'bad')
        self.download.side_effect = lambda *a, **kw: io.BytesIO(b'invalid')
        with self.assertRaisesRegex(ValueError, 'archive SHA-256'):
            self.fetch()

    def test_tampered_member(self):
        self.fixture(tamper=True)
        with self.assertRaisesRegex(ValueError, 'SHA-256'):
            self.fetch()

    def test_member_size(self):
        self.fixture()
        meta = self.local / 'directmetal.manifest.json'
        manifest = json.loads(meta.read_bytes())
        manifest['files'][0]['size'] += 1
        meta.write_text(json.dumps(manifest))
        self.pin['manifest_sha256'] = sha(meta.read_bytes())
        with self.assertRaisesRegex(ValueError, 'size mismatch'):
            self.fetch()

    def test_abi(self):
        self.fixture(abi=99)
        with self.assertRaisesRegex(packs.package.Bad, 'ABI mismatch'):
            self.fetch()
        for pin in packs.pins().values():
            with self.assertRaisesRegex(ValueError, 'feed ABI mismatch'):
                packs.fetch(dict(pin, abi_version=99), self.cache)

    def test_symlink(self):
        self.files['metallib/link.metallib'] = b''
        link = tarfile.TarInfo('metallib/link.metallib')
        link.type, link.linkname = tarfile.SYMTYPE, '../../escape'
        self.fixture(link=link)
        with self.assertRaisesRegex(ValueError, 'non-regular'):
            self.fetch()

    def test_traversal_and_duplicate(self):
        for name in ('../../escape', '/absolute', next(iter(self.files))):
            self.fixture(extra=tarfile.TarInfo(name))
            with self.assertRaisesRegex(ValueError, 'unexpected'):
                self.fetch()

    def test_guard(self):
        self.files['metallib/boot.img'] = b'bad'
        self.fixture()
        with self.assertRaisesRegex(ValueError, 'forbidden'):
            self.fetch()


if __name__ == '__main__':
    unittest.main()
