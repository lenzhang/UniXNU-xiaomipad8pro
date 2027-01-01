#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The gate's cases follow yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/build/test_prebuilt.py.
"""A release from a synthetic build, through the gate and back: what the packer leaves out, what the gate refuses, and that the tablet's
assembly.py unpacks the same files and puts the UEFI together."""
import contextlib
import gzip
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
import lzma
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import types
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[2]


def load(name, relative):
    loader = importlib.machinery.SourceFileLoader(name, str(REPO / relative))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(module)
    return module


maint = load('pack_maint_release', 'tooling/release/pack-maint-release.py')
sys.path.insert(0, str(REPO / 'tooling/installer/tests'))
import test_board_files  # noqa: E402
import test_release_files  # noqa: E402
from test_boot_image import v4  # noqa: E402
picker = load('picker_assets', 'tooling/bootmenu/picker_assets.py')
firmware = load('test_uefi_recipe', 'tooling/firmware/test-uefi-recipe.py')
prebuilt, guard, recipe = maint.prebuilt, maint.guard, maint.uefi_recipe
BOARD = runpy.run_path(str(REPO / 'tooling/build/board.py'))
ENVIRONMENT = runpy.run_path(str(REPO / 'tooling/installer/build-environment'))
HOOK = runpy.run_path(str(REPO / 'tooling/installer/boot-hook.py'))
HOME = b'/home/' + b'builder/'   # in two parts, for the scan of this repository
BUNDLE = 'NativeAdrenoMetal6.bundle'


def macho(filetype=2, section=b'__text', size=16, tail=b''):
    """A Mach-O with one segment of one section."""
    sect = struct.pack('<16s16sQQIIIIIIII', section, b'__TEXT', 0xfffffe0007004000, size, 4096, 2, 0, 0, 0, 0, 0, 0)
    seg = struct.pack('<II16sQQQQiiii', 0x19, 72 + 80, b'__TEXT', 0xfffffe0007004000, 0x4000, 0, 0x4000, 5, 5, 1, 0)
    return struct.pack('<8I', 0xfeedfacf, 0x0100000c, 2, filetype, 1, len(seg) + len(sect), 0, 0) + seg + sect + b'\0' * 128 + tail


def signed(identifier, platform):
    """A program whose ad hoc signature says IDENTIFIER, and PLATFORM: Apple's own have one."""
    directory = bytearray(44) + identifier + b'\0'
    struct.pack_into('>II', directory, 0, guard.CS_DIRECTORY, len(directory))
    struct.pack_into('>I', directory, 20, 44)
    directory[38] = platform
    blob = struct.pack('>5I', 0xfade0cc0, 20 + len(directory), 1, 0, 20) + directory
    return struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 2, 1, 16, 0, 0) + struct.pack('<4I', 0x1d, 16, 48, len(blob)) + blob


def installer_image(sums, kernel_plain=b'kernel', dtb=b'dtb', cmdline=None, **more):
    """installer.img as build-environment packs it, with the files MORE."""
    version = (REPO / 'VERSION').read_text().strip()
    meta = json.dumps(dict(
        version=version,
        url=f'{prebuilt.DEFAULT_RELEASE_BASE}/v{version}/installer.img',
        kernel_sha256=hashlib.sha256(kernel_plain).hexdigest(),
        dtb_sha256=hashlib.sha256(dtb).hexdigest(),
        kernel_release='7.4.0-piano',
    )).encode()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / 'root'
        defaults = {
            'init': b'#!/bin/sh\n',
            'opt/piano/prebuilt.sha256': Path(sums).read_bytes(),
            'etc/piano-installer.json': meta,
        }
        for name, data in {**defaults, **more}.items():
            if data is None:
                continue
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_bytes(data)
        ENVIRONMENT['newc'](root, Path(tmp) / 'cpio')
        initramfs = lzma.compress((Path(tmp) / 'cpio').read_bytes(), check=lzma.CHECK_CRC32)
    initrd_sha = hashlib.sha256(initramfs).hexdigest()
    boot_cmd = f'piano.installer=1 piano.initrd_sha256={initrd_sha}'.encode() if cmdline is None else cmdline
    return HOOK['write_v2_boot'](gzip.compress(kernel_plain, mtime=0), initramfs, dtb, boot_cmd, 0, ENVIRONMENT['ADDRESSES'])


