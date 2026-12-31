#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The files of a release only an installation needs, the programs of a new Data volume, and the settings of its account."""
import io
import json
from pathlib import Path
import plistlib
import stat
import struct
import sys
import tarfile
import tempfile
import tomllib
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE)]
import account_recipe  # noqa: E402
import device_tree  # noqa: E402
import identity  # noqa: E402
import release_files  # noqa: E402
import test_board_files  # noqa: E402
from test_boot_image import v4  # noqa: E402
import userland_seed as seed  # noqa: E402

FILES = {'install.sh': (b'#!/bin/sh\n', 0o755), 'agent': (b'agent', 0o755), 'agent.plist': (b'<plist/>', 0o644), 'off': (b'off', 0o755)}
ROWS = [('agent', 'file', '1', '0755', 'root', 'admin', 'agent', '/usr/local/bin/agent'),
        ('agent', 'plist', '1', '0644', 'root', 'wheel', 'agent.plist', '/Library/LaunchDaemons/agent.plist'),
        ('agent', 'link', '1', '0755', 'root', 'wheel', 'agent', '/usr/local/bin/link'),
        ('other', 'file', '0', '0755', 'root', 'wheel', 'off', '/usr/local/bin/off')]


def package(path, damage=False, top='userland/'):
    manifest = '# unit kind\n' + ''.join('\t'.join([*row[:6], seed.digest(FILES[row[6]][0]), *row[6:], 'label']) + '\n' for row in ROWS)
    files = {**FILES, 'manifest.tsv': (manifest.encode(), 0o644)}
    sums = ''.join(f'{seed.digest(data)}  {name}\n' for name, (data, _) in sorted(files.items()))
    if damage:
        files['agent'] = (b'other', 0o755)
    with tarfile.open(path, 'w') as tar:
        for name, (data, mode) in {**files, seed.SUMS: (sums.encode(), 0o644)}.items():
            entry = tarfile.TarInfo(top + name)
            entry.size, entry.mode = len(data), mode
            tar.addfile(entry, io.BytesIO(data))
    return path


class Scratch(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)


