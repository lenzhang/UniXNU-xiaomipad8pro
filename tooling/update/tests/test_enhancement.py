# SPDX-License-Identifier: GPL-2.0-or-later
"""Real standalone packer -> macOS CLI and boot installer on a synthetic Data volume."""
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

import fixture  # sets the update module search path
import enhancement
import updater

UPDATE = Path(__file__).resolve().parents[1]
RELEASE = runpy.run_path(str(UPDATE.parent / 'release/test-directmetal-directinfer-packs.py'))
BUNDLE = RELEASE['BUNDLE']
METAL = f'private/var/ngpu/app-library/Frameworks/{BUNDLE}/Contents/MacOS/NativeAdrenoMetal'
INFER = 'usr/local/libexec/piano-aned-helper'


class Standalone(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.base = Path(tmp.name)
        metal, infer = RELEASE['products'](cls.base / 'inputs')
        for version in ('v1', 'v2'):
            if version == 'v2':
                (infer / 'mlx/settings.json').unlink()
            for path in (metal / 'Contents/MacOS/NativeAdrenoMetal', infer / 'piano-ane/piano-aned-helper'):
                path.write_text(version)
            subprocess.run([sys.executable, '-B', RELEASE['PACK'], '--dist', cls.base / version, '--version', version,
                            '--metal', metal, '--infer', infer], check=True, stdout=subprocess.DEVNULL)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=self.base)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.stage = self.root / 'private/var/piano/userland'
        self.stage.mkdir(parents=True)
        (self.stage / 'manifest.tsv').write_text('# original stage\n')
        (self.stage / 'SHA256SUMS').write_text('OS identity')
        self.dist = self.root / 'dist'
        shutil.copytree(self.base / 'v1', self.dist)
        helpers = self.root / 'usr/local/libexec/piano-update'
        helpers.mkdir(parents=True)
        shutil.copyfile(UPDATE / 'install-pack.sh', helpers / 'install-pack.sh')
        fake = self.root / 'commands'
        fake.mkdir()
        unavailable = 'touch "$PIANO_USERLAND_ROOT/nonstock"; exit 127'
        for name, command in {'python3': unavailable, 'zstd': unavailable,
                              'id': 'echo 0', 'logger': 'exit 0', 'launchctl': 'exit 1',
                              'sysctl': 'case "$*" in *bootflag*) touch "$PIANO_USERLAND_ROOT/bootflag"; exit 1;; esac\n'
                                        '[ "$*" = "-n machdep.piano_ane_state" ] && printf "version=2\\nready=1\\n"',
                              'ioreg': """echo '"MetalPluginName" = "NativeAdrenoMetal6"'""",
                              'shutdown': 'touch "$PIANO_USERLAND_ROOT/reboot"',
                              'diskutil': 'touch "$PIANO_USERLAND_ROOT/disk" ; exit 1'}.items():
            script = fake / name
            script.write_text('#!/bin/sh\n' + command + '\n')
            script.chmod(0o755)
        self.env = dict(os.environ, PIANO_USERLAND_ROOT=str(self.root), PIANO_USERLAND_NOCHOWN='1',
                        PATH=f'{fake}:/usr/bin:/bin:/usr/sbin:/sbin', PIANO_TEST_NO_REAL_DEVICE='1')

    def install(self, name, *extra, source=None, error=None):
        result = subprocess.run(['sh', UPDATE / 'piano-update.sh', 'install', '--pack', name, '--from', source or self.dist, *extra],
                                env=self.env, capture_output=True, text=True)
        if error:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn(error, result.stderr)
            self.assertNotIn('Traceback', result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        for forbidden in ('nonstock', 'bootflag', 'reboot', 'disk', 'Volumes/Shared/piano-update/request.json', 'EFI', 'boot_a'):
            self.assertFalse((self.root / forbidden).exists())
        self.assertFalse(list(self.stage.glob('.pack-*')))
        self.assertEqual((self.stage / 'SHA256SUMS').read_text(), 'OS identity')
        self.assertEqual((self.stage / 'manifest.tsv').read_text(), '# original stage\n')

    def test_each_pack_updates_independently(self):
        for name, live, other in (('directmetal', METAL, INFER), ('directinfer', INFER, METAL)):
            with self.subTest(name):
                self.install(name)
                self.assertEqual((self.root / live).read_text(), 'v1')
                self.assertEqual(json.loads((self.stage / 'files' / name / 'manifest.json').read_text())['version'], 'v1')
                if name == 'directmetal':
                    self.assertFalse((self.root / other).exists())
                    self.assertEqual(len(list((self.root / 'usr/local/share/directmetal/metallib').glob('*.metallib'))), 15)
                    self.assertTrue((self.root / METAL.replace('app-library/Frameworks', 'addons')).is_symlink())
                else:
                    self.assertEqual((self.root / other).read_text(), 'v2')
                    self.assertTrue((self.root / 'private/var/piano/npu-dsp/libpiano_npu_skel.so').is_file())
                    self.assertTrue((self.root / 'usr/local/libexec/piano-fastrpc/libcdsprpc.dylib').is_file())
                manifest = self.base / f'v2/{name}.manifest.json'
                self.install(name, '--manifest-sha256', hashlib.sha256(manifest.read_bytes()).hexdigest(), source=manifest)
                self.assertEqual((self.root / live).read_text(), 'v2')
        self.assertEqual((self.root / METAL).read_text(), 'v2')

    def test_boot_reinstalls_pack_from_merged_list(self):
        self.install('directinfer')
        self.assertFalse((self.root / METAL).exists())
        (self.root / INFER).unlink()
        result = subprocess.run(['sh', UPDATE.parent / 'userland/install.sh', '--boot'], capture_output=True, text=True,
                                env=dict(self.env, PIANO_USERLAND_STAGE=str(self.stage)))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((self.root / INFER).read_text(), 'v1')

    def test_archive_selection_retirement_and_receipt(self):
        self.install('directinfer', source=self.dist / 'directinfer-v1-arm64e.tar.gz')
        tool = self.root / 'usr/local/libexec/directinfer/mlx/settings.json'
        self.assertTrue(tool.exists())
        receipt = self.root / 'private/var/db/piano-userland/receipt.tsv'
        shutil.copyfile(self.stage / 'manifest.packs.tsv', receipt)
        self.install('directinfer', source=self.base / 'v2')
        self.assertFalse(tool.exists())
        self.assertEqual(receipt.read_bytes(), (self.stage / 'manifest.packs.tsv').read_bytes())
        self.assertNotIn('mlx/settings.json', receipt.read_text())

    def test_missing_driver_or_symlink_in_live_path(self):
        (self.root / 'commands/ioreg').write_text('#!/bin/sh\nexit 1\n')
        self.install('directmetal', error='cannot determine running kernel ABI')
        (self.root / 'usr/local/libexec/piano-fastrpc').symlink_to(self.dist)
        self.install('directinfer', error='symbolic link')
        self.assertFalse((self.dist / 'libcdsprpc.dylib').exists())
        self.assertFalse((self.root / INFER).exists())

    def test_dry_run_never_opens_maintenance_volumes(self):
        self.install('directinfer', '--dry-run')
        self.assertFalse((self.root / 'private/var/db/piano-userland').exists())
        with mock.patch.dict(os.environ, self.env), mock.patch.object(updater, 'open_tablet', side_effect=AssertionError), \
                mock.patch.object(sys, 'argv', ['updater.py', 'install', '--pack', 'directinfer', '--from', str(self.dist), '--dry-run']):
            updater.main()
        self.assertFalse((self.stage / 'files').exists())

    def test_mismatched_abis_and_unknown_metadata(self):
        for name, key in fixture.package.PACK_ABI.items():
            file = self.dist / f'{name}.manifest.json'
            manifest = json.loads(file.read_text())
            manifest['abi_requirements'][key] += 1
            file.write_text(json.dumps(manifest))
            self.install(name, error='kernel ABI mismatch')
            self.assertFalse((self.stage / 'files').exists())
            manifest['abi_requirements'][key] -= 1
            manifest['abi_requirements']['future_note'] = 'ignored'
            manifest['build'] = 'future'
            manifest['files'][0]['description'] = 'ignored'
            file.write_text(json.dumps(manifest))
            self.install(name, '--dry-run')

    def test_digest_failures_preserve_installed_version(self):
        self.install('directinfer', source=self.base / 'v2')
        self.install('directinfer', '--manifest-sha256', '0' * 64, error='manifest SHA-256 mismatch')
        file = self.dist / 'directinfer.manifest.json'
        manifest = json.loads(file.read_text())
        manifest['files'][0]['sha256'] = 'a' * 64
        file.write_text(json.dumps(manifest))
        self.install('directinfer', error='file SHA-256 mismatch')
        (self.dist / 'directinfer-v1-arm64e.tar.gz').write_bytes(b'damaged')
        self.install('directinfer', error='archive SHA-256 mismatch')
        self.assertEqual((self.root / INFER).read_text(), 'v2')
        self.assertEqual((self.stage / 'files/directinfer/piano-ane/piano-aned-helper').read_text(), 'v2')

    def test_archive_links_duplicates_and_unlisted_files(self):
        file = self.dist / 'directinfer.manifest.json'
        manifest = json.loads(file.read_text())
        path = self.dist / 'directinfer-v1-arm64e.tar.gz'
        first = manifest['files'][0]
        for kind in ('link', 'duplicate', 'unlisted'):
            data = io.BytesIO()
            with tarfile.open(fileobj=data, mode='w') as tar:
                entry = tarfile.TarInfo(first['path'] if kind != 'unlisted' else '../outside')
                if kind == 'link':
                    entry.type, entry.linkname = tarfile.SYMTYPE, '/outside'
                elif kind == 'duplicate':
                    entry.size = first['size']
                    tar.addfile(entry, io.BytesIO(first['path'].encode()))
                tar.addfile(entry, io.BytesIO(first['path'].encode()))
            path.write_bytes(gzip.compress(data.getvalue()))
            manifest['pack_sha256'] = hashlib.sha256(path.read_bytes()).hexdigest()
            file.write_text(json.dumps(manifest))
            self.install('directinfer', error='pack member')
        self.assertFalse((self.stage / 'files').exists())

    def test_unsafe_manifest_paths_and_wrong_pack(self):
        file = self.dist / 'directmetal.manifest.json'
        self.install('directinfer', source=file, error='expected a directinfer manifest')
        manifest = json.loads(file.read_text())
        for path in ('metallib/../../outside', '/tmp/escape', 'piano-ane/piano-aned-helper', manifest['files'][1]['path'].upper()):
            manifest['files'][0]['path'] = path
            file.write_text(json.dumps(manifest))
            self.install('directmetal', error='unsafe or duplicate')
        self.assertFalse((self.stage / 'files').exists())

    def test_failed_switch_rolls_back_live_and_staged_files(self):
        self.install('directmetal')
        original = (self.stage / 'manifest.packs.tsv').read_bytes()
        replace = os.replace

        def fail_once(source, dest):
            if source.name == 'manifest.tsv':
                raise OSError('injected write failure')
            return replace(source, dest)

        with mock.patch.dict(os.environ, self.env), mock.patch.object(enhancement.os, 'replace', fail_once), \
                self.assertRaisesRegex(OSError, 'injected write failure'):
            updater.install_pack('directmetal', self.base / 'v2')
        self.assertEqual((self.root / METAL).read_text(), 'v1')
        self.assertEqual((self.stage / 'manifest.packs.tsv').read_bytes(), original)
        self.assertEqual((self.stage / 'files/directmetal' / RELEASE['BUNDLE'] / 'Contents/MacOS/NativeAdrenoMetal').read_text(), 'v1')


if __name__ == '__main__':
    unittest.main()