LLVM = Path(os.environ.get('LLVM', '/opt/homebrew/opt/llvm/bin'))
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', '/nonexistent'))


class Built:
    """What a build leaves, made up: its owner's paths and the vendor's images are in it."""

    def __init__(self, root):
        self.root = root
        self.write('kernel/K.macho', macho(tail=HOME + b'xnu/osfmk/kern/debug.c\0'))
        self.write('kernel/kernel.build-record.json', json.dumps({'path': HOME.decode() + 'kernel'}).encode())
        self.units = {}
        for group in BOARD['GROUPS'].values():
            for row in group.get('firmware', []):
                self.units.setdefault((row['module'], row['unit'] + '.o'), []).append(row)
            for name in group['modules']:
                if name in BOARD['MODULES']:
                    units = [unit for module, unit in self.units if module == name]
                    names = [name + '.o', *units]
                    self.write(f'kexts/{name}/objects.json', json.dumps([f'{HOME.decode()}out/{name}/{o}' for o in names]).encode())
                    self.write(f'kexts/{name}/{name}.o', macho(1, tail=name.encode()))
                    self.write(f'kexts/{name}/gen/left.c', HOME)
                    for unit in units:
                        self.write(f'kexts/{name}/{unit}', macho(1, tail=b'V' * 9000))
        (root / 'live').mkdir()
        package = test_release_files.package(root / 'live' / maint.userland_seed.PACKAGE)
        self.write('live/' + maint.userland_seed.APPLY, f'PACKAGE={maint.userland_seed.digest(package.read_bytes())}\n'.encode())
        self.write(f'{BUNDLE}/Contents/Info.plist', b'<plist/>\n')
        self.write(f'{BUNDLE}/Contents/MacOS/NativeAdrenoMetal', signed(b'NativeAdrenoMetal', 0))
        self.write('selector.bin', b'selector')
        self.write('kernel.adt', test_board_files.release_tree())
        self.sources, self.stock = firmware.checkouts(root / 'sources'), firmware.stock(root / 'stock')
        modules = firmware.modules()
        sprites = picker.sprite_arrays(picker.PUBLIC.read_text())
        modules['UniXNU'] += b'picker: bundled sprites\0' + b''.join(part for tile in sprites.values() for part in tile.values())
        self.write('uefi.img', v4(firmware.firmware(recipe.compile_encoder(root), modules)))

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def pack(self, dist, *steps):
        r = self.root
        arguments = {'dist': dist, 'kernel': r / 'kernel/K.macho', 'kexts': r / 'kexts', 'selector': r / 'selector.bin', 'uefi': r / 'uefi.img',
                     'adt': r / 'kernel.adt', 'live': r / 'live', 'metal': r / BUNDLE, 'uefi-sources': r / 'sources', 'stock-firmware': r / 'stock', 'inputs': r, 'work': r / 'work'}
        argv = ['pack-maint-release.py', *steps, *(str(part) for key, value in arguments.items() for part in ('--' + key, value))]

        def run(command, **options):
            if str(command[1]).endswith('build-environment'):
                (r / 'work').mkdir(exist_ok=True)
                logo = 'tooling/installer/boot-logo.pblg'
                image = installer_image(command[-1], **{guard.SOURCES + logo: (REPO / logo).read_bytes()})
                return (r / 'work/installer.img').write_bytes(image)
            return real(command, **options)
        real = subprocess.run
        with mock.patch.object(maint, 'pinned_bundle', return_value=r / BUNDLE), mock.patch.object(maint.sys, 'argv', argv), mock.patch.object(maint, 'subprocess', types.SimpleNamespace(
                run=run, check_output=subprocess.check_output)), firmware.pinned(), contextlib.redirect_stdout(io.StringIO()):
            maint.main()


