#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The updater on folders and files: signature, choice of pieces, rollback set, and a power cut at every write."""
import json
import shutil
import tarfile
import tempfile
import tomllib
import unittest
from pathlib import Path

from fixture import (BOOT_A, FILES, MENU, Power, PowerCut, content, keypair, make_package, make_volumes, package, pad1_disk, starts)
import updater


class Local(updater.Server):
    """The server's folder, read directly."""
    fetched = []

    def open(self, url):
        path = Path(url)
        if path.parent.name == 'blobs':
            self.fetched.append(path.name)
        return open(path, 'rb')


class Case(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.key, self.public = keypair(self.root)
        self.store = self.root / 'store'
        self.esp, self.shared, self.boot = make_volumes(self.root / 'pad')
        self.tablet = updater.Tablet(self.esp, self.shared, self.boot, pad1_disk.ESP)
        self.said = []
        Local.fetched = []
        self.source_of, updater.source_of = updater.source_of, lambda p: Local(str(p)) if Path(p).is_dir() else updater.Archive(p)

    def tearDown(self):
        updater.source_of = self.source_of
        self.tmp.cleanup()

    def install(self, **kw):
        return updater.install(self.tablet, kw.pop('place', self.store / 'pad1'), self.public, unit='pad1', say=self.said.append, **kw)

    def desktop(self, version):
        """macOS reached the desktop on VERSION."""
        (self.shared / 'piano-update/healthy').write_text(f'{version} stage-{version}\n')

    def snapshot(self):
        return {p.relative_to(self.root / 'pad').as_posix(): p.read_bytes() for p in (self.root / 'pad').rglob('*') if p.is_file()}


class Install(Case):
    def test_update_and_back(self):
        make_package(self.store, 'B', self.key, boot='2')
        self.assertTrue(self.install())
        self.assertEqual(starts(self.esp, self.boot), ('B', 'A'))
        self.assertEqual(self.boot.read_bytes()[:BOOT_A], content('2', 'boot_a', BOOT_A))
        for name in FILES:
            self.assertEqual((self.esp / name).read_bytes(), content('B', name))
        home = self.shared / 'piano-update'
        self.assertEqual((home / 'B/userland-update.tar').read_bytes(), content('B', 'userland'))
        state = json.loads((home / 'state.json').read_text())
        self.assertEqual((state['default']['stage'], state['rollback']['stage']), ('stage-B', 'stage-A'))
        rollback = Menu(self.esp).entry('macos-rollback')
        self.assertIn('piano-version=mac-', rollback['args'])
        self.assertIn('data-persist=2', rollback['args'])

        self.desktop('B')
        self.assertTrue(updater.previous(self.tablet, say=self.said.append))
        self.assertEqual(starts(self.esp, self.boot), ('A', 'B'))
        self.assertEqual(self.boot.read_bytes()[:BOOT_A], content('1', 'boot_a', BOOT_A))
        for name in FILES:
            self.assertEqual((self.esp / name).read_bytes(), content('A', name))

    def test_what_is_not_ours_stays(self):
        make_package(self.store, 'B', self.key)
        old = updater.Menu(MENU)
        self.install()
        new = Menu(self.esp)
        self.assertEqual(new.head, old.head)
        blocks = dict((e['id'], b) for e, b in new.entries)
        for entry, block in old.entries:
            if entry['type'] != 'xnu' and entry['id'] != 'tools':
                self.assertEqual(blocks[entry['id']], block)
        self.assertIsNotNone(old.entry('tools'))
        self.assertNotIn('tools', blocks)   # the start menu has no Tools page any more

    def test_a_version_that_never_reached_the_desktop_is_no_rollback(self):
        make_package(self.store, 'B', self.key)
        self.install()
        make_package(self.store, 'C', self.key)     # B failed, the guard went back to A, and C arrives
        self.install()
        self.assertEqual(starts(self.esp), ('C', 'A'))
        self.assertFalse((self.esp / 'EFI/UniXNU/Payloads/v-B').exists())

    def test_three_versions_keep_two(self):
        for version in 'BC':
            make_package(self.store, version, self.key)
            self.install()
            self.desktop(version)
        self.assertEqual(starts(self.esp), ('C', 'B'))
        self.assertEqual(sorted(p.name for p in (self.esp / 'EFI/UniXNU/Payloads').iterdir()), ['maint', 'ubuntu', 'v-B', 'v-C'])
        self.assertEqual([p.name for p in (self.shared / 'piano-update').iterdir() if p.is_dir()], ['C'])

    def test_a_failed_version_leaves_no_rollback_entry_after_going_back(self):
        make_package(self.store, 'B', self.key)
        self.install()
        updater.previous(self.tablet, say=self.said.append)
        self.assertEqual(starts(self.esp), ('A', None))

    def test_the_newest_version_again_writes_nothing(self):
        make_package(self.store, 'B', self.key)
        self.install()
        before = self.snapshot()
        self.assertFalse(self.install())
        self.assertEqual(self.snapshot(), before)

    def test_only_changed_pieces_are_fetched(self):
        manifest = make_package(self.store, 'B', self.key, boot='2', maint='2')
        self.install()
        same = manifest['files'][FILES[0]]['sha256']
        self.assertEqual(sorted(Local.fetched), sorted({p['sha256'] for p in package.pieces(manifest)} - {same}))
        Local.fetched = []
        self.desktop('B')
        old, kernel = manifest, content('C', 'kernel.macho')
        system = old['system'] | {'kernel.macho': make_package(self.store, 'C', self.key)['system']['kernel.macho']}
        new = make_package(self.store, 'C', self.key, boot='2', maint='2', system=system, files=old['files'], userland=old['userland'])
        self.install()
        fetched = {new['system']['kernel.macho']['sha256'], old['userland']['archive']['sha256'], old['userland']['apply']['sha256']}
        self.assertEqual(set(Local.fetched), fetched)
        self.assertEqual((self.esp / 'EFI/UniXNU/Payloads/v-C/kernel.macho').read_bytes(), kernel)

    def test_a_new_maintenance_system_goes_into_its_own_folder(self):
        make_package(self.store, 'B', self.key, maint='2')
        self.install()
        starts(self.esp)
        entry = Menu(self.esp).entry('maint-linux')
        self.assertRegex(entry['path'], r'^Payloads/maint-[0-9a-f]{12}/Image$')
        self.assertEqual(entry['title'], 'Maintenance Linux')
        self.assertFalse((self.esp / 'EFI/UniXNU/Payloads/maint').exists())

    def test_the_installation_environment_stays(self):
        menu = self.esp / updater.MENU
        old = Menu(self.esp).entry('maint-linux')
        entry = {'id': 'maint-linux', 'title': 'Install and update', 'type': 'linux', 'path': 'Installer/1-a/Image',
                 'initrd': 'Installer/1-a/initramfs.img', 'args': 'rdinit=/init piano.installer=1'}
        text = menu.read_text()
        blocks = updater.Menu(text).entries
        menu.write_text(text.replace(next(b for e, b in blocks if e == old), updater.entry_text(entry)))
        make_package(self.store, 'B', self.key, maint='2')
        self.install()
        self.assertEqual(Menu(self.esp).entry('maint-linux'), entry)
        self.assertFalse(list((self.esp / 'EFI/UniXNU/Payloads').glob('maint-*')))

    def test_from_a_file(self):
        make_package(self.store, 'B', self.key)
        with tarfile.open(self.root / 'piano-update-B.tar', 'w') as tar:
            tar.add(self.store / 'pad1/package.json', 'package.json')
            tar.add(self.store / 'blobs', 'blobs')
        shutil.rmtree(self.store)
        self.install(place=self.root / 'piano-update-B.tar')
        self.assertEqual(starts(self.esp), ('B', 'A'))

    def test_dry_run_writes_nothing(self):
        make_package(self.store, 'B', self.key, boot='2')
        before = self.snapshot()
        self.assertFalse(self.install(dry=True))
        self.assertEqual(self.snapshot(), before)
        self.assertIn('write boot_a: do not switch the tablet off', self.said)
        self.assertIn('make B the version that starts', self.said)
        self.assertRegex(self.said[0], r'^(A|the version installed from the Mac) -> B$')   # a photo of the screen says both


class Refusal(Case):
    def refused(self, text, **kw):
        before = self.snapshot()
        with self.assertRaisesRegex(updater.Bad, text):
            self.install(**kw)
        self.assertEqual(self.snapshot(), before)

    def test_another_key(self):
        other = self.root / 'other'
        other.mkdir()
        make_package(self.store, 'B', keypair(other)[0])
        self.refused('signature')

    def test_a_changed_manifest(self):
        make_package(self.store, 'B', self.key)
        path = self.store / 'pad1/package.json'
        path.write_bytes(path.read_bytes().replace(b'version B', b'version X'))
        self.refused('signature')

    def test_another_tablet(self):
        make_package(self.store, 'B', self.key, unit='pad2')
        self.refused('for pad2', place=self.store / 'pad2')

    def test_another_layout(self):
        make_package(self.store, 'B', self.key, esp={'first_lba': 71527424, 'blocks': 262144})
        self.refused('partition layout')

    def test_a_damaged_piece(self):
        manifest = make_package(self.store, 'B', self.key, boot='2')
        blob = self.store / 'blobs' / manifest['system']['kernel.macho']['sha256']
        blob.write_bytes(blob.read_bytes()[:-1] + b'X')
        with self.assertRaisesRegex(updater.Bad, 'damaged'):
            self.install()
        self.assertEqual(starts(self.esp, self.boot), ('A', None))
        self.assertEqual(self.boot.read_bytes()[:BOOT_A], content('1', 'boot_a', BOOT_A))

    def test_paths_outside_the_version(self):
        good = make_package(self.store, 'B', self.key)
        piece = good['files'][FILES[0]]
        for over in ({'files': {'EFI/UniXNU/../../x': piece}}, {'files': {'EFI/BOOT/BOOTAA64.EFI': piece}},
                     {'files': {'EFI/UniXNU/unixnu.toml': piece}}, {'files': {'EFI/UniXNU/Payloads/ubuntu/Image': piece}},
                     {'system': good['system'] | {'../ubuntu/Image': piece}}, {'version': '..'}, {'version': 'a/b'}):
            with self.assertRaises(updater.Bad, msg=over):
                package.check(good | over)


class PowerLoss(Case):
    """The plan leaves a system that starts at every write."""
    def cut_everywhere(self, prepare, act, before, after):
        base, n = self.root / 'pad', 0
        prepare()
        shutil.copytree(base, self.root / 'start')
        cuts = 0
        while True:
            n += 1
            shutil.rmtree(base)
            shutil.copytree(self.root / 'start', base)
            power = Power(updater, n)
            try:
                with power:
                    act()
                break
            except PowerCut as cut:
                cuts += 1
                in_boot_a = str(cut).endswith('/pad/boot_a') or power.log[-2:-1] and power.log[-2].endswith('/pad/boot_a')
                with self.subTest(cut=n, at=str(cut)):
                    self.assertIn(starts(self.esp, self.boot), (before, after))
                    whole = self.boot.read_bytes()[:BOOT_A] in [content(v, 'boot_a', BOOT_A) for v in '12']
                    self.assertTrue(whole or in_boot_a, 'boot_a is torn outside its own write')
                    if whole:
                        act()                   # and the next try goes through
                        self.assertEqual(starts(self.esp, self.boot), after)
        self.assertEqual(starts(self.esp, self.boot), after)
        return cuts

    def setUp(self):
        super().setUp()
        self.chunk, updater.CHUNK = updater.CHUNK, 130
        self.fsync, updater.os.fsync = updater.os.fsync, lambda fd: None     # Power models it; the disk's own is slow

    def tearDown(self):
        updater.CHUNK, updater.os.fsync = self.chunk, self.fsync
        super().tearDown()

    def test_install_over_the_macs_version(self):
        make_package(self.store, 'B', self.key, boot='2', maint='2')
        self.assertGreater(self.cut_everywhere(lambda: None, self.install, ('A', None), ('B', 'A')), 100)

    def test_install_over_an_update(self):
        def prepare():
            make_package(self.store, 'B', self.key)
            self.install()
            self.desktop('B')
            make_package(self.store, 'C', self.key, boot='2')
        self.assertGreater(self.cut_everywhere(prepare, self.install, ('B', 'A'), ('C', 'B')), 100)

    def test_going_back(self):
        def prepare():
            make_package(self.store, 'B', self.key, boot='2')
            self.install()

        def back():
            if Menu(self.esp).entry('macos-rollback'):
                updater.previous(self.tablet, say=self.said.append)
        self.assertGreater(self.cut_everywhere(prepare, back, ('B', 'A'), ('A', None)), 20)


class Partitions(Case):
    def test_pad1_and_a_stick_with_the_same_names(self):
        lun0 = pad1_disk.write_table(self.root / 'lun0', pad1_disk.LUN0_BLOCKS, pad1_disk.LUN0)
        table = pad1_disk.read_table(lun0)
        ufs = 'platform/soc/1d84000.ufs/host0/target0:0:'
        sysfs = pad1_disk.fake_sysfs(self.root / 'sys', {
            'sda': (ufs + '0', table), 'sde': (ufs + '4', pad1_disk.BOOT),
            'sdg': ('platform/soc/a600000.usb/usb1/1-1/host1', [('esp', 6, 100), ('boot_a', 101, 200)])})
        self.assertEqual(updater.find_partition('esp', sysfs), ('/dev/sda37', 90139648, 262144))
        self.assertEqual(updater.find_partition('boot_a', sysfs), ('/dev/sde1', 6, 24576))
        self.assertEqual(updater.find_partition('shared_data', sysfs), ('/dev/sda38', 49769472, 40370176))
        with self.assertRaises(updater.Bad):
            updater.find_partition('nothing', sysfs)


def Menu(esp):
    text = (esp / updater.MENU).read_text()
    tomllib.loads(text)
    return updater.Menu(text)


if __name__ == '__main__':
    unittest.main()
