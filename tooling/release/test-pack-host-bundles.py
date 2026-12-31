#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for tooling/release/pack-host-bundles.py and pack-maint-release.py --host-bundles."""
import gzip
import hashlib
import importlib.machinery
import importlib.util
import io
import json
from pathlib import Path
import shutil
import tarfile
import tempfile
import unittest
import zipfile

REPO = Path(__file__).resolve().parents[2]


def load_mod(name, relative):
    loader = importlib.machinery.SourceFileLoader(name, str(REPO / relative))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(module)
    return module


bundles = load_mod('pack_host_bundles', 'tooling/release/pack-host-bundles.py')
maint_test = load_mod('test_pack_maint_release_for_bundles', 'tooling/release/test-pack-maint-release.py')


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def make_pack_archive(files_map):
    tar_buf = io.BytesIO()
    with tarfile.open(fileobj=tar_buf, mode='w') as tar:
        for name, data in sorted(files_map.items()):
            info = tarfile.TarInfo(name)
            info.size = len(data)
            info.mtime = 0
            tar.addfile(info, io.BytesIO(data))
    gz_buf = io.BytesIO()
    with gzip.GzipFile(filename='', mode='wb', fileobj=gz_buf, mtime=0) as gz:
        gz.write(tar_buf.getvalue())
    return gz_buf.getvalue()


class PackHostBundlesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='piano-host-bundles-')
        cls.addClassCleanup(tmp.cleanup)
        cls.base = Path(tmp.name).resolve()
        cls.built = maint_test.Built(cls.base / 'built')
        cls.dist = cls.base / 'dist'
        cls.built.pack(cls.dist)

        cls.packs_dir = cls.base / 'packs'
        cls.packs_dir.mkdir()
        up = bundles.update_package
        for name in bundles.active_pack_names():
            abi_key = up.PACK_ABI[name]
            arc_name = up.pack_filename(name, '1.2.0', 'tar.gz')
            if name == 'directmetal':
                bundle = up.metal_bundle(6)
                files_map = {
                    f'{bundle}/Contents/Info.plist': b'<plist/>\n',
                    f'{bundle}/Contents/MacOS/NativeAdrenoMetal': maint_test.signed(b'NativeAdrenoMetal', 0),
                    f'{bundle}/Contents/MacOS/libpiano_a830_direct.dylib': maint_test.signed(b'libpiano_a830_direct', 0),
                    f'{bundle}/Contents/MacOS/libpiano_a830_compiler.dylib': maint_test.signed(b'libpiano_a830_compiler', 0),
                    'metallib/default.metallib': b'metallib-placeholder',
                }
                abi_val = 6
            else:
                files_map = {
                    **{f'piano-ane/{prog}': maint_test.signed(prog.encode(), 0) for prog in up.ANE_PROGRAMS},
                    f'piano-ane/{up.SKELETON}': b'npu-skeleton-placeholder',
                    **{f'fastrpc/{rpc}': maint_test.signed(rpc.encode(), 0) for rpc in up.RPC_FILES},
                }
                abi_val = 1
            arc_bytes = make_pack_archive(files_map)
            (cls.packs_dir / arc_name).write_bytes(arc_bytes)
            meta = {
                'name': name,
                'arch': 'arm64e',
                'version': '1.2.0',
                'archive_format': 'tar.gz',
                'abi_requirements': {abi_key: abi_val},
                'pack_sha256': sha256_bytes(arc_bytes),
                'files': [
                    {'path': rel, 'size': len(blob), 'sha256': sha256_bytes(blob)}
                    for rel, blob in sorted(files_map.items())
                ],
            }
            (cls.packs_dir / f'{name}.manifest.json').write_text(json.dumps(meta, indent=2) + '\n')

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=self.base)
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)

    def test_01_builds_deterministic_windows_macos_linux_bundles_with_complete_offline_cache(self):
        pt_win = self.work / 'pt-win'
        pt_mac = self.work / 'pt-mac'
        pt_lin = self.work / 'pt-lin'
        for d, exe in ((pt_win, 'fastboot.exe'), (pt_mac, 'fastboot'), (pt_lin, 'fastboot')):
            d.mkdir()
            (d / exe).write_bytes(b'synthetic-fastboot-tool')
            (d / 'NOTICE.txt').write_text('Apache-2.0\n')
        (pt_win / 'AdbWinApi.dll').write_bytes(b'synthetic-dll')

        out1 = self.work / 'out1'
        out2 = self.work / 'out2'
        out1.mkdir()
        out2.mkdir()
        kwargs = dict(
            dist=self.dist,
            version='v1.2.0',
            uefi_sources=self.base / 'built/sources',
            packs_dir=self.packs_dir,
            platform_tools={'windows': pt_win, 'macos': pt_mac, 'linux': pt_lin},
            allow_network=False,
        )
        paths1 = bundles.build_host_bundles(output_dir=out1, **kwargs)
        paths2 = bundles.build_host_bundles(output_dir=out2, **kwargs)

        self.assertEqual([p.name for p in paths1], [
            'UniXNU-piano-1.2.0-windows.zip',
            'UniXNU-piano-1.2.0-macos.zip',
            'UniXNU-piano-1.2.0-linux.zip',
        ])
        for p1, p2 in zip(paths1, paths2):
            self.assertEqual(p1.read_bytes(), p2.read_bytes(), f'{p1.name} is not deterministic')

        self.assertTrue((out1 / 'HOST-BUNDLES-SHA256SUMS').is_file())
        _, remote_uefi = bundles.remote_uefi_recipe(self.dist)
        self.assertGreater(len(remote_uefi), 0)

        for os_name, zpath in zip(('windows', 'macos', 'linux'), paths1):
            stem = f'UniXNU-piano-1.2.0-{os_name}'
            with zipfile.ZipFile(zpath, 'r') as zf:
                infos = {i.filename[len(stem) + 1:]: i for i in zf.infolist()}
                for common in ('installer.img', 'PREBUILT-SHA256SUMS', 'cache/PREBUILT-SHA256SUMS',
                               'cache/CACHE-SHA256SUMS', 'cache/prebuilt-manifest.json',
                               *(f'cache/{n}.manifest.json' for n in bundles.active_pack_names()),
                               *(f'cache/{a}' for a in bundles.prebuilt.ARCHIVE_NAMES.values()),
                               *(f'cache/uefi/{sha}' for sha in remote_uefi)):
                    self.assertIn(common, infos)
                self.assertNotIn('cache/directinfer.manifest.json', infos)
                if os_name == 'windows':
                    self.assertIn('install.cmd', infos)
                    self.assertIn('platform-tools/fastboot.exe', infos)
                    self.assertIn('platform-tools/AdbWinApi.dll', infos)
                    cmd_raw = zf.read(f'{stem}/install.cmd')
                    self.assertNotIn(b'\n', cmd_raw.replace(b'\r\n', b''))
                else:
                    self.assertIn('install.sh', infos)
                    self.assertIn('platform-tools/fastboot', infos)
                    self.assertEqual((infos['install.sh'].external_attr >> 16) & 0o777, 0o755)
                    self.assertEqual((infos['platform-tools/fastboot'].external_attr >> 16) & 0o777, 0o755)
                if os_name == 'linux':
                    self.assertIn('70-unixnu-piano-installer.rules', infos)

    def test_02_compliance_gate_refuses_apple_binaries_vendor_blobs_unpinned_uefi_and_pii(self):
        out = self.work / 'clean'
        out.mkdir()
        built = bundles.build_host_bundles(
            dist=self.dist,
            output_dir=out,
            version='1.2.0',
            targets=('macos',),
            uefi_sources=self.base / 'built/sources',
            packs_dir=self.packs_dir,
            allow_network=False,
        )
        clean_zip = built[0]
        _, remote_uefi = bundles.remote_uefi_recipe(self.dist)
        allowed_uefi = {sha: info[1] for sha, info in remote_uefi.items()}
        stem = 'UniXNU-piano-1.2.0-macos'

        unpinned_uefi = b'unpinned-uefi-driver'
        unpinned_sha = sha256_bytes(unpinned_uefi)
        home_leak = b'/home/' + b'builder/secret-build-tree\n'
        lan_leak = b'http://192.' + b'168.1.50:8080\n'

        bad_injections = [
            ('cache/com.apple.kernel', maint_test.signed(b'com.apple.kernel', 1), 'Apple'),
            ('cache/wifi/amss20.bin', b'VENDOR_BLOB', 'firmware'),
            ('cache/apple/26C91/x.trustcache.deflate', b'raw', r'forbidden type \(\.deflate\)'),
            (f'cache/uefi/{unpinned_sha}', unpinned_uefi, 'unpinned UEFI'),
            ('cache/note.txt', home_leak, 'home path'),
            ('cache/proxy.txt', lan_leak, 'LAN address'),
        ]
        for rel_name, bad_bytes, reason in bad_injections:
            with self.subTest(rel_name=rel_name):
                tampered = self.work / f'bad-{Path(rel_name).name}.zip'
                with zipfile.ZipFile(clean_zip, 'r') as src, zipfile.ZipFile(tampered, 'w') as dst:
                    cache_sums = src.read(f'{stem}/cache/CACHE-SHA256SUMS').decode('utf-8')
                    if rel_name.startswith('cache/'):
                        cache_sums += f'{sha256_bytes(bad_bytes)}  {rel_name[len("cache/"):]}\n'
                    for item in src.infolist():
                        if item.filename == f'{stem}/cache/CACHE-SHA256SUMS':
                            dst.writestr(item, cache_sums.encode('utf-8'))
                        else:
                            dst.writestr(item, src.read(item.filename))
                    zi = zipfile.ZipInfo(f'{stem}/{rel_name}', date_time=bundles.ZIP_DATE_TIME)
                    zi.external_attr = (0o100644 & 0xFFFF) << 16
                    dst.writestr(zi, bad_bytes)

                with self.assertRaisesRegex(ValueError, reason):
                    bundles.verify_host_bundle(tampered, 'macos', '1.2.0', allowed_uefi_digests=allowed_uefi)


if __name__ == '__main__':
    unittest.main()