class Release(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.base = Path(folder.name).resolve()
        cls.built = Built(cls.base / 'built')
        cls.built.pack(cls.base / 'dist')

    def setUp(self):
        folder = tempfile.TemporaryDirectory(dir=self.base)
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.dist = self.root / 'dist'
        shutil.copytree(self.base / 'dist', self.dist)

    def members(self, role):
        return prebuilt.read_archive(self.dist / prebuilt.ARCHIVE_NAMES[role])

    def reseal(self):
        """The digests, and the environment made for them, of changed archives: only the change itself can be refused."""
        (self.dist / prebuilt.INSTALLER_NAME).unlink(missing_ok=True)
        sums = prebuilt.seal(self.dist, '0' * 40)
        (self.dist / prebuilt.INSTALLER_NAME).write_bytes(installer_image(sums))
        prebuilt.write_sums(self.dist)

    def inject(self, role, name, data):
        archive, before, after = self.dist / prebuilt.ARCHIVE_NAMES[role], self.root / 'before.tar', self.root / 'after.tar'
        prebuilt._zstd('-d', '-f', archive, '-o', before)
        with tarfile.open(before) as source, tarfile.open(after, 'w') as target:
            for member in source.getmembers():
                if member.name != name:
                    target.addfile(member, source.extractfile(member))
            info = tarfile.TarInfo(name)
            info.size = len(data)
            target.addfile(info, io.BytesIO(data))
        prebuilt._zstd('-1', '-f', after, '-o', archive)
        self.reseal()

    def test_the_files_of_a_release(self):
        self.assertEqual({path.name for path in self.dist.iterdir()},
                         {*prebuilt.ARCHIVE_NAMES.values(), prebuilt.MANIFEST_NAME, prebuilt.SUMS_NAME, prebuilt.INSTALLER_NAME,
                          'install.sh', 'install.cmd'})
        self.assertEqual((self.dist / 'install.sh').stat().st_mode & 0o777, 0o755)
        self.assertEqual((self.dist / 'install.cmd').stat().st_mode & 0o777, 0o644)
        kexts = self.members('kexts')
        self.assertEqual(sum(name.endswith('/objects.json') for name in kexts), 34)
        self.assertEqual(set(self.members('setup')), {'setup/' + name for name in (*maint.release_files.NAMES, *maint.release_files.RECIPE)})
        prebuilt.verify_clean_prebuilt(self.dist)

    def test_what_is_its_builders_or_the_vendors_stays_behind(self):
        kernel, kexts = self.members('kernel'), self.members('kexts')
        original = (self.base / 'built/kernel/K.macho').read_bytes()
        self.assertEqual(len(kernel[prebuilt.KERNEL]), len(original))
        self.assertIn(b'/build', kernel[prebuilt.KERNEL])
        for data in (*kernel.values(), *kexts.values()):
            self.assertNotIn(b'builder', data)
        self.assertFalse([name for name in kexts if '/gen/' in name])
        symbols = {}
        for module, unit in self.built.units:
            data = kexts[f'native-kexts/{module}/{unit}']
            self.assertNotIn(b'V' * 64, data)
            symbols[unit] = data
        self.assertTrue(symbols)

    @unittest.skipUnless(shutil.which('dtc') and (LLVM / 'clang').is_file() and (RESEARCH / 'UniXNU/scripts').is_dir(),
                         'needs dtc, LLVM and UNIXNU_RESEARCH')
    def test_the_selector_and_the_device_tree_come_from_this_checkout(self):
        files, folder = maint.release_files, self.base / 'built'
        with mock.patch.dict(maint.os.environ, PIANO_HW_SERIAL='0badf00d'):   # its builder's own tablet
            tree = maint.device_tree(self.root)
        directory = files.stage(self.root / 'out', maint.selector(self.root / 'selector'), folder / 'uefi.img', tree, folder / 'live')
        self.assertEqual(files.problems(directory), [])
        self.assertNotIn(b'0badf00d', tree.read_bytes())
        self.assertGreater((directory / 'selector.bin').stat().st_size, 1000)

    def test_a_calibrated_touch_driver_is_refused(self):
        kexts = self.root / 'kexts'
        shutil.copytree(self.base / 'built/kexts', kexts)
        header = kexts / 'PianoTouch/gen/PianoTouchCalibration.h'
        header.write_text('constexpr bool kUnitCalibrationPresent = true;\n')
        with self.assertRaisesRegex(ValueError, 'one tablet\'s calibration'):
            maint.products(self.root / 'out', self.base / 'built/kernel/K.macho', self.base / 'built/kernel/kernel.build-record.json', kexts)

    def test_the_same_build_makes_the_same_archives(self):
        self.built.pack(self.root / 'again')
        for name in prebuilt.ARCHIVE_NAMES.values():
            self.assertEqual((self.root / 'again' / name).read_bytes(), (self.dist / name).read_bytes(), name)

    def test_the_parts_can_be_packed_on_two_computers(self):
        parts = self.root / 'parts'
        self.built.pack(parts, 'products')
        self.assertEqual({path.name for path in parts.iterdir()}, {prebuilt.ARCHIVE_NAMES[role] for role in ('kernel', 'kexts')})
        self.built.pack(parts, 'setup', 'installer', 'check')
        self.assertEqual((parts / prebuilt.SUMS_NAME).read_text().count('\n'), 6)

    def test_the_gate_refuses_what_must_stay_local(self):
        unit = next(f'native-kexts/{module}/{name}' for module, name in self.built.units if module == 'PianoTouch')
        cases = [
            ('kernel', 'kernel/kernelcollection.bin', b'KC'), ('kernel', 'kernel/kernelcache.release.mac17j', b'APPLE'),
            ('kernel', 'MacOSX27.3.sdk/SDKSettings.json', b'{}'), ('kernel', 'Kernel_Debug_Kit.dmg', b'DMG'),
            ('kernel', prebuilt.KERNEL, macho(section=b'__llvm_prf_data')), ('kernel', prebuilt.KERNEL, macho(12)),
            ('kernel', prebuilt.KERNEL, macho(tail=HOME)),
            ('kexts', 'native-kexts/include/IOMobileFramebufferABI.h', b'APPLE'), ('kexts', unit, b'V' * 245760),
            ('kexts', 'native-kexts/Unlisted/objects.json', b'[]'), ('kexts', 'native-kexts/PianoTorch/objects.json', b'["/build/PianoTorch.o"]'),
            ('userland', 'userland/wifi/amss20.bin', b'VENDOR'), ('userland', 'userland/firmware/gen80000_zap.mbn', b'VENDOR'),
            ('userland', '../escape', b'BAD'), ('userland', f'userland/{BUNDLE}/leak', b'\xcf\xfa' + HOME + b'secret\0'),
            ('userland', f'userland/{BUNDLE}/ls', signed(b'com.apple.ls', 1)),
            ('userland', f'userland/{BUNDLE}/note', b'mail someone' + b'@' + b'mail.example.dev\n'),
            ('setup', 'setup/identity.toml', b'x'), ('setup', 'setup/uefi.img', v4(b'/boot_images/boot/QcomPkg/Drivers')),
            ('setup', 'setup/' + maint.userland_seed.APPLY, b'PACKAGE=0\n'),
        ]
        for role, name, data in cases:
            with self.subTest(name=name, start=data[:20]):
                shutil.rmtree(self.dist)
                shutil.copytree(self.base / 'dist', self.dist)
                self.inject(role, name, data)
                with self.assertRaisesRegex(ValueError, 'compliance gate failed'):
                    prebuilt.verify_clean_prebuilt(self.dist)

    def test_this_repositorys_own_signature_and_the_kernels_empty_sections_pass(self):
        self.inject('kernel', prebuilt.KERNEL, macho(section=b'__llvm_prf_data', size=0))
        self.inject('userland', f'userland/{BUNDLE}/helper', signed(b'com.example.helper', 0))
        prebuilt.verify_clean_prebuilt(self.dist)

    def test_an_environment_for_other_archives_or_with_firmware_is_refused(self):
        sums = self.dist / prebuilt.SUMS_NAME
        own = '\n'.join(sums.read_text().splitlines()[:-1]) + '\n'
        (self.root / 'own').write_text(own)
        (self.root / 'other').write_text(own.replace('  piano', '  other'))
        version = (REPO / 'VERSION').read_text().strip()
        stale_meta = lambda **overrides: json.dumps({
            'version': version,
            'url': f'{prebuilt.DEFAULT_RELEASE_BASE}/v{version}/installer.img',
            'kernel_sha256': hashlib.sha256(b'kernel').hexdigest(),
            'dtb_sha256': hashlib.sha256(b'dtb').hexdigest(),
            'kernel_release': '7.4.0-piano',
            **overrides,
        }).encode()
        for image, wrong in ((installer_image(self.root / 'other'), 'other archives'), (b'ANDROID!', 'not an installation environment'),
                             (installer_image(self.root / 'own', **{'usr/lib/firmware/a/wifi.bin': b'V'}), 'firmware'),
                             (installer_image(self.root / 'own', **{'opt/piano/src/tooling/a.py': HOME}), 'home path'),
                             (installer_image(self.root / 'own', **{'opt/piano/src/tooling/a.py': b'10.' + b'1.2.3'}), 'LAN address'),
                             (installer_image(self.root / 'own', **{'etc/piano-installer.json': stale_meta(version='1.0.0')}), 'version drift'),
                             (installer_image(self.root / 'own', **{'etc/piano-installer.json': stale_meta(url='https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.0.0/installer.img')}), 'url does not name'),
                             (installer_image(self.root / 'own', **{'etc/piano-installer.json': stale_meta(kernel_sha256='0' * 64)}), 'kernel_sha256 differs'),
                             (installer_image(self.root / 'own', **{'etc/piano-installer.json': stale_meta(dtb_sha256='0' * 64)}), 'dtb_sha256 differs'),
                             (installer_image(self.root / 'own', cmdline=b'piano.installer=1 piano.initrd_sha256=' + b'0' * 64), 'piano.initrd_sha256 differs')):
            (self.dist / prebuilt.INSTALLER_NAME).write_bytes(image)
            prebuilt.write_sums(self.dist)
            with self.subTest(wrong), self.assertRaisesRegex(ValueError, wrong):
                prebuilt.verify_clean_prebuilt(self.dist)

    def test_what_this_repository_publishes_is_no_secret_of_the_environment(self):
        sums = self.dist / prebuilt.SUMS_NAME
        sums.write_text('\n'.join(sums.read_text().splitlines()[:-1]) + '\n')
        note = b'private/' + b'host-checks/1'   # a citation, as the scan of the whole repository lets it be
        for name, passes in (('opt/piano/src/package/A/UPSTREAM', True), ('opt/piano/note', False)):
            (self.dist / prebuilt.INSTALLER_NAME).write_bytes(installer_image(sums, **{name: note}))
            found = maint.guard.Guard().installer(self.dist / prebuilt.INSTALLER_NAME, sums)
            self.assertEqual(not found, passes, found)

    def test_a_file_that_changed_after_the_release_is_refused(self):
        archive = self.dist / prebuilt.ARCHIVE_NAMES['kernel']
        archive.write_bytes(archive.read_bytes() + b'\0')
        with self.assertRaisesRegex(ValueError, 'SHA-256 mismatch'):
            prebuilt.verify_clean_prebuilt(self.dist)

    def test_the_tablet_takes_the_archives(self):
        try:
            import assembly
        except ImportError as error:
            self.skipTest(str(error))
        folder = self.root / 'programs'
        folder.mkdir()
        recipe.compile_encoder(folder)
        fetched = []

        def get(url, path, progress, digest):
            base, _, name = next(url.partition(recipe.base(source) + '/') for source in firmware.VENDOR if recipe.base(source) in url)
            fetched.append(url)
            data = next(files[name] for files in firmware.VENDOR.values() if name in files)
            self.assertEqual(maint.userland_seed.digest(data), digest)
            path.write_bytes(data)
        release = types.SimpleNamespace(status=lambda *_: None, programs=folder, published=None, progress=None, out=self.root)
        work = self.root / 'work'
        release.shell = None
        with mock.patch.object(assembly.transfer, 'get', get), \
                mock.patch.object(assembly.stock_firmware, 'stock', lambda shell: contextlib.nullcontext()), \
                mock.patch.object(assembly.stock_firmware, 'find', lambda reader, name: firmware.TOUCH[name]):   # this tablet's own
            output = assembly.unpacked(release, self.dist, work)
            assembly.unpacked(release, self.dist, work)   # the second time from the cache
        self.assertEqual(len(fetched), 3)
        image = (output / 'setup/uefi.img').read_bytes()
        self.assertEqual(image, (self.base / 'built/uefi.img').read_bytes())
        self.assertEqual(picker.verify_firmware(image)['sprites'], 'bundled-v4')
        self.assertEqual((output / prebuilt.KERNEL).read_bytes(), self.members('kernel')[prebuilt.KERNEL])
        self.assertEqual(json.loads((output / 'native-kexts/PianoTorch/objects.json').read_text()), ['PianoTorch.o'])
        self.assertEqual(assembly.device_tree.blank((output / 'setup/kernel.adt').read_bytes()), (output / 'setup/kernel.adt').read_bytes())


if __name__ == '__main__':
    unittest.main()