class Programs(Scratch):
    def test_a_new_data_volume_has_them_in_place(self):
        for top in ('userland/', './'):
            with self.subTest(top):
                files = seed.read(package(self.folder / 'package.tar', top=top))
                overlay = self.folder / f'overlay-{len(top)}.tar'
                with tarfile.open(overlay, 'w') as tar:
                    tar.addfile(tarfile.TarInfo('private/var/db/first'), io.BytesIO(b''))
                seed.add(overlay, files)
                with tarfile.open(overlay) as tar:
                    link = tar.getmember('usr/local/bin/link')
                    entries = {m.name: (m.mode, m.uid, m.gid, tar.extractfile(m).read()) for m in tar if m.isfile()}
                self.assertIn('private/var/db/first', entries)
                self.assertEqual(entries['usr/local/bin/agent'], (0o755, 0, 80, b'agent'))
                self.assertEqual(entries['Library/LaunchDaemons/agent.plist'], (0o644, 0, 0, b'<plist/>'))
                self.assertEqual(entries[f'{seed.STAGE}/install.sh'][0], 0o755)
                self.assertNotIn('usr/local/bin/off', entries)
                self.assertTrue(link.issym())
                self.assertEqual((link.linkname, link.mode, link.uid, link.gid), ('agent', 0o755, 0, 0))
                job = plistlib.loads(entries[seed.BOOTSTRAP][3])
                self.assertEqual(job['ProgramArguments'][2], f'sh /{seed.STAGE}/install.sh --boot')

    def test_a_damaged_package_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'differs from its SHA256SUMS'):
            seed.read(package(self.folder / 'package.tar', damage=True))

    def test_first_boot_preseeds_gpu_iconcache_fingerprint_and_launchd_disables(self):
        extra_files = {
            **FILES,
            'metal': (b'metal-bin', 0o755),
            'direct': (b'direct-dylib', 0o755),
            'disabled': (b'com.apple.AppSSODaemon # boot stall\ncom.apple.fairplayd FairPlayIOKit\ngui/com.apple.ap.adprivacyd\n', 0o644),
        }
        extra_rows = [
            *ROWS,
            ('gpu', 'file', '1', '0755', 'root', 'wheel', 'metal', '/Library/GPUBundles/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal'),
            ('gpu', 'file', '1', '0755', 'root', 'wheel', 'direct', '/Library/GPUBundles/NativeAdrenoMetal6.bundle/Contents/MacOS/libpiano_a830_direct.dylib'),
            ('jobs', 'file', '1', '0644', 'root', 'wheel', 'disabled', '/usr/local/libexec/piano-disabled-jobs'),
        ]
        manifest = '# unit kind\n' + ''.join('\t'.join([*r[:6], seed.digest(extra_files[r[6]][0]), *r[6:], 'label']) + '\n' for r in extra_rows)
        files = {**extra_files, 'manifest.tsv': (manifest.encode(), 0o644)}
        sums = ''.join(f'{seed.digest(d)}  {n}\n' for n, (d, _) in sorted(files.items()))
        pkg = self.folder / 'first-boot.tar'
        with tarfile.open(pkg, 'w') as tar:
            for name, (data, mode) in {**files, seed.SUMS: (sums.encode(), 0o644)}.items():
                entry = tarfile.TarInfo('userland/' + name)
                entry.size, entry.mode = len(data), mode
                tar.addfile(entry, io.BytesIO(data))
        overlay = self.folder / 'overlay.tar'
        with tarfile.open(overlay, 'w'):
            pass
        seed.add(overlay, seed.read(pkg))
        with tarfile.open(overlay) as tar:
            entries = {m.name: tar.extractfile(m).read() for m in tar}
        expected_rows = sorted([
            f'NativeAdrenoMetal:{seed.digest(b"metal-bin")}',
            f'libpiano_a830_direct.dylib:{seed.digest(b"direct-dylib")}',
        ])
        self.assertEqual(entries['private/var/db/piano-userland/iconcache-sync/driver.sha256'].decode(),
                         seed.digest(('\n'.join(expected_rows) + '\n').encode()) + '\n')
        self.assertEqual(plistlib.loads(entries['private/var/db/com.apple.xpc.launchd/disabled.plist']),
                         {'com.apple.AppSSODaemon': True})

    def test_first_boot_preseeds_camera_system_extension(self):
        def fake_macho(ident, payload, team=''):
            ident_b = ident.encode('ascii') + b'\0'
            team_b = (team.encode('ascii') + b'\0') if team else b''
            hdr = 88
            team_off = hdr + len(ident_b) if team else 0
            hashes_off = hdr + len(ident_b) + len(team_b)
            code = payload.ljust(64, b'\0')
            cd = struct.pack('>9I4B4I4Q', 0xfade0c02, hashes_off + 32, 0x20400, 0, hashes_off, hdr, 0, 1, len(code),
                             32, 2, 0, 12, 0, 0, team_off, 0, 0, 0, 0, 0) + ident_b + team_b + seed.hashlib.sha256(code).digest()
            sb = struct.pack('>3I2I', 0xfade0cc0, 20 + len(cd), 1, 0, 20) + cd
            return (struct.pack('<7I4x', 0xfeedfacf, 16777228, 0, 2, 1, 16, 0)
                    + struct.pack('<4I', 0x1d, 16, 48 + len(code), len(sb)) + code + sb,
                    seed.hashlib.sha256(cd).digest()[:20].hex())

        host_bin, host_cdhash = fake_macho('com.unixnu.PianoCamera', b'host-adhoc')
        ext_bin, ext_cdhash = fake_macho('com.unixnu.PianoCamera.Extension', b'ext-adhoc')
        ext_info = plistlib.dumps({
            'CFBundleExecutable': 'com.unixnu.PianoCamera.Extension',
            'CFBundleShortVersionString': '1.1',
            'CFBundleVersion': '2',
            'CMIOExtension': {'CMIOExtensionMachServiceName': 'com.unixnu.PianoCamera.Extension.service'},
        })
        cam_files = {
            **FILES,
            'cam-host': (host_bin, 0o755),
            'cam-ext': (ext_bin, 0o755),
            'cam-info': (ext_info, 0o644),
        }
        origin = '/Applications/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension'
        cam_rows = [
            *ROWS,
            ('piano-camera-apps', 'file', '1', '0755', 'root', 'wheel', 'cam-host',
             '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera'),
            ('piano-camera-apps', 'file', '1', '0755', 'root', 'wheel', 'cam-ext',
             origin + '/Contents/MacOS/com.unixnu.PianoCamera.Extension'),
            ('piano-camera-apps', 'file', '1', '0644', 'root', 'wheel', 'cam-info',
             origin + '/Contents/Info.plist'),
        ]
        manifest = '# unit kind\n' + ''.join(
            '\t'.join([*r[:6], seed.digest(cam_files[r[6]][0]), *r[6:], 'label']) + '\n' for r in cam_rows
        )
        files = {**cam_files, 'manifest.tsv': (manifest.encode(), 0o644)}
        sums = ''.join(f'{seed.digest(d)}  {n}\n' for n, (d, _) in sorted(files.items()))
        pkg = self.folder / 'camera-seed.tar'
        with tarfile.open(pkg, 'w') as tar:
            for name, (data, mode) in {**files, seed.SUMS: (sums.encode(), 0o644)}.items():
                entry = tarfile.TarInfo('userland/' + name)
                entry.size, entry.mode = len(data), mode
                tar.addfile(entry, io.BytesIO(data))
        overlay = self.folder / 'camera-overlay.tar'
        with tarfile.open(overlay, 'w'):
            pass
        seed.add(overlay, seed.read(pkg))
        with tarfile.open(overlay) as tar:
            members = {m.name: m for m in tar}
            payloads = {m.name: tar.extractfile(m).read() for m in tar if m.isfile()}
        self.assertEqual(members['Library/SystemExtensions/.staging'].mode, 0o700)
        db = plistlib.loads(payloads['Library/SystemExtensions/db.plist'])
        self.assertEqual(db['version'], 1)
        self.assertFalse(db['developerMode'])
        ext = db['extensions'][0]
        self.assertEqual(ext['state'], 'activated_enabled')
        self.assertEqual([ext['teamID'], ext['references'][0]['teamID']], ['!none', '!none'])   # sysextd's word; '' hides it from Piano Camera
        self.assertEqual(ext['stagedCdhash'], ext_cdhash)
        self.assertNotEqual(ext_cdhash, host_cdhash)
        staged_exec = f"Library/SystemExtensions/{ext['uniqueID']}/com.unixnu.PianoCamera.Extension.systemextension/Contents/MacOS/com.unixnu.PianoCamera.Extension"
        self.assertEqual(payloads[staged_exec], ext_bin)
        self.assertEqual(members[staged_exec].mode, 0o755)


