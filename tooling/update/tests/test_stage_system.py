#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for pre-reboot macOS staging (`tooling/update/stage_system.py` and `piano-update stage-system`)."""
import gzip
import hashlib
import http.server
import io
import json
import lzma
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest
from unittest import mock
import zipfile
import zlib

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
sys.path[:0] = [str(HERE), str(HERE.parent), str(REPO / 'tooling/installer')]
import assembly  # noqa: E402
import macos_release  # noqa: E402
import stage_system  # noqa: E402
from test_python_kit import install_kit  # noqa: E402
import transfer  # noqa: E402

TOOL = HERE.parent / 'piano-update.sh'
ENV_MOD = runpy.run_path(str(REPO / 'tooling/installer/build-environment'))
HOOK_MOD = runpy.run_path(str(REPO / 'tooling/installer/boot-hook.py'))
# A macOS as a user has it: without Homebrew, python.org's Python, Xcode and the Command Line Tools. Apple's stubs are there and lead nowhere.
STOCK_MACOS = ['/usr/bin/sandbox-exec', '-p', '(version 1)(allow default)(deny file-read* process-exec* ' + ' '.join(
    f'(subpath "{path}")' for path in ('/opt/homebrew', '/usr/local', '/Library/Frameworks/Python.framework', '/Library/Developer',
                                       '/Applications/Xcode.app', '/usr/bin/python3', '/usr/bin/xcrun')) + ')']


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def make_aea_header(fcs_url):
    kv = b'com.apple.wkms.fcs-key-url\x00' + fcs_url.encode('utf-8')
    auth = struct.pack('<I', 4 + len(kv)) + kv
    return struct.pack('<4sII', b'AEA1', 1, len(auth)) + auth + (b'encrypted-aea-body-' * 64)


class RangeServerHandler(http.server.BaseHTTPRequestHandler):
    def do_HEAD(self):
        data = self.server.routes.get(self.path)
        if data is None:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        if self.path.endswith('.ipsw'):
            self.send_header('x-amz-meta-digest-sha256', self.server.ipsw_server_sha)
        self.end_headers()

    def do_GET(self):
        data = self.server.routes.get(self.path)
        if data is None:
            self.send_error(404)
            return
        rng = self.headers.get('Range')
        if rng and rng.startswith('bytes='):
            start_s, end_s = rng[len('bytes='):].split('-', 1)
            start = int(start_s)
            end = int(end_s) if end_s else len(data) - 1
            end = min(end, len(data) - 1)
            piece = data[start:end + 1]
            self.send_response(206)
            self.send_header('Content-Length', str(len(piece)))
            self.send_header('Content-Range', f'bytes {start}-{end}/{len(data)}')
            self.end_headers()
            self.wfile.write(piece)
            return
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


class StageSystemTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='piano-stage-system-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), RangeServerHandler)
        self.server.routes = {}
        self.server.ipsw_server_sha = 'server-pinned-digest'
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        self.base_url = f'http://127.0.0.1:{self.server.server_port}'

        self.uefi_blob = b'pinned-remote-uefi-driver-' * 32
        self.uefi_sha = sha256_bytes(self.uefi_blob)
        self.server.routes['/uefi/Drivers/Test.ffs'] = self.uefi_blob

        recipe = {
            'sources': {'piano-uefi': f'{self.base_url}/uefi', 'stock': 'tablet://stock'},
            'files': [
                {'source': 'piano-uefi', 'path': 'Drivers/Test.ffs', 'sha256': self.uefi_sha, 'bytes': len(self.uefi_blob)},
                {'source': 'stock', 'path': 'abl.elf', 'sha256': 'c' * 64, 'bytes': 16},
            ],
        }
        setup_tar = io.BytesIO()
        recipe_raw = json.dumps(recipe).encode('utf-8')
        with tarfile.open(fileobj=setup_tar, mode='w') as tar:
            ti = tarfile.TarInfo('setup/uefi.recipe.json')
            ti.size = len(recipe_raw)
            tar.addfile(ti, io.BytesIO(recipe_raw))
        self.setup_zst = subprocess.check_output(['zstd', '-1', '-q', '-c'], input=setup_tar.getvalue())

        self.build = macos_release.build()
        _, real_members = transfer.apple_members(self.build)
        self.apple_files = {}
        ipsw_buf = io.BytesIO()
        pins_members = []
        with zipfile.ZipFile(ipsw_buf, 'w', compression=zipfile.ZIP_DEFLATED) as zf:
            for comp, m in real_members.items():
                fn = m['file']
                if fn.endswith('.aea'):
                    raw = make_aea_header('https://wkms-public.apple.com/fcs-keys/test-key')
                else:
                    raw = f'apple-{comp}-im4p-content-'.encode('utf-8') * 32
                self.apple_files[comp] = (fn, raw)
                # Store AEA uncompressed and IM4P deflated to test both ZIP methods!
                zf.writestr(m['path'], raw, compress_type=zipfile.ZIP_STORED if fn.endswith('.aea') else zipfile.ZIP_DEFLATED)
                pins_members.append({
                    'component': comp,
                    'file': fn,
                    'path': m['path'],
                    'size': len(raw),
                    'sha256': sha256_bytes(raw),
                    'crc32': f'{zlib.crc32(raw):08x}',
                })
        self.ipsw_bytes = ipsw_buf.getvalue()
        self.server.routes['/apple/Restore.ipsw'] = self.ipsw_bytes
        self.server.routes['/fcs-keys/test-key'] = b'-----BEGIN PUBLIC KEY-----\nTEST\n-----END PUBLIC KEY-----\n'

        self.pins = {
            'ipsw': {
                'build': self.build,
                'url': 'https://updates.cdn-apple.com/apple/Restore.ipsw',
                'size': len(self.ipsw_bytes),
                'server_sha256': self.server.ipsw_server_sha,
            },
            'members': pins_members,
        }

        self.archives = {
            'piano-prebuilt-kernel.tar.zst': b'kernel-zst-' * 64,
            'piano-prebuilt-kexts.tar.zst': b'kexts-zst-' * 64,
            'piano-prebuilt-setup.tar.zst': self.setup_zst,
            'piano-prebuilt-userland.tar.zst': b'userland-zst-' * 64,
        }
        manifest = {
            'version': '1.2.0',
            'archives': {
                role: {'filename': f'piano-prebuilt-{role}.tar.zst',
                       'bytes': len(self.archives[f'piano-prebuilt-{role}.tar.zst']),
                       'sha256': sha256_bytes(self.archives[f'piano-prebuilt-{role}.tar.zst'])}
                for role in ('kernel', 'kexts', 'setup', 'userland')
            },
        }
        self.manifest_bytes = json.dumps(manifest, indent=2).encode('utf-8')
        self.top_files = {'prebuilt-manifest.json': self.manifest_bytes, **self.archives}
        self.embedded_sums = ''.join(f'{sha256_bytes(v)}  {k}\n' for k, v in self.top_files.items())
        self.installer_bytes = self._make_installer_img(self.embedded_sums)
        self.full_sums = self.embedded_sums + f'{sha256_bytes(self.installer_bytes)}  installer.img\n'

        for name, data in {**self.top_files, 'installer.img': self.installer_bytes,
                           'PREBUILT-SHA256SUMS': self.full_sums.encode('utf-8')}.items():
            self.server.routes[f'/releases/v1.2.0/{name}'] = data

        self.server.routes['/api/releases'] = json.dumps([
            {
                'tag_name': 'v1.1.0',
                'draft': False,
                'assets': [{'name': 'PREBUILT-SHA256SUMS', 'browser_download_url': f'{self.base_url}/old'},
                           {'name': 'installer.img', 'browser_download_url': f'{self.base_url}/old/installer.img'}],
            },
            {
                'tag_name': 'v1.2.0',
                'draft': False,
                'assets': [
                    {'name': name, 'browser_download_url': f'{self.base_url}/releases/v1.2.0/{name}'}
                    for name in ('PREBUILT-SHA256SUMS', 'installer.img', *self.top_files)
                ],
            },
        ]).encode('utf-8')

        self.esp = self.root / 'esp'
        (self.esp / 'EFI/UniXNU/Installer/1.1.0-deadbeef').mkdir(parents=True)
        (self.esp / 'EFI/UniXNU/Installer/1.1.0-deadbeef/Image').write_bytes(b'old-kernel')
        (self.esp / 'EFI/UniXNU/Installer/backup').mkdir(parents=True)
        (self.esp / 'EFI/UniXNU/Installer/backup/keep.txt').write_text('keep\n')
        (self.esp / 'EFI/UniXNU/unixnu.toml').write_text(
            'version = 1\ndefault = "macos"\ntimeout = 3\n\n'
            '[[entry]]\nid = "macos"\ntype = "darwin-arm64"\ntitle = "macOS"\n\n'
            '[[entry]]\nid = "maint-linux"\ntype = "linux"\ntitle = "Maintenance Linux"\n'
            'path = "\\\\EFI\\\\UniXNU\\\\Installer\\\\1.1.0-deadbeef\\\\Image"\n'
            'initrd = "\\\\EFI\\\\UniXNU\\\\Installer\\\\1.1.0-deadbeef\\\\initramfs.img"\n'
            'dtb = "\\\\EFI\\\\UniXNU\\\\Installer\\\\1.1.0-deadbeef\\\\piano.dtb"\n'
            'args = "rdinit=/init"\n'
        )

    def _make_installer_img(self, sums_text):
        cpio_dir = self.root / f'cpio-{hashlib.sha256(sums_text.encode()).hexdigest()[:8]}'
        files = {
            'init': b'#!/bin/sh\n',
            'opt/piano/release.json': json.dumps({'version': '1.2.0', 'assets': f'{self.base_url}/releases/v1.2.0'}).encode(),
            'opt/piano/prebuilt.sha256': sums_text.encode('utf-8'),
            'opt/piano/src/tooling/repro/pins.json': json.dumps(self.pins).encode('utf-8'),
        }
        for rel, data in files.items():
            p = cpio_dir / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        cpio_out = cpio_dir.with_suffix('.cpio')
        ENV_MOD['newc'](cpio_dir, cpio_out)
        ramdisk = lzma.compress(cpio_out.read_bytes(), check=lzma.CHECK_CRC32)
        initrd_sha = sha256_bytes(ramdisk)
        cmdline = f'console=tty0 rdinit=/init piano.installer=1 piano.initrd_sha256={initrd_sha}'.encode('ascii')
        return HOOK_MOD['write_v2_boot'](
            gzip.compress(b'linux-Image-bytes', mtime=0),
            ramdisk,
            b'piano-dtb-bytes',
            cmdline,
            0,
            ENV_MOD['ADDRESSES'],
        )

    def test_01_stage_release_populates_shared_cache_updates_esp_and_satisfies_offline_ready(self):
        shared_mount = self.root / 'Volumes/Shared'
        cache_dir = shared_mount / 'piano-cache'
        # Put a stale archive in cache_dir to ensure clean_stale_cache removes old bytes.
        cache_dir.mkdir(parents=True)
        (cache_dir / 'piano-prebuilt-kernel.tar.zst').write_bytes(b'old-v1.1.0-kernel')

        # Redirect official Apple CDN calls in stage_system to our local Range HTTP server.
        orig_open = stage_system.open_apple

        def local_apple_open(req, proxies=None, timeout=60):
            rewritten = req.full_url.replace('https://updates.cdn-apple.com', self.base_url)
            rewritten = rewritten.replace('https://wkms-public.apple.com', self.base_url)
            new_req = stage_system.urllib.request.Request(rewritten, headers=dict(req.header_items()), method=req.get_method())
            resp = stage_system.urllib.request.urlopen(new_req, timeout=timeout)
            resp.geturl = lambda: req.full_url
            return resp

        with mock.patch.object(stage_system, 'open_apple', local_apple_open):
            meta = stage_system.stage_release(
                cache_dir=cache_dir,
                esp_root=self.esp,
                include_apple_full=True,
                releases_url=f'{self.base_url}/api/releases',
                proxies={},
            )

        self.assertEqual(meta['version'], '1.2.0')
        self.assertEqual(meta['uefi_modules'], 1)
        self.assertTrue(meta['apple_full'])
        self.assertTrue((cache_dir / 'CACHE-READY').is_file())
        self.assertEqual((cache_dir / 'uefi' / self.uefi_sha).read_bytes(), self.uefi_blob)

        # ESP EFI/UniXNU/Installer updated in place, old version removed, backup preserved!
        self.assertTrue(meta['esp_installer'].startswith('EFI/UniXNU/Installer/1.2.0-'))
        new_inst_dir = self.esp / meta['esp_installer']
        folder_tag = new_inst_dir.name
        self.assertTrue((new_inst_dir / 'Image').is_file())
        self.assertEqual((new_inst_dir / 'Image').read_bytes(), b'linux-Image-bytes')
        self.assertEqual((new_inst_dir / 'piano.dtb').read_bytes(), b'piano-dtb-bytes')
        self.assertFalse((self.esp / 'EFI/UniXNU/Installer/1.1.0-deadbeef').exists())
        self.assertTrue((self.esp / 'EFI/UniXNU/Installer/backup/keep.txt').is_file())
        menu_text = (self.esp / 'EFI/UniXNU/unixnu.toml').read_text()
        self.assertIn(folder_tag, menu_text)
        self.assertNotIn('1.1.0-deadbeef', menu_text)

        # Cross-verify with Maintenance Linux's assembly.offline_ready!
        fake_apple_members = {
            m['component']: {**m, 'bytes': m['size'], 'plain': m['file'].endswith('.aea')}
            for m in self.pins['members']
        }
        sums_on_maint = self.root / 'maint-prebuilt.sha256'
        sums_on_maint.write_text(self.full_sums)
        with mock.patch.multiple(transfer,
                                 HOST_CACHE_DIR=self.root / 'no_host',
                                 SHARED_MOUNT_DIR=shared_mount,
                                 ESP_MOUNT_DIR=self.root / 'no_esp',
                                 PARTLABEL_DIR=self.root / 'no_parts',
                                 USB_SYSFS=self.root / 'no_usb'), \
                mock.patch.object(transfer, 'apple_members', return_value=({'build': self.build}, fake_apple_members)), \
                mock.patch.object(transfer.apple_aea, 'archive_key', lambda values, pem: pem):
            self.assertTrue(assembly.offline_ready('update', esp_has_env=True, adopted_system=True, sums=sums_on_maint))
            self.assertTrue(assembly.offline_ready('reinstall-macos', esp_has_env=True, sums=sums_on_maint))

    def test_02_rejects_mismatched_internal_installer_sums_without_modifying_esp(self):
        before_menu = (self.esp / 'EFI/UniXNU/unixnu.toml').read_text()
        bad_img = self._make_installer_img(self.embedded_sums.replace(
            sha256_bytes(self.archives['piano-prebuilt-kernel.tar.zst']), '0' * 64))
        bad_sums = self.embedded_sums + f'{sha256_bytes(bad_img)}  installer.img\n'
        self.server.routes['/releases/v1.2.0/installer.img'] = bad_img
        self.server.routes['/releases/v1.2.0/PREBUILT-SHA256SUMS'] = bad_sums.encode('utf-8')

        with self.assertRaisesRegex(stage_system.StageError, 'internal prebuilt.sha256 mismatch'):
            stage_system.stage_release(
                cache_dir=self.root / 'bad-cache',
                esp_root=self.esp,
                include_apple_update=False,
                releases_url=f'{self.base_url}/api/releases',
                proxies={},
            )
        self.assertEqual((self.esp / 'EFI/UniXNU/unixnu.toml').read_text(), before_menu)

    def test_03_piano_update_sh_stage_system_hidden_esp_default_battery_guard_and_post_apply_deletion(self):
        local_rel = self.root / 'local-rel'
        local_rel.mkdir()
        for name, data in {**self.top_files, 'installer.img': self.installer_bytes,
                           'PREBUILT-SHA256SUMS': self.full_sums.encode('utf-8')}.items():
            (local_rel / name).write_bytes(data)

        mac = self.root / 'mac'
        (mac / 'private/var/piano/userland').mkdir(parents=True)
        (mac / 'private/var/db/piano-userland').mkdir(parents=True)
        # Note: NO /Volumes/Shared directory exists on fresh v1.2.0 tablets! Hidden ESP is used instead.
        esp_hidden = mac / 'Volumes/ESP'
        shutil.copytree(self.esp, esp_hidden)
        install_kit(mac)

        bin_dir = self.root / 'bin'
        bin_dir.mkdir()
        fakes = {
            'id': 'echo 0',
            'pmset': 'cat "$PAD/battery"',
            'sysctl': '''case "$*" in
              "-n kern.bootargs") cat "$PAD/bootargs" ;;
              "-w machdep.piano_bootflag=11") echo 176 > "$PAD/flag" ;;
              "-n machdep.piano_bootflag") cat "$PAD/flag" ;;
              "-w machdep.piano_bootguard_clear=1") exit 0 ;;
              *) exit 1 ;; esac''',
            'pgrep': 'exit 0',
            'lockf': 'exit 0',
            'sync': 'exit 0',
            'shutdown': 'echo "$*" >> "$PAD/restarts"',
            'logger': 'exit 0',
        }
        for name, body in fakes.items():
            p = bin_dir / name
            p.write_text('#!/bin/sh\n' + body + '\n')
            p.chmod(0o755)
        (self.root / 'flag').write_text('0\n')

        env = {
            **os.environ,
            'PATH': f'{bin_dir}:/usr/bin:/bin:/usr/sbin:/sbin',
            'PAD': str(self.root),
            'PIANO_USERLAND_ROOT': str(mac), 'PIANO_HEALTHY_AFTER': '0',
        }

        # 1) Low battery (<30% on Battery Power) is refused before staging or setting bootflag.
        (self.root / 'battery').write_text("Now drawing from 'Battery Power'\n -InternalBattery-0\t22%; discharging\n")
        low = subprocess.run(
            [*STOCK_MACOS, 'sh', str(TOOL), 'stage-system', '--restart', '--from', str(local_rel), '--no-apple-kernel'],
            env=env, capture_output=True, text=True,
        )
        self.assertNotEqual(low.returncode, 0)
        self.assertIn('connect the charger', low.stdout + low.stderr)
        self.assertFalse((self.root / 'restarts').exists())

        # 2) Sufficient battery stages directly into hidden ESP EFI/UniXNU/Cache + writes auto-update.json + sets bootflag=11!
        (self.root / 'battery').write_text("Now drawing from 'Battery Power'\n -InternalBattery-0\t85%; discharging\n")
        (esp_hidden / 'EFI/UniXNU/Cache/uefi').mkdir(parents=True)
        (esp_hidden / 'EFI/UniXNU/Cache/uefi' / self.uefi_sha).write_bytes(self.uefi_blob)
        ok = subprocess.run(
            [*STOCK_MACOS, 'sh', str(TOOL), 'stage-system', '--restart', '--from', str(local_rel), '--no-apple-kernel'],
            env=env, capture_output=True, text=True,
        )
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
        self.assertEqual((self.root / 'flag').read_text().strip(), '176')
        self.assertIn('-r now', (self.root / 'restarts').read_text())
        self.assertTrue((esp_hidden / 'EFI/UniXNU/Cache/CACHE-READY').is_file())
        auto_json = json.loads((esp_hidden / 'EFI/UniXNU/Installer/work/auto-update.json').read_text())
        self.assertEqual((auto_json['mode'], auto_json['version']), ('update', '1.2.0'))

        # 3) On first boot into upgraded v1.2.0 macOS, `piano-update boot` reads EFI/UniXNU/Update/1.2.0/userland-update.tar
        #    from hidden ESP, installs userland, and IMMEDIATELY deletes EFI/UniXNU/Update/1.2.0 and all of EFI/UniXNU/Cache but uefi/!
        apply_body = (
            'P=$PIANO_USERLAND_ROOT/private/var/piano\n'
            'mkdir -p "$P/userland"\n'
            'printf "stage-1.2.0\\n" > "$P/userland/SHA256SUMS"\n'
        ).encode('utf-8')
        apply_sha = sha256_bytes(apply_body)
        stage_sha = sha256_bytes(b'stage-1.2.0\n')
        (esp_hidden / 'EFI/UniXNU/Update/1.2.0').mkdir(parents=True)
        (esp_hidden / 'EFI/UniXNU/Update/1.2.0/apply-update.sh').write_bytes(apply_body)
        (esp_hidden / 'EFI/UniXNU/Update/1.2.0/userland-update.tar').write_bytes(b'tarball-bytes-to-delete')
        (esp_hidden / 'EFI/UniXNU/Update/state.json').write_text(json.dumps({
            'default': {'version': '1.2.0', 'subject': '', 'stage': stage_sha},
            'rollback': None,
            'result': {'ok': True, 'text': ''},
        }))
        (mac / 'private/var/piano/userland/SHA256SUMS').write_text('old-stage\n')
        (self.root / 'bootargs').write_text(f'piano-version=1.2.0 piano-userland={apply_sha}\n')
        boot_res = subprocess.run(['sh', str(TOOL), 'boot'], env=env, capture_output=True, text=True)
        self.assertEqual(boot_res.returncode, 0, boot_res.stdout + boot_res.stderr)
        self.assertEqual((mac / 'private/var/piano/userland/SHA256SUMS').read_text(), 'stage-1.2.0\n')
        self.assertFalse((esp_hidden / 'EFI/UniXNU/Update/1.2.0').exists(), 'userland tarball must be deleted immediately after apply')
        cache = esp_hidden / 'EFI/UniXNU/Cache'
        self.assertEqual([p.relative_to(cache).as_posix() for p in sorted(cache.rglob('*'))], ['uefi', f'uefi/{self.uefi_sha}'],
                         'the staged archives go immediately after apply; the UEFI modules stay for the next update')
        self.assertEqual((cache / 'uefi' / self.uefi_sha).read_bytes(), self.uefi_blob)

        # 4) Migrated Shared user files (shared-migrated.tar on ESP) are unpacked into /Users/Shared/Recovered-From-Shared
        #    and deleted immediately, while an intentionally kept /Volumes/Shared stays untouched except for piano-update residue!
        mig_tar = esp_hidden / 'EFI/UniXNU/Update/shared-migrated.tar'
        with tarfile.open(mig_tar, 'w') as tf:
            note_bytes = b'user document from shared\n'
            ti = tarfile.TarInfo('docs/readme.txt')
            ti.size = len(note_bytes)
            tf.addfile(ti, io.BytesIO(note_bytes))
        kept_shared = mac / 'Volumes/Shared'
        (kept_shared / 'piano-update/old').mkdir(parents=True)
        (kept_shared / 'my-photo.jpg').write_bytes(b'jpeg-data')
        hk_res = subprocess.run(['sh', str(TOOL), 'housekeeping'], env=env, capture_output=True, text=True)
        self.assertEqual(hk_res.returncode, 0, hk_res.stdout + hk_res.stderr)
        self.assertFalse(mig_tar.exists())
        self.assertEqual((mac / 'Users/Shared/Recovered-From-Shared/docs/readme.txt').read_bytes(), b'user document from shared\n')
        self.assertEqual((kept_shared / 'my-photo.jpg').read_bytes(), b'jpeg-data')
        self.assertFalse((kept_shared / 'piano-update').exists())

    def test_04_mount_esp_nobrowse_cleans_dirty_fat32_bit_with_fsck_msdos_first(self):
        calls = []

        def fake_run(cmd, **_kw):
            calls.append(list(cmd))
            rc = 1 if cmd[0] == '/sbin/fsck_msdos' else 0
            return subprocess.CompletedProcess(cmd, rc)

        with mock.patch.object(Path, 'is_file', return_value=True), \
                mock.patch.object(stage_system.subprocess, 'run', side_effect=fake_run):
            mounted = stage_system._mount_esp_nobrowse('disk0s35', self.root / 'mnt-esp')

        self.assertTrue(mounted)
        self.assertEqual(calls[0], ['/sbin/fsck_msdos', '-y', '/dev/rdisk0s35'])
        self.assertEqual(calls[1], ['/sbin/mount_msdos', '-o', 'nobrowse', '/dev/disk0s35', str(self.root / 'mnt-esp')])

    def test_04b_boot_partition_is_found_without_diskutil(self):
        """W-467: storagekitd lost a disk notification at an early boot, diskutil never answered, the update stood still."""
        media = [{'IORegistryEntryName': 'Xiaomi UFS 4.0 EFI Media', 'BSD Name': 'disk0', 'Content': 'GUID_partition_scheme'},
                 {'IORegistryEntryName': 'EFI System Partition', 'BSD Name': 'disk0s1',
                  'Content': 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'},
                 {'IORegistryEntryName': 'PIANOESP', 'BSD Name': 'disk5s9', 'Content': 'EBD0A0A2-B9E5-4433-87C0-68B6B72699C7'},
                 {'IORegistryEntryName': 'esp', 'Content': ''},
                 {'IORegistryEntryName': 'Macintosh HD', 'BSD Name': 'disk4s1', 'Content': '41504653-0000-11AA-AA11-00306543ECAC'}]

        def answer(raw, rc=0):
            def run(cmd, **kw):
                self.assertEqual(cmd[0], '/usr/sbin/ioreg')
                self.assertTrue(kw['timeout'])
                if rc:
                    raise subprocess.CalledProcessError(rc, cmd)
                return subprocess.CompletedProcess(cmd, 0, raw)
            return mock.patch.object(stage_system.subprocess, 'run', side_effect=run)

        with answer(plistlib.dumps(media)):
            self.assertEqual(stage_system._find_macos_esp_device(), ['disk0s1', 'disk5s9'])
        for raw, rc in ((b'', 0), (b'<plist', 0), (b'', 1)):
            with answer(raw, rc):
                self.assertEqual(stage_system._find_macos_esp_device(), [])

        text = TOOL.read_text()
        function = text[text.index('esp_partitions() {'):]
        function = function[:function.index('\n}\n') + 3]
        fakes = self.root / 'bin-ioreg'
        fakes.mkdir()
        listing = '\n'.join(
            f'+-o {m["IORegistryEntryName"]}{at}  <class IOMedia, id 0x1000001ba, registered, matched, active, busy 0 (0 ms), retain 9>\n'
            '    {\n' + ''.join(f'      "{key}" = "{m[key]}"\n' for key in keys if key in m) + '    }\n'
            for m, at, keys in zip(media, ('', '@1', '@9', '@3', '@1'), (('Content', 'BSD Name'), ('BSD Name', 'Content')) * 3))
        (fakes / 'ioreg').write_text(f"#!/bin/sh\ncat <<'EOT'\n{listing}EOT\n")
        (fakes / 'diskutil').write_text('#!/bin/sh\nsleep 600\n')
        for fake in fakes.iterdir():
            fake.chmod(0o755)
        found = subprocess.run(['sh', '-c', function + 'esp_partitions'], capture_output=True, text=True, timeout=20,
                               env={**os.environ, 'PATH': f'{fakes}:/usr/bin:/bin'})
        self.assertEqual(found.stdout.split(), ['disk0s1', 'disk5s9'], found.stderr)

    def _compile_esp_fat_tool(self, dest_path):
        dest_path = Path(dest_path)
        dest_path.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            'xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
            str(REPO / 'tooling/native/piano-esp-fat/piano-esp-fat.c'),
            '-o', str(dest_path),
        ], check=True)
        return dest_path

    def _make_4k_esp_image(self, img_path, size_mib=264):
        img_path = Path(img_path)
        total_bytes = size_mib * 1024 * 1024
        with img_path.open('wb') as fh:
            fh.truncate(total_bytes)
        mformat = shutil.which('mformat') or '/opt/homebrew/bin/mformat'
        subprocess.run([
            mformat, '-i', str(img_path), '-F', '-S', '5', '-M', '4096',
            '-T', str(total_bytes // 4096), '-c', '1', '-v', 'PIANOESP', '::',
        ], check=True)
        return img_path

    def _assert_fsck_msdos_clean(self, img_path):
        res = subprocess.run(['/sbin/fsck_msdos', '-n', str(img_path)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, f'fsck_msdos -n failed:\n{res.stdout}\n{res.stderr}')

    def test_05_raw_fat32_4k_piano_update_boot_without_vfs_mount(self):
        """W-402: When VFS mount_msdos/diskutil mount fail on macOS 27.3.1 (no msdosfs.kext in 26C91 base KC)
        and /Volumes/Shared is absent, piano-update.sh boot uses piano-esp-fat directly on the 4096-byte-sector
        FAT32 ESP slice, applies userland-update.tar, preserves state.json ok:true, writes healthy, deletes
        <ver>/ and EFI/UniXNU/Cache inside the FAT32 image, and leaves /sbin/fsck_msdos -n 100% clean."""
        mac = self.root / 'mac-raw-boot'
        (mac / 'private/var/piano/userland').mkdir(parents=True)
        (mac / 'private/var/db/piano-userland').mkdir(parents=True)
        fat_bin = self._compile_esp_fat_tool(mac / 'usr/local/libexec/piano-update/piano-esp-fat')

        esp_img = self._make_4k_esp_image(self.root / 'esp-boot-4k.img', size_mib=264)
        apply_body = (
            'P=$PIANO_USERLAND_ROOT/private/var/piano\n'
            'rm -rf "$P/userland.prev"\n'
            'mv "$P/userland" "$P/userland.prev"\n'
            'mkdir -p "$P/userland"\n'
            'printf "1111  manifest.tsv\\n2222  files/piano-monitor/PianoMonitor\\n" > "$P/userland/SHA256SUMS"\n'
            'echo "--live done: ok" > "$PIANO_USERLAND_ROOT/private/var/db/piano-userland/live.log"\n'
        ).encode('utf-8')
        apply_sha = sha256_bytes(apply_body)
        new_sums = b'1111  manifest.tsv\n2222  files/piano-monitor/PianoMonitor\n'
        stage_sha = sha256_bytes(new_sums)

        seed_src = self.root / 'seed-files'
        seed_src.mkdir()
        initial_esp_files = {
            'EFI/UniXNU/unixnu.toml': (self.esp / 'EFI/UniXNU/unixnu.toml').read_bytes(),
            'EFI/UniXNU/Cache/stale-installer.img': b'stale-cache-bytes-' * 2048,
            'EFI/UniXNU/Cache/apple/26C91/KernelCache': b'staged-apple-kernel-' * 1024,
            'EFI/UniXNU/Cache/uefi/' + self.uefi_sha: self.uefi_blob,
            'EFI/UniXNU/piano-touch.numbers': b'\x01made up\x00' * 90,
            'EFI/UniXNU/Update/1.2.1/apply-update.sh': apply_body,
            'EFI/UniXNU/Update/1.2.1/userland-update.tar': b'raw-fat32-userland-tarball-' * 512,
            'EFI/UniXNU/Update/state.json': json.dumps({
                'default': {'version': '1.2.1', 'subject': 'v1.2.1', 'stage': stage_sha},
                'rollback': None,
                'result': {'ok': True, 'text': ''},
            }).encode('utf-8'),
        }
        for idx, (rel, body) in enumerate(initial_esp_files.items()):
            f = seed_src / f's-{idx}'
            f.write_bytes(body)
            subprocess.run([str(fat_bin), 'put', str(esp_img), str(f), rel], check=True)
        self._assert_fsck_msdos_clean(esp_img)

        (mac / 'private/var/piano/userland/SHA256SUMS').write_text(
            '0000  manifest.tsv\n1111  files/piano-monitor/PianoMonitor\n'
        )

        bin_dir = self.root / 'bin-raw-boot'
        bin_dir.mkdir()
        fakes = {
            'id': 'echo 0',
            'mount_msdos': 'exit 1',
            'diskutil': 'exit 1',
            'shutdown': 'exit 0',
            'sysctl': f'''case "$*" in
              "-n kern.bootargs") echo "piano-version=1.2.1 piano-userland={apply_sha}" ;;
              "-w machdep.piano_bootguard_clear=1") exit 0 ;;
              *) exit 1 ;; esac''',
            'pgrep': 'exit 0',
            'lockf': 'exit 0',
            'sync': 'exit 0',
            'logger': 'exit 0',
        }
        for name, body in fakes.items():
            p = bin_dir / name
            p.write_text('#!/bin/sh\n' + body + '\n')
            p.chmod(0o755)

        env = {
            **os.environ,
            'PATH': f'{bin_dir}:/usr/bin:/bin:/usr/sbin:/sbin',
            'PIANO_USERLAND_ROOT': str(mac), 'PIANO_HEALTHY_AFTER': '0',
            'PIANO_ESP_DEVICE': str(esp_img),
        }
        pen = mac / 'usr/local/bin/piano-pen'
        pen.parent.mkdir(parents=True, exist_ok=True)
        pen.write_text('#!/bin/sh\n[ "$1" = numbers ] && cp "$2" "$PIANO_USERLAND_ROOT/numbers"\n')
        pen.chmod(0o755)
        boot_res = subprocess.run(['sh', str(TOOL), 'boot'], env=env, capture_output=True, text=True)
        self.assertEqual(boot_res.returncode, 0, boot_res.stdout + boot_res.stderr)
        self.assertEqual((mac / 'private/var/piano/userland/SHA256SUMS').read_bytes(), new_sums)
        self.assertEqual((mac / 'numbers').read_bytes(), initial_esp_files['EFI/UniXNU/piano-touch.numbers'])

        # Read back state.json & healthy directly from the 4096-byte-sector FAT32 image via mcopy AND piano-esp-fat!
        mcopy = shutil.which('mcopy') or '/opt/homebrew/bin/mcopy'
        state_out = self.root / 'readback-state.json'
        subprocess.run([mcopy, '-i', str(esp_img), '::EFI/UniXNU/Update/state.json', str(state_out)], check=True)
        state_doc = json.loads(state_out.read_text())
        self.assertIs(state_doc['result']['ok'], True)

        healthy_out = self.root / 'readback-healthy'
        subprocess.run([str(fat_bin), 'get', str(esp_img), 'EFI/UniXNU/Update/healthy', str(healthy_out)], check=True)
        self.assertEqual(healthy_out.read_text().strip(), f'1.2.1 {stage_sha}')

        # Both <ver>/ and all of EFI/UniXNU/Cache but uefi/ MUST be deleted inside the FAT32 image, and fsck_msdos -n must pass 0!
        self.assertNotEqual(
            subprocess.run([str(fat_bin), 'exists', str(esp_img), 'EFI/UniXNU/Update/1.2.1']).returncode, 0
        )
        self.assertNotEqual(
            subprocess.run([str(fat_bin), 'exists', str(esp_img), 'EFI/UniXNU/Cache/stale-installer.img']).returncode, 0
        )
        cache_out = self.root / 'readback-cache'
        subprocess.run([str(fat_bin), 'extract', str(esp_img), 'EFI/UniXNU/Cache', str(cache_out)], check=True)
        self.assertEqual({p.relative_to(cache_out).as_posix(): p.read_bytes() for p in cache_out.rglob('*') if p.is_file()},
                         {f'uefi/{self.uefi_sha}': self.uefi_blob})
        self._assert_fsck_msdos_clean(esp_img)

        # Also test `piano-update status` reading state.json via raw FAT32!
        st_res = subprocess.run(['sh', str(TOOL), 'status'], env=env, capture_output=True, text=True)
        self.assertEqual(st_res.returncode, 0, st_res.stdout + st_res.stderr)
        self.assertIn('running: 1.2.1', st_res.stdout)
        self.assertIn('last update: done', st_res.stdout)

    def test_05b_a_pack_gets_the_trust_cache_of_the_next_start_from_raw_fat32(self):
        mac = self.root / 'mac-raw-pack'
        fat_bin = self._compile_esp_fat_tool(mac / 'usr/local/libexec/piano-update/piano-esp-fat')
        (mac / 'usr/local/libexec/piano-update/install-pack.sh').write_text('cp "$PIANO_BOOT_TRUST" "$PIANO_USERLAND_ROOT/got"\n')
        esp_img = self._make_4k_esp_image(self.root / 'esp-pack-4k.img', size_mib=264)
        trust = bytes(range(256)) * 1800
        menu = b'version = 1\n[boot]\ndefault = "android"\n[[entry]]\nid = "macos"\ntype = "xnu"\npath = "Payloads/v-1/kernel.macho"\n'
        for idx, (rel, body) in enumerate({'EFI/UniXNU/unixnu.toml': menu,
                                           'EFI/UniXNU/Payloads/v-1/kernel.macho.trustcache': trust}.items()):
            f = self.root / f'pack-seed-{idx}'
            f.write_bytes(body)
            subprocess.run([str(fat_bin), 'put', str(esp_img), str(f), rel], check=True)
        before = sha256_bytes(esp_img.read_bytes())
        bin_dir = self.root / 'bin-raw-pack'
        bin_dir.mkdir()
        for name, body in {'id': 'echo 0', 'mount_msdos': 'exit 1', 'diskutil': 'exit 1', 'sysctl': 'exit 1'}.items():
            (bin_dir / name).write_text('#!/bin/sh\n' + body + '\n')
            (bin_dir / name).chmod(0o755)
        res = subprocess.run(['sh', str(TOOL), 'install', '--pack', 'directmetal'], capture_output=True, text=True,
                             env={**os.environ, 'PATH': f'{bin_dir}:/usr/bin:/bin:/usr/sbin:/sbin',
                                  'PIANO_USERLAND_ROOT': str(mac), 'PIANO_ESP_DEVICE': str(esp_img)})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((mac / 'got').read_bytes(), trust)
        self.assertEqual(sha256_bytes(esp_img.read_bytes()), before)
        self.assertFalse(list((mac / 'private/var/piano').glob('.esp-mount.*')))

    def test_05c_the_boot_partition_is_not_mounted_where_piano_esp_fat_is_installed(self):
        """W-548: mount_msdos works now. The boot files still go through piano-esp-fat's ordered writes."""
        mac = self.root / 'mac-no-mount'
        fat_bin = self._compile_esp_fat_tool(self.root / 'bin-no-mount-tool/piano-esp-fat')
        esp_img = self._make_4k_esp_image(self.root / 'esp-no-mount-4k.img', size_mib=264)
        for idx, (rel, body) in enumerate({
                'EFI/UniXNU/unixnu.toml': (self.esp / 'EFI/UniXNU/unixnu.toml').read_bytes(),
                'EFI/UniXNU/Update/state.json': b'{"default": {"version": "1.2.1"}, "result": {"ok": true, "text": ""}}'}.items()):
            f = self.root / f'no-mount-seed-{idx}'
            f.write_bytes(body)
            subprocess.run([str(fat_bin), 'put', str(esp_img), str(f), rel], check=True)
        mac.mkdir()
        bin_dir = self.root / 'bin-no-mount'
        bin_dir.mkdir()
        mounts = self.root / 'mounts'
        for name, body in {
                'id': 'echo 0', 'diskutil': 'exit 1', 'sysctl': 'exit 1', 'lockf': 'exit 0', 'logger': 'exit 0',
                # as a real mount: what it shows then has the boot files
                'mount_msdos': f'echo "$*" >> "{mounts}"; for last; do :; done; mkdir -p "$last/EFI/UniXNU/Update"',
                # the tool on a partition that is a file here
                'esp-fat': f'for a; do shift; [ "$a" = /dev/rdisk977s1 ] && a={esp_img}; set -- "$@" "$a"; done; exec {fat_bin} "$@"',
        }.items():
            (bin_dir / name).write_text('#!/bin/sh\n' + body + '\n')
            (bin_dir / name).chmod(0o755)
        env = {**os.environ, 'PATH': f'{bin_dir}:/usr/bin:/bin:/usr/sbin:/sbin', 'PIANO_USERLAND_ROOT': str(mac),
               'PIANO_ESP_DEVICE': 'disk977s1', 'PIANO_ESP_FAT': str(bin_dir / 'esp-fat')}
        res = subprocess.run(['sh', str(TOOL), 'status'], env=env, capture_output=True, text=True)
        self.assertIn('last update: done', res.stdout, res.stdout + res.stderr)
        self.assertFalse(mounts.exists(), 'mounted')

        with mock.patch.dict(os.environ, {'PIANO_ESP_FAT': str(fat_bin)}, clear=False), \
                mock.patch.object(stage_system, '_find_macos_esp_device', return_value=['disk977s1']), \
                mock.patch.object(stage_system, '_raw_esp_device_path', return_value=str(esp_img)), \
                mock.patch.object(stage_system, '_mount_esp_nobrowse', return_value=True) as mount:
            with stage_system.open_hidden_esp() as mnt:
                self.assertTrue((mnt / 'EFI/UniXNU/unixnu.toml').is_file())
        mount.assert_not_called()

    def test_06_raw_fat32_4k_stage_system_open_hidden_esp_writes_cache_installer_menu_and_passes_fsck(self):
        """W-402: stage_system.open_hidden_esp() falls back to piano-esp-fat when _mount_esp_nobrowse fails,
        enforces real ESP free_bytes, leaves ESP untouched on exception, and commits EFI/UniXNU/Cache/*,
        EFI/UniXNU/Installer/<ver>-<sha8>/*, EFI/UniXNU/unixnu.toml, and auto-update.json cleanly."""
        fat_bin = self._compile_esp_fat_tool(self.root / 'bin-esp-fat/piano-esp-fat')
        esp_img = self._make_4k_esp_image(self.root / 'esp-stage-4k.img', size_mib=264)

        seed_dir = self.root / 'stage-seed'
        seed_dir.mkdir()
        kept_payload = b'untouched-installed-macos-kernelcollection-' * 64
        seed_items = {
            'EFI/UniXNU/unixnu.toml': (self.esp / 'EFI/UniXNU/unixnu.toml').read_bytes(),
            'EFI/UniXNU/Installer/1.1.0-deadbeef/Image': b'old-1.1.0-linux-image',
            'EFI/UniXNU/Installer/backup/keep.txt': b'keep\n',
            'EFI/UniXNU/Payloads/v-1.2.0-abcd1234/kernel.macho': kept_payload,
            'EFI/UniXNU/Cache/piano-prebuilt-kernel.tar.zst': b'stale-1.1.0-kernel-archive',
            'EFI/UniXNU/Cache/uefi/' + self.uefi_sha: self.uefi_blob,
            'EFI/UniXNU/Cache/uefi/' + 'd' * 64: b'a module of the version before',
        }
        for idx, (rel, body) in enumerate(seed_items.items()):
            p = seed_dir / f'item-{idx}'
            p.write_bytes(body)
            subprocess.run([str(fat_bin), 'put', str(esp_img), str(p), rel], check=True)
        self._assert_fsck_msdos_clean(esp_img)

        local_rel = self.root / 'local-rel-raw'
        local_rel.mkdir()
        for name, data in {**self.top_files, 'installer.img': self.installer_bytes,
                           'PREBUILT-SHA256SUMS': self.full_sums.encode('utf-8')}.items():
            (local_rel / name).write_bytes(data)

        with mock.patch.dict(os.environ, {'PIANO_ESP_FAT': str(fat_bin)}, clear=False), \
                mock.patch.object(stage_system, '_find_macos_esp_device', return_value=[str(esp_img)]), \
                mock.patch.object(stage_system, '_mount_esp_nobrowse', return_value=False):
            # 1) Raising an exception inside open_hidden_esp MUST NOT commit partial changes to esp_img!
            with self.assertRaisesRegex(stage_system.StageError, 'simulated abort'):
                with stage_system.open_hidden_esp() as mnt:
                    self.assertIsNotNone(stage_system.esp_free_bytes_for(mnt))
                    (mnt / 'EFI/UniXNU/unixnu.toml').write_text('corrupted\n')
                    raise stage_system.StageError('simulated abort')

            mcopy = shutil.which('mcopy') or '/opt/homebrew/bin/mcopy'
            chk_menu = self.root / 'menu-after-abort.toml'
            subprocess.run([mcopy, '-i', str(esp_img), '::EFI/UniXNU/unixnu.toml', str(chk_menu)], check=True)
            self.assertIn('1.1.0-deadbeef', chk_menu.read_text())

            # 2) Insufficient real ESP free_bytes must raise StageError instead of trusting APFS /tmp free space!
            inspected = stage_system.inspect_installer_image(local_rel / 'installer.img')
            with stage_system.open_hidden_esp() as mnt:
                with self.assertRaisesRegex(stage_system.StageError, 'ESP needs'):
                    stage_system.update_esp_installer(mnt, '1.2.0', inspected, esp_free_bytes=1024)

            # 3) Full end-to-end raw-FAT32 stage_system.main() against the 4K-sector FAT32 image!
            stage_system.main(['--from', str(local_rel), '--no-apple-kernel'])

        self._assert_fsck_msdos_clean(esp_img)

        # Verify every expected file inside the 4096-byte-sector FAT32 image via mtools (mcopy) AND piano-esp-fat!
        readback_dir = self.root / 'readback-stage'
        subprocess.run([str(fat_bin), 'extract', str(esp_img), 'EFI/UniXNU', str(readback_dir)], check=True)

        self.assertTrue((readback_dir / 'Cache/CACHE-READY').is_file())
        for name, want_bytes in {**self.top_files, 'installer.img': self.installer_bytes}.items():
            self.assertEqual((readback_dir / 'Cache' / name).read_bytes(), want_bytes)
        self.assertEqual({p.name: p.read_bytes() for p in (readback_dir / 'Cache/uefi').iterdir()}, {self.uefi_sha: self.uefi_blob},
                         'a module the new recipe does not name goes')

        # Old 1.1.0-deadbeef removed; backup/keep.txt and Payloads/v-1.2.0-abcd1234/kernel.macho untouched!
        self.assertFalse((readback_dir / 'Installer/1.1.0-deadbeef').exists())
        self.assertEqual((readback_dir / 'Installer/backup/keep.txt').read_bytes(), b'keep\n')
        self.assertEqual((readback_dir / 'Payloads/v-1.2.0-abcd1234/kernel.macho').read_bytes(), kept_payload)

        inst_dir_rel = stage_system.env_directory('1.2.0', inspected['cmdline'])
        inst_sub = readback_dir / Path(inst_dir_rel).relative_to('EFI/UniXNU')
        self.assertEqual((inst_sub / 'Image').read_bytes(), b'linux-Image-bytes')
        self.assertEqual((inst_sub / 'piano.dtb').read_bytes(), b'piano-dtb-bytes')

        mcopy_menu = self.root / 'mcopy-final-menu.toml'
        subprocess.run([mcopy, '-i', str(esp_img), '::EFI/UniXNU/unixnu.toml', str(mcopy_menu)], check=True)
        self.assertIn(inst_sub.name, mcopy_menu.read_text())
        self.assertNotIn('1.1.0-deadbeef', mcopy_menu.read_text())

        mcopy_auto = self.root / 'mcopy-auto-update.json'
        subprocess.run([mcopy, '-i', str(esp_img), '::EFI/UniXNU/Installer/work/auto-update.json', str(mcopy_auto)], check=True)
        auto_doc = json.loads(mcopy_auto.read_text())
        self.assertEqual((auto_doc['mode'], auto_doc['version']), ('update', '1.2.0'))

    def test_06b_programs_of_updates_that_are_over_make_room(self):
        """W-586: the 70 MB an update left in EFI/UniXNU/Update made the next one stop with "ESP needs ... MiB free"."""
        fat_bin = self._compile_esp_fat_tool(self.root / 'bin-esp-fat/piano-esp-fat')
        esp_img = self._make_4k_esp_image(self.root / 'esp-stale-4k.img', size_mib=264)
        state = {'default': {'version': '1.3.8-waiting', 'stage': 'e' * 64}, 'rollback': None, 'result': {'ok': True, 'text': ''}}
        keep = {
            'EFI/UniXNU/Update/state.json': json.dumps(state).encode(),
            'EFI/UniXNU/Update/healthy': b'1.3.8-running x\n',
            'EFI/UniXNU/Update/shared-migrated.tar': b'files of the owner',
            'EFI/UniXNU/Update/1.3.8-running/userland-update.tar': b'the running one',
            'EFI/UniXNU/Update/1.3.8-waiting/userland-update.tar': b'not yet installed',
            'EFI/UniXNU/Update/1.2.0/userland-update.tar': b'the one being staged',
            'EFI/UniXNU/Payloads/v-1.3.8-old/kernel.macho': b'a kernel',
            'EFI/UniXNU/k273/1.3.8-old/Image': b'another folder',
            'EFI/ubuntu/1.3.8-old/shimaa64.efi': b'another system',
            'piano-update/1.3.8-old/userland-update.tar': b'not in Update',
        }
        stale = {'EFI/UniXNU/Update/1.3.8-old/userland-update.tar': bytes(200 << 20),
                 'EFI/UniXNU/Update/1.3.7-older/apply-update.sh': b'cut before the rest was there'}
        for rel, body in {'EFI/UniXNU/unixnu.toml': (self.esp / stage_system.MENU_REL).read_bytes(), **keep, **stale}.items():
            (self.root / 'item').write_bytes(body)
            subprocess.run([str(fat_bin), 'put', str(esp_img), str(self.root / 'item'), rel], check=True)
        sysctl = self.root / 'bin-sysctl/sysctl'
        sysctl.parent.mkdir()
        sysctl.write_text('#!/bin/sh\n[ "$*" = "-n kern.bootargs" ] && echo "data-persist=2 piano-version=1.3.8-running x=1"\n')
        sysctl.chmod(0o755)
        inspected = stage_system.inspect_installer_image(self._local_release() / 'installer.img')
        inspected['env_files'] = dict(inspected['env_files'], Image=bytes(94 << 20))        # more than is free beside the stale folder
        with mock.patch.dict(os.environ, {'PIANO_ESP_FAT': str(fat_bin), 'PATH': f"{sysctl.parent}:{os.environ['PATH']}"}), \
                mock.patch.object(stage_system, '_find_macos_esp_device', return_value=[str(esp_img)]):
            stage_system.apply_esp_update_macos('1.2.0', inspected)
            self._assert_fsck_msdos_clean(esp_img)
            there = self.root / 'readback-stale'
            subprocess.run([str(fat_bin), 'extract', str(esp_img), '', str(there)], check=True)
            self.assertEqual({rel: (there / rel).read_bytes() if (there / rel).is_file() else None for rel in keep}, keep)
            self.assertEqual(sorted(p.name for p in (there / 'EFI/UniXNU/Update').iterdir() if p.is_dir()),
                             ['1.2.0', '1.3.8-running', '1.3.8-waiting'])

            # The whole of stage-system on a mounted partition; and without a state.json that can be read nothing goes.
            updates = self.esp / 'EFI/UniXNU/Update'
            for text, left in (('{', True), (json.dumps(state), False)):
                (updates / '1.3.8-old').mkdir(parents=True, exist_ok=True)
                (updates / 'state.json').write_text(text)
                stage_system.main(['--from', str(self.root / 'local-release'), '--no-apple-kernel', '--esp-root', str(self.esp)])
                self.assertEqual((updates / '1.3.8-old').exists(), left)

    def _local_release(self):
        place = self.root / 'local-release'
        place.mkdir()
        for name, data in {**self.top_files, 'installer.img': self.installer_bytes,
                           'PREBUILT-SHA256SUMS': self.full_sums.encode('utf-8')}.items():
            (place / name).write_bytes(data)
        return place

    def staged_uefi(self, files, answer, **options):
        """download_verified() of FILES modules on GitHub, one after another, with ANSWER(url) for the network: bytes or an error to
        raise. Returns [(url, timeout)] of every request, and the seconds slept."""
        asked, slept = [], []

        class Opener:
            def open(self, req, timeout=None):
                asked.append((req.full_url, timeout))
                body = answer(req.full_url)
                if isinstance(body, Exception):
                    raise body
                reply = io.BytesIO(body)
                reply.status = 200
                return reply

        getattr(stage_system, '_GOOD_MIRROR', {}).clear()
        self.addCleanup(getattr(stage_system, '_GOOD_MIRROR', {}).clear)
        with mock.patch.object(stage_system, 'build_opener', lambda proxies=None: Opener()), \
                mock.patch.object(stage_system.time, 'sleep', slept.append):
            for i in range(files):
                body = b'module %d' % i
                stage_system.download_verified(f'https://raw.githubusercontent.com/o/r/c/{i}', self.root / f'uefi-net/{i}',
                                               sha256_bytes(body), expected_size=len(body), **options)
        return asked, sum(slept)

    @staticmethod
    def module_of(url):
        return b'module ' + url.rsplit('/', 1)[1].encode()

    def test_08_unreachable_github_costs_one_short_timeout_and_not_one_per_module(self):
        def answer(url):
            return TimeoutError('timed out') if url.startswith('https://raw.') else self.module_of(url)
        asked, slept = self.staged_uefi(20, answer)
        direct = [timeout for url, timeout in asked if url.startswith('https://raw.')]
        self.assertEqual(direct, [5])
        self.assertEqual((len(asked), slept), (21, 0))

    def test_09_a_mirror_that_stops_answering_is_forgotten(self):
        first, second = (m.rstrip('/') for m in stage_system.GITHUB_MIRRORS[:2])

        def answer(url):
            if url.startswith('https://raw.') or (url.startswith(first) and not url.endswith('/0')):
                return TimeoutError('timed out')
            return self.module_of(url)
        asked, _ = self.staged_uefi(4, answer)
        self.assertTrue(asked[1][0].startswith(first))
        self.assertEqual([url for url, _ in asked[-1:]], [f'{second}/https://raw.githubusercontent.com/o/r/c/3'])
        self.assertEqual(len([1 for url, _ in asked if url.startswith('https://raw.')]), 2)

    def test_10_a_reachable_github_is_asked_once_per_module_and_no_mirror(self):
        asked, slept = self.staged_uefi(5, self.module_of)
        self.assertEqual([url for url, _ in asked], [f'https://raw.githubusercontent.com/o/r/c/{i}' for i in range(5)])
        self.assertEqual(slept, 0)

    def test_11_a_module_at_a_commit_also_comes_from_jsdelivr(self):
        commit = 'a1501e0c2e642d6ac0d8f52c85a7a1c9c0b0f3d1'
        url = f'https://raw.githubusercontent.com/o/r/{commit}/dir/m.efi'
        self.assertEqual([u for u in stage_system.mirror_urls(url, allow_mirrors=True) if 'fastly' in u],
                         [f'https://fastly.jsdelivr.net/gh/o/r@{commit}/dir/m.efi'])
        self.assertFalse([u for u in stage_system.mirror_urls(stage_system.RAW_MAIN_VERSION, allow_mirrors=True) if 'jsdelivr' in u])

    def test_07_install_sh_closes_fd9_lock_before_background_housekeeping(self):
        """W-402 regression: tooling/userland/install.sh must close FD 9 (install.lock) and reset signal traps
        in the background subshell spawning `piano-update housekeeping --delayed` so it never self-deadlocks."""
        install_sh = (REPO / 'tooling/userland/install.sh').read_text()
        self.assertIn('(trap - TERM HUP INT; exec 9>&-; exec /usr/local/bin/piano-update housekeeping --delayed)', install_sh)

        lock_file = self.root / 'install.lock'
        done_marker = self.root / 'housekeeping.done'
        child_script = self.root / 'fake-housekeeping.sh'
        child_script.write_text(
            '#!/bin/sh\n'
            f'/usr/bin/lockf -k "{lock_file}" true\n'
            f'printf "ok\\n" > "{done_marker}"\n'
        )
        child_script.chmod(0o755)

        parent_cmd = (
            'set -eu\n'
            'trap "" TERM HUP\n'
            f'exec 9> "{lock_file}"\n'
            f'/usr/bin/lockf -k "{lock_file}" /bin/sh -c \'\n'
            f'  (trap - TERM HUP INT; exec 9>&-; exec "{child_script}") >/dev/null 2>&1 &\n'
            '  sleep 0.1\n'
            '\'\n'
            'exec 9>&-\n'
            'for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do\n'
            f'  [ -f "{done_marker}" ] && exit 0\n'
            '  sleep 0.1\n'
            'done\n'
            'exit 1\n'
        )
        res = subprocess.run(['/bin/sh', '-c', parent_cmd], capture_output=True, text=True, timeout=5)
        self.assertEqual(res.returncode, 0, f'background child deadlocked on inherited FD 9: {res.stdout} {res.stderr}')
        self.assertEqual(done_marker.read_text().strip(), 'ok')


if __name__ == '__main__':
    unittest.main()