class ReleaseFiles(Scratch):
    def stage(self, **changes):
        live = self.folder / 'live'
        live.mkdir(exist_ok=True)
        packed = package(live / seed.PACKAGE, **changes.get('package', {}))
        (live / seed.APPLY).write_text(changes.get('apply', f'PACKAGE={seed.digest(packed.read_bytes())}\n'))
        adt = device_tree.personalise(test_board_files.release_tree(), self.values, 'AB12', test_board_files.BOOT)
        for name, data in (('selector', b'selector'), ('uefi', changes.get('uefi', v4(b'UEFI'))), ('adt', changes.get('adt', adt))):
            (self.folder / name).write_bytes(data)
        return release_files.stage(self.folder / 'out', *(self.folder / name for name in ('selector', 'uefi', 'adt')), live)

    def setUp(self):
        super().setUp()
        self.values = identity.load(identity.generate())

    def test_no_tablets_values_are_in_a_release(self):
        directory = self.stage()
        self.assertEqual(sorted(p.name for p in directory.iterdir()), sorted((*release_files.NAMES, release_files.UEFI)))
        tree = (directory / 'kernel.adt').read_bytes()
        for value in (*self.values.values(), 'ab12', *test_board_files.BOOT.values()):
            self.assertNotIn(value.encode(), tree)
        self.assertNotIn(bytes.fromhex(self.values['unique-chip-id'].removeprefix('0x').rjust(16, '0')), tree)
        # And an installation can put a tablet's own back.
        device_tree.personalise(tree, self.values, 'AB12', test_board_files.BOOT)

    def test_files_an_installation_could_not_use_are_refused(self):
        for wrong, changes in {'carries a ramdisk': dict(uefi=v4(b'UEFI', b'ramdisk')), 'uefi.img: ': dict(uefi=b'uefi'),
                               'is not for this': dict(apply='PACKAGE=0\n'), 'differs from its': dict(package=dict(damage=True)),
                               'no TrustCache slot': dict(adt=test_board_files.release_tree(slots=['PackedRAMDisk'])),
                               'has a GpuAddon': dict(adt=test_board_files.release_tree(slots=[*device_tree.SLOTS, 'GpuAddon']))}.items():
            with self.subTest(wrong), self.assertRaisesRegex(ValueError, wrong):
                self.stage(**changes)
        self.assertEqual(release_files.problems(self.folder / 'none')[0], 'missing selector.bin')

    def test_the_tablet_makes_the_uefi_from_its_recipe(self):
        """uefi() asks for the published files at their pinned places, and the image stays for the next time."""
        directory, asked = self.stage(), []
        (directory / release_files.UEFI).unlink()
        (directory / release_files.RECIPE[0]).write_text(json.dumps(dict(
            sources={'vendor': 'https://example.invalid/at'}, files=[dict(source='vendor', path='a/b.efi', sha256='00', bytes=3)])))
        (directory / release_files.RECIPE[1]).write_bytes(b'own')
        with mock.patch.object(release_files.uefi_recipe, 'rebuild', lambda recipe, own, files, encoder: v4(own + files[0])):
            for _ in range(2):
                made = release_files.uefi(directory, 'encoder', lambda rows: asked.extend(rows) or [b'abc'])
        self.assertEqual(made.read_bytes(), v4(b'ownabc'))
        self.assertEqual(asked, [('https://example.invalid/at/a/b.efi', '00', 3)])


class Account(Scratch):
    def test_what_was_typed_is_what_the_seed_reads(self):
        for password in ('piano', 'a"b\\c\'d', '密码 #1', '\t{}$('):
            settings = tomllib.loads(account_recipe.recipe('ja_JP', 'mika', password))['settings']
            self.assertEqual((settings['user'], settings['password']), ('mika', password))
            self.assertEqual((settings['language'], settings['locale'], settings['time_zone']), account_recipe.REGIONS['ja_JP'])

    def test_the_recipe_is_private(self):
        path = self.folder / 'recipe'
        account_recipe.save_private(path, account_recipe.recipe('en_US'))
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        with self.assertRaises(FileExistsError):
            account_recipe.save_private(path, '')


if __name__ == '__main__':
    unittest.main()
