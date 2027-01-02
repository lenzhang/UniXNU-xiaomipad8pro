# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_tablet.py.
# Changed: the cuts are at every change of the storage, on tablet_files.py's tablet.
"""The installer's four transactions on file-backed storage, with the power gone at every change of it."""
import json
import os
import shutil
import types
import unittest
from unittest import mock

import tablet_files
from tablet_files import MODULES, NEXT_SYSTEM, Case, Release, Stop, System, assembly, identity, tablet
from tooling.adt import boot_args
import disks
import layout
import menu_config

NEW = dict(version='0.3.0')
OTHER_MACOS = dict(version='0.3.0', macos='27.4 (26D1)', system=NEXT_SYSTEM,
                   records=[dict(path='/image/OS/sbin/launchd', cpu=1, subtype=2, filetype=2, hash_type=2, cdhash='33')])


class Transactions(Case):
    def check(self, t, layout, version='0.2.0', system=None):
        """The tablet is one whole installation of LAYOUT: what boots, what it boots, and nothing of a stopped run."""
        esp = t.files()
        expected = {'macos_nvram'}
        if 'windows' in layout:
            if {'windows_msr', 'windows_c'} <= set(t.parts):
                expected |= {'windows_msr', 'windows_c'} | ({'windows_winre'} & set(t.parts))
            else:
                expected.add('windows_data')
        if 'linux' in layout:
            expected.add('linux_rootfs')
        self.assertEqual(set(t.parts) - {p[1] for p in tablet.board.PROTECTED} - {'userdata', 'esp', 'macos_data', 'shared_data'},
                         expected)
        self.assertEqual(esp['EFI/UniXNU/boot-logo.bin'], (assembly.REPO / 'tooling/installer/boot-logo.pblg').read_bytes())
        menu = menu_config.parse(esp[tablet.MENU].decode())
        folder = menu_config.folder(menu['macos'])
        self.assertTrue(folder.startswith(f'EFI/UniXNU/Payloads/v-{version}-'), folder)
        for name in ('kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'scratch-data.img', 'VERSION'):
            self.assertIn(f'{folder}/{name}', esp)
        self.assertEqual(json.loads(esp[f'{folder}/VERSION'])['version'], version)
        for entry in menu.values():
            for key in ('path', 'initrd'):
                if key in entry:
                    rel = entry[key].lstrip('/') if entry[key].startswith('/') else 'EFI/UniXNU/' + entry[key]
                    self.assertIn(rel, esp)
        self.assertEqual('android' in menu, 'android' in layout)
        # The kernel is told of the volumes that are on the disk, and the disk of this ESP.
        disk = json.loads(esp[tablet.SCAN + '/disk.json'])
        root = t.system()
        self.assertEqual(disk['main']['volumes'][0]['uuid'], root)
        self.assertIn(root.encode(), esp[f'{folder}/kernel.macho.adt'])
        if system:
            self.assertEqual(root, system)
        self.assertEqual(t.boot().split()[:3], [b'hook', b'selector', b'uefi' + version.encode()])
        self.assertTrue(t.boot().endswith(t.triplet['boot_a'][-64:]))
        for name in ('init_boot_a', 'vendor_boot_a'):
            self.assertEqual(t.boot(name), t.triplet[name])
        self.assertEqual(esp[tablet.BACKUP + '/android/boot_a.img'], t.triplet['boot_a'])
        self.assertNotIn(tablet.STATE, esp)
        self.assertFalse([name for name in esp if name.endswith('.NEW') or name.startswith(tablet.SAVED)])
        self.assertIn(menu['maint-linux']['path'].removeprefix('Installer/').split('/')[0], ' '.join(esp))
        esp_update = json.loads(esp[tablet.ESP_UPDATES + '/state.json'])
        self.assertEqual(esp_update['default']['version'], folder.rsplit('/v-', 1)[1])
        self.assertIn('piano-version=' + esp_update['default']['version'], menu['macos']['args'] + esp[f'{folder}/kernel.macho.adt'].decode('latin-1'))
        self.assertFalse([name for name in esp if name.startswith(tablet.ESP_CACHE + '/')
                          and not name.startswith(tablet.ESP_CACHE + '/uefi/')])
        if 'shared_data' in t.parts:
            shared = json.loads(t.files('shared_data')['piano-update/state.json'])
            self.assertEqual(shared['default']['version'], esp_update['default']['version'])
        return esp

    def cuts(self, prepare, run, check, every=1, until=None):
        """RUN(tablet) with the power gone at each change of the storage in turn, then again to the end after being cut a second time at the
        first change it makes; CHECK(tablet) after each. UNTIL: only the first so many changes. PREPARE() makes the tablet before. Returns the
        number of changes."""
        t = prepare()
        t.changes = 0
        run(t).run()
        count = t.changes
        check(t)
        for cut in range(0, min(count, until or count), every):
            with self.subTest(cut=cut, of=count):
                t = prepare()
                t.changes = 0
                app = run(t)
                t.cut = cut
                with self.assertRaises(Stop) as stopped:
                    app.run()
                if cut < count - 1:   # the second cut, a little further on
                    t.changes = 0
                    app = run(t)
                    t.cut = 1 + cut % 5
                    try:
                        app.run()
                    except Stop:
                        pass
                run(t).run()
                try:
                    check(t)
                except AssertionError as error:
                    raise AssertionError(f'cut {cut} of {count} at {stopped.exception}: {error}') from error
        return count

    def test_the_uefi_modules_stay_on_the_tablet_for_the_next_version(self):
        """W-469: an update by a computer asked GitHub for all 175 again, and stopped where GitHub cannot be reached."""
        def kept(t):
            return {name.rsplit('/', 1)[1]: data for name, data in t.files().items() if name.startswith(tablet.ESP_CACHE + '/uefi/')}
        modules = {tablet_files.sha(data): data for data in MODULES}
        t = self.installed()
        self.assertEqual(kept(t), modules)
        self.app(t, 'update', release=Release(t, version='0.3.0')).run()
        self.assertEqual(kept(t), modules)
        app, root = self.app(t, 'update'), self.folder / 'full-esp'
        root.mkdir()
        app.keep_modules(root)   # after a stop there is nothing to keep, and nothing to stop for
        shutil.copytree(self.modules_folder(MODULES), app.work / 'assembled' / assembly.KEPT_MODULES)
        with mock.patch.object(tablet.os, 'statvfs', lambda path: types.SimpleNamespace(f_frsize=4096, f_bavail=9)):
            app.keep_modules(root)   # no room: only the next download comes back
        self.assertEqual(list(root.iterdir()), [])

    def modules_folder(self, modules):
        folder = self.folder / 'modules'
        folder.mkdir()
        for data in modules:
            (folder / tablet_files.sha(data)).write_bytes(data)
        return folder

    def test_esp_repaired_once_before_writes_only(self):
        t = self.installed()
        app = self.app(t, 'update')
        app.connect()
        app.read_esp()
        self.assertFalse(app.channel.checked)
        app.run()
        self.assertEqual(app.channel.checked, [app.device('esp')])
        self.assertFalse(app.channel.writable)

    def test_esp_repair_failure_does_not_mount_for_writing(self):
        app = self.app(self.installed(), 'update')
        app.connect()
        with mock.patch.object(app.channel, 'run', side_effect=[None, RuntimeError('repair failed')]) as run:
            with self.assertRaisesRegex(RuntimeError, 'repair failed'), app.esp(write=True):
                self.fail('mounted')
            self.assertIn('fsck.fat -a ', run.call_args.args[0])
        self.assertFalse(app.esp_checked)

    def test_esp_read_only_at_mount_or_during_write_shows_kernel_error(self):
        app = self.app(self.installed(), 'update')
        app.connect()
        run = app.channel.run
        flags = iter((os.ST_RDONLY, 0, os.ST_RDONLY))
        with mock.patch.object(app.channel, 'run', lambda cmd: 'FAT-fs: invalid cluster' if cmd.startswith('dmesg') else run(cmd)), \
                mock.patch.object(os, 'statvfs', lambda path: types.SimpleNamespace(f_flag=next(flags))):
            for _ in range(2):
                with self.assertRaisesRegex(RuntimeError, 'read-only.*invalid cluster'), app.esp(write=True):
                    raise OSError('write failed')
                self.assertFalse(app.path(tablet.ESP_MOUNT).is_symlink())

    def test_every_layout_is_installed(self):
        for layout in tablet.LAYOUT_SYSTEMS:
            with self.subTest(layout=layout):
                t = self.installed(layout)
                self.check(t, layout)
                flashes = [e[1] for e in t.log if e[0] == 'flash']
                self.assertEqual(flashes, ['macos_nvram', 'boot_a'])
                self.assertEqual(t.data('macos_nvram').read_bytes(), bytes(8 << 20))
                self.assertLess(t.log.index(('assemble', tablet.CFG['disk'] + '36')), t.log.index(('flash', 'boot_a')))
                self.assertIn(('erase', 'userdata'), t.log)
                if 'windows' in layout:
                    self.assertIn(('erase', 'windows_data'), t.log)

    def test_the_sizes_chosen_are_made(self):
        t = self.installed(sizes=dict(android=40, linux=30, shared=2))
        sizes = {name: (p['last'] - p['first'] + 1) * 4096 >> 30 for name, p in t.parts.items()}
        self.assertEqual((sizes['userdata'], sizes['linux_rootfs'], sizes['shared_data']), (40, 30, 2))
        self.check(t, 'android-linux-macos')

    def test_a_cut_installation_goes_on(self):
        kept = {}

        def again(t):
            # The interface shows the stopped installation first, and the layout it was for.
            app = self.app(t, 'install', 'android-linux-macos')
            app.connect()
            esp = app.read_esp()
            if esp.get('state'):
                self.assertEqual(app.modes(esp)[0], 'install')
                kept.setdefault(id(t), t.files().get(tablet.SAVED + '/identity.toml'))
            return self.app(t, 'install', 'android-linux-macos')

        def check(t):
            esp = self.check(t, 'android-linux-macos', system=Release(t).system)
            if id(t) in kept:   # one identity from the first write on
                self.assertEqual(esp[identity.FILE], kept.pop(id(t)))
        self.assertGreater(self.cuts(self.tablet, again, check), 60)

    def over_an_earlier_one(self, layout, sizes=None, stays=False):
        """The ESP of the earlier installation holds the only copy of Android's own boot images: boot_a is ours, and this tablet has no
        boot_b and no archive of Ubuntu's."""
        def run(t):
            return self.app(t, 'install', layout, sizes=sizes)

        def check(t):
            esp = self.check(t, layout)
            self.assertEqual({name: esp.get(f'{tablet.BACKUP}/android/{name}.img') for name in tablet.TRIPLET}, t.triplet)
            self.assertNotIn('EFI/UniXNU/left', esp)
            if stays:
                self.assertEqual(sum(entry[0] == 'mkfs.fat' for entry in t.log), 1)
            self.app(t, 'restore-android').run()
            self.assertEqual({name: t.boot(name) for name in tablet.TRIPLET}, t.triplet)

        def prepare():
            t = self.installed()
            (t.data('esp') / 'EFI/UniXNU/left').write_bytes(b'of the earlier one')
            return t
        self.cuts(prepare, run, check, until=36)   # until the backup is on the new ESP; everything after is test_a_cut_installation_goes_on

    def test_a_cut_over_an_earlier_installation_leaves_androids_own_boot_images(self):
        self.over_an_earlier_one('android-linux-macos', stays=True)

    def test_a_cut_while_the_esp_moves_leaves_androids_own_boot_images(self):
        self.over_an_earlier_one('android-linux-macos', dict(android=40))

    def test_a_cut_while_android_goes_leaves_its_own_boot_images(self):
        self.over_an_earlier_one('macos')

    def test_another_init_boot_stays_beside_ours(self):
        """The original boot_a goes back only where the partitions beside it are the original ones too."""
        t = self.installed()
        place = t.root / 'dev/disk/by-partlabel/init_boot_a'
        place.write_bytes(b'rooted'.ljust(len(t.triplet['init_boot_a']), b'.'))
        t.log.clear()
        self.app(t, 'install', 'macos').run()
        self.assertEqual([entry[1] for entry in t.log if entry[0] == 'flash'], ['macos_nvram', 'boot_a'])
        self.assertEqual(t.files()[f'{tablet.BACKUP}/android/boot_a.img'], t.triplet['boot_a'])

    def test_reinstalling_macos_keeps_android_linux_and_the_menu(self):
        mine = ('[[entry]]\nid = "ubuntu"\ntitle = "Ubuntu"\ntype = "linux"\npath = "Ubuntu/Image"\n')

        def prepare():
            t = self.installed()
            t.data('userdata').write_bytes(b'photos')
            t.data('linux_rootfs').write_bytes(b'ubuntu')
            t.data('macos_nvram').write_bytes(b'counted' * 9)
            esp = t.data('esp')
            (esp / 'EFI/UniXNU/Ubuntu').mkdir()
            (esp / 'EFI/UniXNU/Ubuntu/Image').write_bytes(b'linux')
            menu = esp / tablet.MENU
            menu.write_text(menu.read_text().replace('kt_fixed_zones=120', 'kt_fixed_zones=99') + mine)
            t.identity = t.files()[identity.FILE]
            t.before = t.parts
            return t

        def check(t):
            esp = self.check(t, 'android-linux-macos')
            self.assertEqual((t.data('userdata').read_bytes(), t.data('linux_rootfs').read_bytes()), (b'photos', b'ubuntu'))
            self.assertEqual((esp[identity.FILE], esp['EFI/UniXNU/Ubuntu/Image'], t.parts), (t.identity, b'linux', t.before))
            self.assertEqual(t.data('macos_nvram').read_bytes(), bytes(8 << 20))
            self.assertIn(mine, esp[tablet.MENU].decode())
            self.assertIn('kt_fixed_zones=99', esp[tablet.MENU].decode())
        self.cuts(prepare, lambda t: self.app(t, 'reinstall-macos'), check, every=3)

    def test_installed_windows_partitions_survive_reinstall_and_update(self):
        win_entry = ('[[entry]]\nid = "windows"\ntitle = "Windows 11"\ntype = "efi"\n'
                     'path = "/EFI/Microsoft/Boot/bootmgfw.efi"\n')
        t = self.installed('android-windows-linux-macos')
        old = tablet.parse(disks.report(t.disk))
        win = old.part('windows_data')
        msr_blocks = 16 * 1024 * 1024 // 4096
        winre_blocks = 496 * 1024 * 1024 // 4096
        c_blocks = (win.last - win.first + 1) - msr_blocks - winre_blocks
        split_parts = []
        for p in old.parts:
            if p.name != 'windows_data':
                split_parts.append(p)
                continue
            msr = layout.made(old, 0, win.first, msr_blocks, layout.WINDOWS_MSR_NAME)
            c_part = layout.made(old, 0, msr.last + 1, c_blocks, layout.WINDOWS_C_NAME)
            winre = layout.made(old, 0, c_part.last + 1, winre_blocks, layout.WINDOWS_WINRE_NAME)
            split_parts.extend([msr, c_part, winre])
        split = layout.replace(old, parts=[layout.replace(p, number=i) for i, p in enumerate(split_parts, 1)])
        disks.Gpt(t.disk).sgdisk(*tablet.commands(old, split)[1:-1])
        t.table = None
        t.sysfs()

        t.data('userdata').write_bytes(b'photos')
        t.data('windows_msr').write_bytes(b'msr-reserved')
        t.data('windows_c').write_bytes(b'ntfs-windows-11')
        t.data('windows_winre').write_bytes(b'winre-wim')
        t.data('linux_rootfs').write_bytes(b'ubuntu')
        esp_dir = t.data('esp')
        (esp_dir / 'EFI/Microsoft/Boot').mkdir(parents=True)
        (esp_dir / 'EFI/Microsoft/Boot/bootmgfw.efi').write_bytes(b'bootmgfw')
        (esp_dir / tablet.MENU).write_text((esp_dir / tablet.MENU).read_text() + win_entry)
        before_parts = t.parts
        before_id = t.files()[identity.FILE]

        reinstall = self.app(t, 'reinstall-macos')
        reinstall.connect()
        self.assertEqual(reinstall.installed_layout(), 'android-windows-linux-macos')
        self.assertIn('reinstall-macos', reinstall.modes())
        self.assertIn('update', reinstall.modes())
        reinstall.run()

        esp = self.check(t, 'android-windows-linux-macos')
        self.assertEqual(t.parts, before_parts)
        self.assertEqual(t.data('windows_msr').read_bytes(), b'msr-reserved')
        self.assertEqual(t.data('windows_c').read_bytes(), b'ntfs-windows-11')
        self.assertEqual(t.data('windows_winre').read_bytes(), b'winre-wim')
        self.assertEqual(t.data('userdata').read_bytes(), b'photos')
        self.assertEqual(t.data('linux_rootfs').read_bytes(), b'ubuntu')
        self.assertEqual(esp['EFI/Microsoft/Boot/bootmgfw.efi'], b'bootmgfw')
        self.assertEqual(esp[identity.FILE], before_id)
        self.assertIn('id = "windows"', esp[tablet.MENU].decode())

        self.app(t, 'update', release=Release(t, **NEW)).run()
        esp = self.check(t, 'android-windows-linux-macos', '0.3.0')
        self.assertEqual(t.parts, before_parts)
        self.assertEqual(t.data('windows_msr').read_bytes(), b'msr-reserved')
        self.assertEqual(t.data('windows_c').read_bytes(), b'ntfs-windows-11')
        self.assertEqual(t.data('windows_winre').read_bytes(), b'winre-wim')
        self.assertEqual(esp['EFI/Microsoft/Boot/bootmgfw.efi'], b'bootmgfw')
        self.assertIn('id = "windows"', esp[tablet.MENU].decode())

    def test_reinstalling_a_computer_installed_macos_adopts_kept_menu(self):
        extra = '[[entry]]\nid = "ubuntu"\ntitle = "Ubuntu"\ntype = "linux"\npath = "Ubuntu/Image"\n'
        t = self.installed('android-linux-macos')
        esp_dir = t.data('esp')
        (esp_dir / 'EFI/UniXNU/Ubuntu').mkdir()
        (esp_dir / 'EFI/UniXNU/Ubuntu/Image').write_bytes(b'linux')
        text = (esp_dir / tablet.MENU).read_text().replace('timeout = 3', 'timeout = 7')
        entry = menu_config.parse(text)['macos']
        old_folder = esp_dir / menu_config.macos_folder(text)
        legacy_folder = esp_dir / 'EFI/UniXNU/Payloads/k273'
        legacy_folder.mkdir()
        for name in ('kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'scratch-data.img'):
            shutil.copyfile(old_folder / name, legacy_folder / name)
        text = menu_config.set_entry(menu_config.drop_entry(text, 'macos'), dict(
            id='macos-27.3', title='macOS 27.3', type='xnu', path='Payloads/k273/kernel.macho',
            initrd='Payloads/k273/scratch-data.img', args=entry['args']))
        text = menu_config.set_default_system(text + extra, 'macos-27.3')
        (esp_dir / tablet.MENU).write_text(text)
        shutil.rmtree(old_folder)

        self.app(t, 'reinstall-macos').run()
        esp = self.check(t, 'android-linux-macos')
        final_text = esp[tablet.MENU].decode()
        parsed = menu_config.parse(final_text)
        loaded = menu_config.tomllib.loads(final_text)
        self.assertEqual(loaded['boot']['default'], 'macos')
        self.assertEqual(loaded['boot']['timeout'], 7)
        self.assertNotIn('macos-27.3', parsed)
        self.assertIn('ubuntu', parsed)

    def test_update_adds_the_logo_to_an_older_esp(self):
        t = self.installed('android-macos')
        (t.data('esp') / 'EFI/UniXNU/boot-logo.bin').unlink()
        self.app(t, 'update', release=Release(t, **NEW)).run()
        self.check(t, 'android-macos', '0.3.0')

    def test_an_update_brings_the_speakers_tuning_to_a_tablet_installed_without_it(self):
        """A tablet of v1.3.7 or before has no such file: the update, which runs in this version's installer, reads it from HyperOS. A later
        update that finds no data leaves the file, a reinstallation reads it again, and none of them stops for it."""
        speakers = tablet.speaker_tuning
        found = [b'first']

        def build(shell, target, serial):
            self.assertEqual(serial, t.app.args.serial)
            self.assertTrue(serial)
            if not found:
                return None
            target.write_bytes(found[0])
            return target

        def run(*arguments, **more):
            t.app = self.app(t, *arguments, **more)
            with mock.patch.object(speakers, 'build', build):
                t.app.run()
            return self.check(t, 'android-macos', *((more['release'].version,) if more else ()))
        t = self.installed('android-macos')
        self.assertNotIn(speakers.PATH, t.files())
        self.assertEqual(run('update', release=Release(t, **NEW))[speakers.PATH], b'first')
        found.clear()
        self.assertEqual(run('update', release=Release(t, **NEW))[speakers.PATH], b'first')
        found.append(b'second')
        self.assertEqual(run('reinstall-macos')[speakers.PATH], b'second')

    def test_the_memory_gears_this_tablet_must_not_use_reach_macos(self):
        """W-540: two words of macOS's entry, from Android's mark and the memory test of this run; an update without either keeps them."""
        def words(t):
            args = menu_config.parse(t.files()[tablet.MENU].decode())['macos']['args']
            return [word for word in args.split() if word.startswith('piano-ddr-')]

        def run(t, told, *arguments, **more):
            with mock.patch.object(tablet.memory_check, 'left_out', lambda: told):
                self.app(t, *arguments, **more).run()
            return words(t)
        t = self.installed('android-macos')
        plain = t.files()[tablet.MENU]
        self.assertEqual(run(t, (0, 0), 'reinstall-macos'), [])
        self.assertEqual(t.files()[tablet.MENU], plain)   # nothing found: byte for byte as ever
        self.assertEqual(run(t, (4761, 0), 'update', release=Release(t, **NEW)), ['piano-ddr-skip=4761'])
        self.assertEqual(run(t, (0, 0), 'update', release=Release(t, **NEW)), ['piano-ddr-skip=4761'])
        self.assertEqual(run(t, (0, 4224), 'reinstall-macos'), ['piano-ddr-skip=4761', 'piano-ddr-max=4224'])
        self.assertEqual(run(t, (0, 0), 'update', release=Release(t, **NEW)), ['piano-ddr-skip=4761', 'piano-ddr-max=4224'])

    def test_an_update_keeps_the_data_and_not_the_version_before(self):
        def prepare():
            t = self.installed('android-macos')
            t.data('userdata').write_bytes(b'photos')
            t.before = menu_config.macos_folder(t.files()[tablet.MENU].decode())
            t.identity = t.files()[identity.FILE]
            t.before_parts = {name: part for name, part in t.parts.items() if name != 'macos_nvram'}
            t.data('macos_nvram').unlink()   # a tablet from before the boot guard
            disks.Gpt(t.disk).sgdisk(f'--delete={t.parts["macos_nvram"]["number"]}')
            t.table = None
            return t

        def check(t):
            esp = self.check(t, 'android-macos', '0.3.0')
            self.assertEqual({name: part for name, part in t.parts.items() if name != 'macos_nvram'}, t.before_parts)
            # Nothing of the version before is left to start.
            self.assertNotIn('macos-rollback', menu_config.parse(esp[tablet.MENU].decode()))
            self.assertFalse([name for name in esp if name.startswith(t.before + '/')])
            self.assertEqual((t.data('userdata').read_bytes(), esp[identity.FILE]), (b'photos', t.identity))
            state = json.loads(esp[tablet.ESP_UPDATES + '/state.json'])
            place = f'{tablet.ESP_UPDATES}/{state["default"]["version"]}/'
            self.assertIsNone(state['rollback'])
            self.assertEqual({name.split('/')[3] for name in esp if name.startswith(tablet.ESP_UPDATES + '/') and name.count('/') > 3},
                             {state['default']['version']})
            self.assertEqual((esp[place + 'apply-update.sh'], esp[place + 'userland-update.tar']), (b'apply 0.3.0', b'programs 0.3.0'))
            self.assertIn(tablet.hashlib.sha256(b'apply 0.3.0').hexdigest(), esp[tablet.MENU].decode() + str(esp))
            # The programs of the version before are trusted until macOS has installed the new ones.
            folder = menu_config.macos_folder(esp[tablet.MENU].decode())
            self.assertIn(b'/p', esp[folder + '/kernel.macho.trustcache'])
        self.cuts(prepare, lambda t: self.app(t, 'update', release=Release(t, **NEW)), check)

    def test_a_macos_a_computer_installed_is_updated_and_keeps_what_starts_it(self):
        """Its entry has another name, and the ESP no record of its volumes."""
        def prepare():
            t = self.installed('android-macos')
            esp = t.data('esp')
            text = (esp / tablet.MENU).read_text()
            entry = menu_config.parse(text)['macos']
            words, tail = entry['args'].split(), 'piano-sleep=1 native-late=1'
            words = [w for w in words if w.split('=')[0] not in ('piano-version', 'piano-userland', 'piano-boot-args', 'exec-env')]
            words.append('exec-env=com.apple.WebKit.WebContent:GIGACAGE_ENABLED=no')
            (esp / 'EFI/UniXNU/Payloads/k273').mkdir()
            old, new = esp / menu_config.macos_folder(text), esp / 'EFI/UniXNU/Payloads/k273'
            for name in ('kernel.macho', 'kernel.macho.adt', 'scratch-data.img'):
                shutil.copyfile(old / name, new / name)
            (new / 'scratch-data.img').write_bytes(b'the seed of its store')
            (new / 'kernel.macho.adt').write_bytes(boot_args.with_set((old / 'kernel.macho.adt').read_bytes(), 'macos', tail.split()))
            (new / 'kernel.macho.trustcache').write_bytes(trust or tablet_files.APPLE)
            text = menu_config.set_entry(menu_config.drop_entry(text, 'macos'), dict(
                id='macos-27.3', title='macOS 27.3', type='xnu', path='Payloads/k273/kernel.macho',
                initrd='Payloads/k273/scratch-data.img', args=' '.join([*words, 'piano-boot-args=macos'])))
            (esp / tablet.MENU).write_text(menu_config.set_default_system(text, 'macos-27.3'))
            shutil.rmtree(old)
            shutil.rmtree(esp / tablet.SCAN)
            (esp / identity.FILE).unlink()
            t.data('macos_data').write_bytes(b'the system')
            return t

        def check(t):
            esp = t.files()
            entry = menu_config.parse(esp[tablet.MENU].decode())['macos']
            folder = menu_config.folder(entry)
            self.assertTrue(folder.startswith('EFI/UniXNU/Payloads/v-0.3.0-'))
            self.assertNotIn('macos-27.3', menu_config.parse(esp[tablet.MENU].decode()))
            line, _ = boot_args.merged(entry['args'], esp[folder + '/kernel.macho.adt'])
            for word in ('piano-sleep=1', 'native-late=1', 'piano-version=0.3.0-',
                         'exec-env=com.apple.WebKit.WebContent:GIGACAGE_ENABLED=no;'
                         'com.apple.WebKit.WebContent.EnhancedSecurity:GIGACAGE_ENABLED=no;'
                         'com.apple.WebKit.WebContent.CaptivePortal:GIGACAGE_ENABLED=no'):
                self.assertIn(word, line)
            self.assertEqual(line.split().count('piano-sleep=1'), 1)
            self.assertEqual(esp[folder + '/scratch-data.img'], b'the seed of its store')
            self.assertNotIn(tablet.SCAN + '/root-inventory.json', esp)
            trusted = assembly.trust_gate.trusted(esp[folder + '/kernel.macho.trustcache'])
            self.assertEqual(trusted, {('00' * 20, 0), ('22' * 20, 2)})
            self.assertEqual(t.data('macos_data').read_bytes(), b'the system')
            self.assertIsNotNone(identity.parse(esp[identity.FILE]))
        trust = None
        t = prepare()
        app = self.app(t, 'update', release=Release(t, **NEW))
        app.connect()
        self.assertEqual(app.modes()[0], 'update')
        app.run()
        check(t)
        self.app(t, 'update', release=Release(t, **NEW)).run()   # what it is stays as it is the next time
        check(t)
        # Another macOS: nothing of it changes.
        trust = tablet_files.APPLE.replace(b'apple' * 3, b'other' * 3)
        t = prepare()
        before = t.files()
        with self.assertRaisesRegex(ValueError, 'not the one this version carries'):
            self.app(t, 'update', release=Release(t, **NEW)).run()
        self.assertEqual({name: data for name, data in t.files().items() if name in before}, before)

    def test_at_each_cut_of_an_update_what_the_menu_starts_is_whole(self):
        reference = self.installed('android-macos')
        reference.changes = 0
        self.app(reference, 'update', release=Release(reference, **NEW)).run()
        for cut in range(reference.changes):
            t = self.installed('android-macos')
            t.changes = 0
            app = self.app(t, 'update', release=Release(t, **NEW))
            t.cut = cut
            with self.assertRaises(Stop):
                app.run()
            esp = t.files()
            folder = menu_config.macos_folder(esp[tablet.MENU].decode())
            version = json.loads(esp[folder + '/VERSION'])['version']
            for name in ('kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'scratch-data.img'):
                self.assertIn(f'{folder}/{name}', esp)
            self.assertIn(version.encode(), esp[folder + '/kernel.macho'])

    def test_an_update_to_another_macos_changes_the_disk_and_the_esp_together(self):
        def prepare():
            t = self.installed('android-linux-macos')
            t.data('linux_rootfs').write_bytes(b'ubuntu')
            return t

        def check(t):
            esp = self.check(t, 'android-linux-macos', '0.3.0', NEXT_SYSTEM)
            self.assertNotIn('macos-rollback', menu_config.parse(esp[tablet.MENU].decode()))   # its system is gone
            self.assertEqual(t.data('linux_rootfs').read_bytes(), b'ubuntu')
        self.cuts(prepare, lambda t: self.app(t, 'update', release=Release(t, **OTHER_MACOS)), check)

    def test_an_update_finds_a_store_smaller_than_the_partition_holds(self):
        t = self.installed('android-macos')
        part = tablet.Table(0, 0, '', [tablet.Partition(kind='', guid='', name='macos_data', **{
            key: t.parts['macos_data'][key] for key in ('number', 'first', 'last')})]).part('macos_data')
        first, pages = tablet.pool(part)
        path = t.data('esp') / tablet.SCAN / 'disk.json'
        record = json.loads(path.read_text())
        # One GiB less, as the computer's layouts round it down (tooling/persist/layout_pad2.py full-disk-macos): it ends at the same place.
        store = dict(partition='macos_data', pages=pages - 262144, bound_lba=first + 262152, offset=(first + 262152 - part.first) * 4096)
        path.write_text(json.dumps(dict(record, store=store)))
        self.app(t, 'update', release=Release(t, **OTHER_MACOS)).run()
        self.assertEqual(json.loads(t.files()[tablet.SCAN + '/disk.json'])['store'], store)

    def test_an_update_without_room_for_another_macos_writes_nothing(self):
        t = self.installed()
        before, t.changes = t.files(), 0
        System.full = True
        self.addCleanup(setattr, System, 'full', False)
        with self.assertRaisesRegex(ValueError, '27.3 .* to 27.4 .* 24 GiB .* Nothing was written'):
            self.app(t, 'update', release=Release(t, **OTHER_MACOS)).run()
        self.assertEqual(t.files(), before)

    def test_android_comes_back_as_it_was(self):
        def prepare():
            t = self.tablet()
            t.stock = t.parts
            self.app(t, 'install', 'android-linux-macos').run()
            return t

        def check(t):
            self.assertEqual({name: t.boot(name) for name in tablet.TRIPLET}, t.triplet)
            self.assertEqual({n: (p['number'], p['first'], p['last'], p['kind']) for n, p in t.parts.items()},
                             {n: (p['number'], p['first'], p['last'], p['kind']) for n, p in t.stock.items()})
            self.assertEqual(t.data('userdata').read_bytes(), b'')

        def run(t):
            app = self.app(t, 'restore-android')
            app.connect()
            if app.existing == 'stock':   # the backup went with its volume: Android's boot and table are back, its data is left to erase
                app.fb.erase('userdata')
                return type('Done', (), dict(run=lambda self: None))()
            return app
        self.cuts(prepare, run, check)

    def test_a_second_installation_keeps_the_first_backup(self):
        t = self.installed('android-macos')
        first = {name: data for name, data in t.files().items() if name.startswith(tablet.BACKUP)}
        self.app(t, 'install', 'linux-macos').run()
        self.check(t, 'linux-macos')
        self.assertEqual({name: data for name, data in t.files().items() if name.startswith(tablet.BACKUP)}, first)

    def test_a_boot_a_without_android_stops_before_any_write(self):
        for existing in ('stock', 'installed'):
            with self.subTest(existing):
                t = self.tablet() if existing == 'stock' else self.installed()
                if existing == 'installed':   # by the computer: no backup of Android on the ESP
                    shutil.rmtree(t.data('esp') / tablet.BACKUP)
                (t.root / 'dev/disk/by-partlabel/boot_a').write_bytes(b'boot macos-only'.ljust(len(t.boot()), b'.'))
                t.changes, t.log, parts = 0, [], t.parts
                with self.assertRaisesRegex(ValueError, 'restore the stock boot image first'):
                    self.app(t, 'install', 'android-macos').run()
                self.assertEqual((t.log, t.parts, t.data('userdata').read_bytes()[:6]), ([], parts, b'photos' if existing == 'stock' else b''))

    def test_a_low_battery_stops_before_any_write(self):
        t = self.tablet()
        t.power(20, False)
        t.changes = 0
        with self.assertRaisesRegex(ValueError, 'Battery at 20%'):
            self.app(t, 'install', 'macos').run()
        self.assertEqual((t.changes, t.log), (0, []))
        t.power(20, True)
        self.app(t, 'install', 'macos').run()

    def test_the_battery_of_a_pen_is_not_the_tablets(self):
        # As the kernel's HID battery publishes itself (hid-input.c, hidinput_setup_battery); its name comes after "battery".
        t = self.tablet()
        t.power(74, False)
        pen = t.root / 'sys/class/power_supply/hid-0018:22D9:0001.0001-battery'
        pen.mkdir()
        for name, value in (('type', 'Battery'), ('scope', 'Device'), ('capacity', 5), ('status', 'Charging'), ('online', 1)):
            (pen / name).write_text(f'{value}\n')
        self.assertEqual(self.app(t, 'install', 'macos').power(), (74, False))

    def test_another_account_or_region_assembles_again(self):
        t = self.tablet()
        app = self.app(t, 'install', 'macos')
        app.write_boot = lambda keep: (_ for _ in ()).throw(Stop('boot'))
        with self.assertRaises(Stop):
            app.run()
        release = Release(t)
        self.app(t, 'install', 'macos', release, region='ja_JP', account=dict(user='me', password='secret')).run()   # privacy-scan: ok
        self.assertIn('locale = "ja_JP"', release.recipes[0])
        self.assertFalse([name for name, data in t.files().items() if b'secret' in data])
        self.check(t, 'macos')

    def test_slot_b_and_updating_refuse_keep_android_before_any_write_and_allow_other_modes(self):
        import setup_server
        self.assertLessEqual(
            max(len(msg.format(zh=zh.format(slot='b'), en=en.format(slot='b'))) for msg in (
                tablet.ON_B, tablet.UPDATING, tablet.UPDATING_SNAPSHOTTED_TO_A, tablet.UPDATING_AFTER_ERASE,
                tablet.UPDATING_WITHOUT_ANDROID, tablet.ACTIVE_B, tablet.ACTIVE_B_UPDATING, tablet.ACTIVE_B_UNKNOWN,
                tablet.ACTIVE_B_ANDROID_A, tablet.ACTIVE_B_SNAPSHOTTED_FROM_A,
            ) for zh, en in tablet.WAYS_BACK.values()),
            setup_server.MAX_ERROR_DETAIL,
        )
        self.assertNotIn('--set-active=b', tablet.UPDATING)
        self.assertNotIn('--set-active=b', tablet.UPDATING_SNAPSHOTTED_TO_A)
        for slot, reason in (('b', 'Android is in slot B'), ('updating', 'has not finished a system update'), ('unknown', None)):
            for mode, chosen in (('install', 'android-macos'), ('install', 'android-windows-macos'),
                                 ('install', 'android-linux-macos'), ('install', 'macos'), ('install', 'linux-macos'),
                                 ('reinstall-macos', None), ('update', None)):
                with self.subTest(slot=slot, mode=mode, layout=chosen):
                    t = self.tablet() if mode == 'install' else self.installed('android-macos')
                    t.slots = tablet_files.slots_line(t.triplet['vendor_boot_a'], android=slot)
                    t.changes, t.log, before_parts = 0, [], t.parts
                    refused = reason if (mode == 'install' and 'android' in tablet.LAYOUT_SYSTEMS[chosen]) else None
                    app = self.app(t, mode, chosen, release=Release(t, **NEW) if mode == 'update' else None)
                    if refused:
                        with self.assertRaisesRegex(ValueError, refused):
                            app.run()
                        self.assertEqual((t.changes, t.log, t.parts, t.data('userdata').read_bytes()),
                                         (0, [], before_parts, b'photos'))
                    else:
                        app.run()
                        self.check(t, chosen or 'android-macos', '0.3.0' if mode == 'update' else '0.2.0')

    def test_the_way_from_slot_b_to_slot_a_is_any_update_and_names_no_button_that_is_not_there(self):
        for name, ways in (('ON_B', [('', '')]), ('ACTIVE_B', tablet.WAYS_BACK.values()), ('ACTIVE_B_UNKNOWN', tablet.WAYS_BACK.values())):
            for zh_way, en_way in ways:
                with self.subTest(message=name, way=en_way):
                    said = getattr(tablet, name).format(zh=zh_way.format(slot='b'), en=en_way.format(slot='b'))
                    zh, en = said.split(' / ')
                    for part, words in ((zh, ('未写入任何数据', '在「系统更新」装一次官方更新', '换到 A 槽', '没有更新才本地刷完整包', '在桌面等 5 分钟',
                                              '只装 macOS')),
                                        (en, ('nothing written', 'ny update in Updater moves it to slot A', 'if none is offered, use the full ROM',
                                              'Wait 5 min on the desktop, install again', 'macOS only'))):
                        for word in words:
                            self.assertIn(word, part)
                    command = 'fastboot --set-active=b && fastboot reboot'
                    self.assertEqual((command in zh, command in en), (name == 'ON_B',) * 2)
                    self.assertNotIn('--set-active=a', said)   # the script reads slot-unbootable:a before it
                    self.assertEqual(('重启到澎湃 OS' in zh, 'Reboot to Android' in en), ('Reboot to Android' in en_way,) * 2)

    def test_only_misc_refuses_a_dual_boot_not_partitions_that_fit_no_slot(self):
        """Feedback 46f8f264 and issue #26: stock HyperOS 4 without a pending update, from slots.py's report to the installation."""
        import test_slots
        slots = tablet.slots
        foreign = dict.fromkeys(test_slots.PARTITIONS, '1') | {'system': 'mine'}
        for written, misc, found, refused in (
                ('1', (slots.NONE, 0), 'android=a ', None),
                (foreign, (slots.NONE, 0), 'android=unknown ', None),
                (foreign, (slots.MERGING, 1), 'android=updating ', 'has not finished a system update on userdata'),
                (foreign, (slots.SNAPSHOTTED, 1), 'android=updating ', 'has not finished a system update targeting slot A')):
            with self.subTest(found=found, misc=misc):
                t = self.tablet()
                test_slots.write_images(t.root / 'dev/disk/by-partlabel', written=written, misc=misc, empty='b')
                t.slots = slots.report(tablet_files.Shell(t))
                self.assertIn(found, t.slots)
                t.changes, t.log, before = 0, [], t.parts
                app = self.app(t, 'install', 'android-macos')
                if refused:
                    with self.assertRaisesRegex(ValueError, refused):
                        app.run()
                    self.assertEqual((t.changes, t.log, t.parts, t.data('userdata').read_bytes()), (0, [], before, b'photos'))
                else:
                    app.run()
                    self.check(t, 'android-macos')

    def test_interrupted_v100_install_with_updating_misc_recovers_when_slot_a_whole_and_explains_when_unmerged(self):
        import test_slots

        def make_interrupted_v100(slot_a_whole):
            t = self.tablet()
            # Run a v1.0.0-shaped layout (carrying shared_data, before v1.2.0 dropped Shared and added macos_nvram),
            # stopping during assemble:macos_data AFTER GPT rewrite, ESP format and erase:userdata completed.
            old_app = self.app(t, 'install', 'android-macos', sizes={'shared': 8})
            old_app.assembly_module = dict(old_app.assembly(), assemble=lambda **_kw: (_ for _ in ()).throw(Stop('assemble')))
            with self.assertRaises(Stop):
                old_app.run()
            saved = json.loads(t.files()[tablet.STATE].decode())
            self.assertIn('erase:userdata', saved['completed'])
            # Drop macos_nvram from GPT (as v1.0.0 had no macos_nvram) so v1.2.0 start(esp) returns None (resumed=False).
            if 'macos_nvram' in t.parts:
                nvram_num = t.parts['macos_nvram']['number']
                disks.Gpt(t.disk).sgdisk(f'--delete={nvram_num}')
                t.table = None
                t.sysfs()
            # Populate super + vbmeta_a + vbmeta_system_a and set slots line to android=updating (misc 0x56740AB0).
            written = '1' if slot_a_whole else ({name: '1' for name in test_slots.PARTITIONS} | {'vendor': '2'})
            by_label = t.root / 'dev/disk/by-partlabel'
            for slot, ver in (('a', '1'), ('b', '2')):
                for img_name, pnames in (('vbmeta', ('vendor_dlkm', 'vendor')), ('vbmeta_system', ('system', 'product'))):
                    descs = [test_slots.hashtree(ver, n) for n in pnames]
                    if img_name == 'vbmeta':
                        descs.append(test_slots.hash_descriptor(ver))
                    (by_label / f'{img_name}_{slot}').write_bytes(test_slots.vbmeta(descs))
            geo = test_slots.struct.pack('<II32sIII', 0x616C4467, 52, b'', test_slots.METADATA, 3, test_slots.PAGE).ljust(test_slots.PAGE, b'\0')
            data = b''.join(n.encode().ljust(test_slots.PAGE, b'\0') for n in test_slots.PARTITIONS)
            trees = b''.join(test_slots.tree(written[n] if isinstance(written, dict) else written, n)
                             for n in test_slots.PARTITIONS)
            (by_label / 'super').write_bytes(
                (bytes(test_slots.PAGE) + 2 * geo + test_slots.metadata('a') + test_slots.metadata('b')).ljust(
                    test_slots.FIRST * test_slots.PAGE, b'\0') + data + trees)
            self.assertIs(tablet.slots.whole(lambda n: by_label / n, 'a'), slot_a_whole)
            t.slots = tablet_files.slots_line(t.triplet['vendor_boot_a'], android='updating')
            t.cut = None
            t.changes = 0
            t.log.clear()
            return t

        # Case 2a: userdata was already erased by v1.0.0 AND slot A in super is whole -> proceeds and finishes dual-boot install!
        t_whole = make_interrupted_v100(slot_a_whole=True)
        self.app(t_whole, 'install', 'android-macos').run()
        self.check(t_whole, 'android-macos')
        self.assertNotIn('shared_data', t_whole.parts)

        # Case 2b: userdata was already erased by v1.0.0 AND slot A in super is NOT whole -> gives accurate recovery guidance
        # (never claiming "nothing written"), while allowing macOS-only install as advised!
        t_broken = make_interrupted_v100(slot_a_whole=False)
        before_parts = dict(t_broken.parts)
        with self.assertRaisesRegex(ValueError, 'Earlier interrupted install erased userdata during an unmerged Android OTA') as ctx:
            self.app(t_broken, 'install', 'android-macos').run()
        self.assertNotIn('nothing written', str(ctx.exception))
        self.assertEqual((t_broken.log, t_broken.parts), ([], before_parts))
        self.app(t_broken, 'install', 'macos').run()
        self.check(t_broken, 'macos')

    def test_restore_android_on_slot_b_leaves_boot_partitions_and_refuses_stale_backup(self):
        # 1) Slot B restore-android restores stock GPT and erases userdata/metadata without writing any boot_* partition.
        t = self.installed('android-macos')
        stock_parts = {n: (p['number'], p['first'], p['last'], p['kind']) for n, p in self.tablet().parts.items()}
        hooked_boot = t.boot('boot_a')
        t.slots = tablet_files.slots_line(t.triplet['vendor_boot_a'], android='b')
        t.log.clear()
        self.app(t, 'restore-android').run()
        self.assertEqual(t.log, [('table',), ('erase', 'userdata'), ('erase', 'metadata'), ('next-boot', 'reset')])
        self.assertEqual(t.boot('boot_a'), hooked_boot)
        self.assertEqual({n: (p['number'], p['first'], p['last'], p['kind']) for n, p in t.parts.items()}, stock_parts)

        # 2) Slot A restore-android refuses before any write if Android was updated after the backup was made.
        t2 = self.installed('android-macos')
        newer = b'newer vendor_boot_a '.ljust(len(t2.triplet['vendor_boot_a']), b'!')
        (t2.root / 'dev/disk/by-partlabel/vendor_boot_a').write_bytes(newer)
        t2.slots = tablet_files.slots_line(newer, android='a')
        t2.log, before2, before_boot = [], t2.parts, t2.boot('boot_a')
        with self.assertRaisesRegex(ValueError, 'Android was updated after this backup'):
            self.app(t2, 'restore-android').run()
        self.assertEqual((t2.log, t2.parts, t2.boot('boot_a')), ([], before2, before_boot))

    def test_owned_tmpfs_work_dir_and_update_downloads_are_cleaned_up(self):
        t = self.installed('android-macos')
        release = Release(t, **NEW)
        shell = tablet_files.Shell(t)
        fb = tablet_files.Fastboot(shell, tablet.CFG['disk'])
        with mock.patch.object(tablet.macos_release, 'release', lambda: release.macos):
            # 1) Owned tmpfs work dir in /run/piano-installer-* is removed even when a transaction fails.
            bad = tablet.TabletInstaller('update', shell=shell, fastboot=fb, work=None, assembly=release.module())
            owned_bad = bad.work
            self.assertTrue(owned_bad.is_dir() and owned_bad.name.startswith('piano-installer-'))
            t.power(10, False)
            with self.assertRaisesRegex(ValueError, 'Battery'):
                bad.run()
            self.assertFalse(owned_bad.exists())
            t.power(80, True)

            # 2) Same-macOS update stages downloads in /run/piano/update-downloads and cleans both owned work and cache on finish.
            good = tablet.TabletInstaller('update', shell=shell, fastboot=fb, work=None, assembly=release.module())
            owned_good = good.work
            (t.root / 'run/piano/update-downloads').mkdir(parents=True, exist_ok=True)
            (t.root / 'run/piano/update-downloads/stale.part').write_bytes(b'cached')
            good.run()
            self.assertFalse(owned_good.exists())
            self.assertFalse((t.root / 'run/piano/update-downloads').exists())
            self.check(t, 'android-macos', '0.3.0')

    def test_resumed_reinstall_keeps_its_own_saved_menu_without_stale_leak(self):
        t = self.installed('android-linux-macos')
        esp_dir = t.data('esp')
        (esp_dir / 'EFI/UniXNU/Ubuntu').mkdir(parents=True)
        (esp_dir / 'EFI/UniXNU/Ubuntu/Image').write_bytes(b'linux')
        custom_entry = '[[entry]]\nid = "ubuntu"\ntitle = "Ubuntu"\ntype = "linux"\npath = "Ubuntu/Image"\n'
        menu_path = esp_dir / tablet.MENU
        menu_path.write_text(menu_config.set_default_system(menu_path.read_text() + custom_entry, 'android'))

        # 1) Cut reinstall-macos before write_esp_files completes: resume restores its saved menu (default='android' + ubuntu entry)
        #    even if live unixnu.toml was altered or lost before resume.
        first = self.app(t, 'reinstall-macos')
        first.write_esp_files = lambda table: (_ for _ in ()).throw(Stop('before-esp-files'))
        with self.assertRaises(Stop):
            first.run()
        self.assertIn(tablet.SAVED + '/kept/unixnu.toml', t.files())
        menu_path.unlink()
        self.app(t, 'reinstall-macos').run()
        esp = self.check(t, 'android-linux-macos')
        resumed_menu = esp[tablet.MENU].decode()
        self.assertIn('id = "ubuntu"', resumed_menu)
        self.assertEqual(menu_config.tomllib.loads(resumed_menu)['boot']['default'], 'android')
        self.assertFalse([k for k in esp if k.startswith(tablet.SAVED)])

        # 2) A subsequent interrupted reinstall must overwrite stale SAVED/kept/unixnu.toml instead of inheriting an older default.
        (esp_dir / tablet.SAVED / 'kept').mkdir(parents=True, exist_ok=True)
        (esp_dir / tablet.SAVED / 'kept/unixnu.toml').write_text(resumed_menu)
        menu_path.write_text(menu_config.set_default_system(resumed_menu.replace(custom_entry, ''), 'macos'))
        second = self.app(t, 'reinstall-macos')
        second.write_esp_files = lambda table: (_ for _ in ()).throw(Stop('before-esp-files-2'))
        with self.assertRaises(Stop):
            second.run()
        self.app(t, 'reinstall-macos').run()
        esp2 = self.check(t, 'android-linux-macos')
        self.assertNotIn('id = "ubuntu"', esp2[tablet.MENU].decode())
        self.assertEqual(menu_config.tomllib.loads(esp2[tablet.MENU].decode())['boot']['default'], 'macos')

    def test_factory_64_entry_256gb_tablet_installs_and_restores_android(self):
        t = self.tablet()
        disks.factory_disk_64(t.disk, blocks=64167936)
        t.table = None
        t.sysfs()
        self.assertEqual(t.parts['userdata']['last'], 64167932)
        self.app(t, 'install', 'android-macos').run()
        self.check(t, 'android-macos')
        self.assertLessEqual(max(p['last'] for p in t.parts.values()), 64167930)

        # Simulate Linux sgdisk expanding the GPT to 128 entries (last = 64167930) before restore-android runs.
        gpt = disks.Gpt(t.disk)
        gpt.last = 64167930
        gpt.save()
        t.table = None
        self.app(t, 'restore-android').run()
        self.assertEqual(t.parts['userdata']['last'], 64167930)
        self.assertEqual({name: t.boot(name) for name in tablet.TRIPLET}, t.triplet)

    def test_pre_pool_v02_computer_install_refuses_update_and_reinstall_upgrades_it(self):
        self.assertLessEqual(len(tablet.adopted.NON_POOL_REFUSAL), 300)
        t = self.installed('android-linux-macos')
        t.data('userdata').write_bytes(b'photos')
        t.data('linux_rootfs').write_bytes(b'ubuntu')
        esp = t.data('esp')
        text = (esp / tablet.MENU).read_text()
        entry = menu_config.parse(text)['macos']
        old_folder = esp / menu_config.macos_folder(text)
        legacy = esp / 'EFI/UniXNU/Payloads/k273'
        legacy.mkdir()
        for name in ('kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'scratch-data.img'):
            shutil.copyfile(old_folder / name, legacy / name)
        # Replace native-ufs-pool-only=1 with v0.2.x non-pool native-ufs-root=1 in both menu args and ADT.
        legacy_args = [w for w in entry['args'].split()
                       if w.split('=')[0] not in ('native-ufs-pool-only', 'piano-version', 'piano-userland', 'piano-boot-args')]
        legacy_args.append('piano-boot-args=macos')
        (legacy / 'kernel.macho.adt').write_bytes(
            boot_args.with_set((old_folder / 'kernel.macho.adt').read_bytes(), 'macos', ['native-ufs-root=1']))
        text = menu_config.set_entry(menu_config.drop_entry(text, 'macos'), dict(
            id='macos-27.3', title='macOS 27.3', type='xnu', path='Payloads/k273/kernel.macho',
            initrd='Payloads/k273/scratch-data.img', args=' '.join(legacy_args)))
        (esp / tablet.MENU).write_text(menu_config.set_default_system(text, 'macos-27.3'))
        shutil.rmtree(old_folder)
        shutil.rmtree(esp / tablet.SCAN)

        before_esp = t.files()
        t.log.clear()
        with self.assertRaisesRegex(ValueError, 'native-ufs-pool-only=1.*Reinstall macOS'):
            self.app(t, 'update', release=Release(t, **NEW)).run()
        self.assertEqual((t.log, t.files()), ([], before_esp))

        # Choosing Reinstall macOS upgrades macos_data to single-pool while preserving Android & Ubuntu!
        self.app(t, 'reinstall-macos').run()
        upgraded = self.check(t, 'android-linux-macos')
        self.assertEqual((t.data('userdata').read_bytes(), t.data('linux_rootfs').read_bytes()), (b'photos', b'ubuntu'))
        new_entry = menu_config.parse(upgraded[tablet.MENU].decode())['macos']
        new_folder = menu_config.folder(new_entry)
        merged_line, _ = boot_args.merged(new_entry['args'], upgraded[f'{new_folder}/kernel.macho.adt'])
        self.assertIn('native-ufs-pool-only=1', merged_line.split())

    def test_five_tier_automatic_boot_a_recovery_and_standalone_macos(self):
        self.assertLessEqual(len(tablet.NO_ANDROID_KERNEL), 300)

        # Tier 3: User mistakenly ran `fastboot flash boot installer.img` into boot_a, while boot_b still has stock Android!
        #         Read-only slot_b fallback recovers stock Android backup, hooks boot_a cleanly, and NEVER writes boot_b!
        t3 = self.tablet()
        stock_boot_b = t3.triplet['boot_a']
        (t3.root / 'dev/disk/by-partlabel/boot_b').write_bytes(stock_boot_b)
        (t3.root / 'dev/disk/by-partlabel/init_boot_b').write_bytes(t3.triplet['init_boot_a'])
        (t3.root / 'dev/disk/by-partlabel/vendor_boot_b').write_bytes(t3.triplet['vendor_boot_a'])
        flashed_installer = (b'ANDROID!' + bytes(56) + b'rdinit=/init piano.installer=1\x00').ljust(len(stock_boot_b), b'\0')
        (t3.root / 'dev/disk/by-partlabel/boot_a').write_bytes(flashed_installer)
        self.app(t3, 'install', 'android-macos').run()
        esp3 = self.check(t3, 'android-macos')
        self.assertEqual(json.loads(esp3[tablet.BACKUP + '/backup.json'])['android_source'], 'slot_b')
        self.assertEqual((t3.root / 'dev/disk/by-partlabel/boot_b').read_bytes(), stock_boot_b)
        self.assertFalse([entry for entry in t3.log if len(entry) > 1 and str(entry[1]).endswith('_b')])

        # Tier 4: Installed Ubuntu linux_rootfs switch archive (/var/lib/piano/switch/android/) recovers stock Android backup!
        t4 = self.installed('linux-macos')
        shutil.rmtree(t4.data('esp') / tablet.BACKUP)
        (t4.root / 'dev/disk/by-partlabel/boot_a').write_bytes(flashed_installer)
        linux_store = t4.data('linux_rootfs')
        linux_store.unlink()
        archive_dir = linux_store / tablet.LINUX_SWITCH_ARCHIVE
        archive_dir.mkdir(parents=True)
        linux_store.with_name(linux_store.name + '.kind').write_text('ext4')
        for name, raw in t4.triplet.items():
            (archive_dir / f'{name}.img').write_bytes(raw)
        self.app(t4, 'install', 'android-macos').run()
        esp4 = self.check(t4, 'android-macos')
        self.assertEqual(json.loads(esp4[tablet.BACKUP + '/backup.json'])['android_source'], 'linux_archive')

        # Tier 5a: Magisk/KernelSU-rooted boot_a on a stock-GPT tablet (no ESP backup, no boot_b) installs android-macos cleanly!
        t5a = self.tablet()
        rooted_boot = (b'boot rooted magisk android ').ljust(len(t5a.boot()), b'.')
        if not rooted_boot.endswith(b' android'):
            rooted_boot = rooted_boot[:-8] + b' android'
        (t5a.root / 'dev/disk/by-partlabel/boot_a').write_bytes(rooted_boot)
        self.assertFalse(tablet.TabletInstaller.original_boot(t5a.root / 'dev/disk/by-partlabel/boot_a'))
        self.assertTrue(tablet.TabletInstaller.android_boot(t5a.root / 'dev/disk/by-partlabel/boot_a'))
        self.app(t5a, 'install', 'android-macos').run()
        esp5a = t5a.files()
        self.assertIsNone(json.loads(esp5a[tablet.BACKUP + '/backup.json'])['android_source'])
        self.assertEqual(t5a.boot().split()[:3], [b'hook', b'selector', b'uefi0.2.0'])

        # Tier 5b: Zero Android kernel anywhere on tablet (e.g. Windows / UEFI / installer.img on boot_a, no boot_b, no ESP backup):
        #          pure 'macos' (and other non-Android layouts) install & update cleanly with standalone sealed UEFI boot_a!
        t5b = self.tablet()
        (t5b.root / 'dev/disk/by-partlabel/boot_a').write_bytes(flashed_installer)
        self.app(t5b, 'install', 'macos').run()
        self.assertTrue(t5b.boot().startswith(b'standalone uefi0.2.0 '))
        self.assertEqual(len(t5b.boot()), len(flashed_installer))
        # Subsequent update & reinstall-macos on standalone-UEFI macos tablet also succeed cleanly!
        self.app(t5b, 'update', release=Release(t5b, **NEW)).run()
        self.assertTrue(t5b.boot().startswith(b'standalone uefi0.3.0 '))
        self.app(t5b, 'reinstall-macos').run()
        self.assertTrue(t5b.boot().startswith(b'standalone uefi0.2.0 '))

    def test_shared_partition_policy_smart_defaults_and_non_destructive_merge(self):
        # 1) Fresh v1.2.0 tablet with NO shared_data: update NEVER creates shared_data and stages via hidden ESP!
        t_clean = self.installed('android-macos')
        self.assertNotIn('shared_data', t_clean.parts)
        self.app(t_clean, 'update', release=Release(t_clean, **NEW)).run()
        self.assertNotIn('shared_data', t_clean.parts)
        self.check(t_clean, 'android-macos', version='0.3.0')

        # 2) Retail v1.0.0 4 GiB empty shared_data (only system piano-update / .Spotlight-V100):
        #    defaults to keep_shared=False -> deleted & merged into macos_data (first LBA & GUID invariant!).
        t_retail = self.tablet()
        self.app(t_retail, 'install', 'android-macos', sizes={'shared': 4}).run()
        self.assertIn('shared_data', t_retail.parts)
        (t_retail.data('shared_data') / '.Spotlight-V100').mkdir(exist_ok=True)
        (t_retail.data('shared_data') / '.DS_Store').write_bytes(b'ds')
        macos_before = dict(t_retail.parts['macos_data'])
        shared_before = dict(t_retail.parts['shared_data'])
        probe_retail = self.app(t_retail, 'update', release=Release(t_retail, **NEW))
        probe_retail.connect()
        pol_retail = probe_retail.inspect_shared_policy('update')
        self.assertTrue(pol_retail['can_merge'])
        self.assertFalse(pol_retail['default_keep'])
        probe_retail.cleanup()

        self.app(t_retail, 'update', release=Release(t_retail, **NEW)).run()
        self.assertNotIn('shared_data', t_retail.parts)
        macos_after = t_retail.parts['macos_data']
        self.assertEqual((macos_after['number'], macos_after['first'], macos_after['guid']),
                         (macos_before['number'], macos_before['first'], macos_before['guid']))
        self.assertEqual(macos_after['last'], shared_before['last'])
        # Verify one-boot v1.0 -> v1.2 Shared label bridge ran fatlabel on ESP and mirrored piano-update onto ESP!
        self.assertTrue(any(entry[0] == 'fatlabel' and entry[1][-1] == 'Shared' for entry in t_retail.log))
        self.assertIn('piano-update/state.json', t_retail.files())

        # 3) 4 GiB shared_data WITH a user file (notes.txt):
        #    a) Smart default is keep_shared=True -> GPT & shared_data 100% untouched!
        t_user = self.tablet()
        self.app(t_user, 'install', 'macos', sizes={'shared': 4}).run()
        (t_user.data('shared_data') / 'notes.txt').write_text('owner note\n')
        gpt_before = dict(t_user.parts)
        self.app(t_user, 'update', release=Release(t_user, **NEW)).run()
        self.assertIn('shared_data', t_user.parts)
        self.assertEqual(t_user.parts, gpt_before)
        self.assertEqual((t_user.data('shared_data') / 'notes.txt').read_text(), 'owner note\n')
        #    b) Explicit keep_shared=False archives <= 256 MiB user files into ESP/EFI/UniXNU/Update/shared-migrated.tar and merges!
        self.app(t_user, 'update', release=Release(t_user, **NEW), keep_shared=False).run()
        self.assertNotIn('shared_data', t_user.parts)
        self.assertIn('EFI/UniXNU/Update/shared-migrated.tar', t_user.files())

        # 4) Special large Shared layout (> 8 GiB, e.g. 32 GiB custom Shared alongside Ubuntu + macOS):
        #    defaults to keep_shared=True -> GPT untouched; explicit keep_shared=False merges into linux_rootfs & runs resize2fs!
        t_large = self.tablet()
        self.app(t_large, 'install', 'android-linux-macos', sizes={'shared': 32}).run()
        linux_store = t_large.data('linux_rootfs')
        linux_store.unlink()
        linux_store.mkdir()
        linux_store.with_name(linux_store.name + '.kind').write_text('ext4')
        large_gpt = dict(t_large.parts)
        self.app(t_large, 'update', release=Release(t_large, **NEW)).run()
        self.assertIn('shared_data', t_large.parts)
        self.assertEqual(t_large.parts, large_gpt)

        self.app(t_large, 'update', release=Release(t_large, **NEW), keep_shared=False).run()
        self.assertNotIn('shared_data', t_large.parts)
        self.assertEqual(t_large.parts['linux_rootfs']['last'], large_gpt['shared_data']['last'])
        self.assertTrue(any(entry[0] == 'resize2fs' for entry in t_large.log))

    def test_vab_slot_guidance_never_advises_slot_b_during_slot_a_merge_and_handles_pending_b_snapshot(self):
        # 1) Issue #26: active=a, vab=merging:src_b -> tells user to reboot to HyperOS and wait 3-5 min; never --set-active=b!
        t_merge = self.tablet()
        t_merge.slots = tablet_files.slots_line(
            t_merge.triplet['vendor_boot_a'], active='a', android='updating', vab='merging:src_b', whole='a:0,b:0'
        )
        with self.assertRaises(ValueError) as ctx_merge:
            self.app(t_merge, 'install', 'android-macos').run()
        self.assertIn('重启到澎湃 OS', str(ctx_merge.exception))
        self.assertIn('3–5 分钟', str(ctx_merge.exception))
        self.assertNotIn('--set-active=b', str(ctx_merge.exception))
        self.assertEqual((t_merge.changes, t_merge.log), (0, []))

        # 2) active=a, vab=snapshotted:src_b -> tells user to boot HyperOS (slot A) to complete merge; never --set-active=b!
        t_snap_a = self.tablet()
        t_snap_a.slots = tablet_files.slots_line(
            t_snap_a.triplet['vendor_boot_a'], active='a', android='updating', vab='snapshotted:src_b', whole='a:0,b:1'
        )
        with self.assertRaises(ValueError) as ctx_snap_a:
            self.app(t_snap_a, 'install', 'android-macos').run()
        self.assertIn('尚未首次进入 A 槽完成合并', str(ctx_snap_a.exception))
        self.assertNotIn('--set-active=b', str(ctx_snap_a.exception))
        self.assertEqual((t_snap_a.changes, t_snap_a.log), (0, []))

        # 3) active=b, vab=snapshotted:src_a -> pending OTA switched active slot to B; explains --set-active=a drops B snapshot!
        t_snap_b = self.tablet()
        t_snap_b.active_slot = 'b'
        t_snap_b.slots = tablet_files.slots_line(
            t_snap_b.triplet['vendor_boot_a'], active='b', android='updating', vab='snapshotted:src_a', whole='a:1,b:0'
        )
        with self.assertRaises(ValueError) as ctx_snap_b:
            self.app(t_snap_b, 'install', 'android-macos').run()
        self.assertIn('fastboot --set-active=a && fastboot reboot', str(ctx_snap_b.exception))
        self.assertIn('自动取消未启动的 B 槽快照', str(ctx_snap_b.exception))
        self.assertEqual((t_snap_b.changes, t_snap_b.log), (0, []))
        # Without a whole slot A nobody is sent there.
        for whole in ('a:0,b:1', 'a:-,b:-'):
            t_snap_b.slots = tablet_files.slots_line(
                t_snap_b.triplet['vendor_boot_a'], active='b', android='updating', vab='snapshotted:src_a', whole=whole)
            with self.assertRaisesRegex(ValueError, 'do not switch slots yet') as ctx_not_whole:
                self.app(t_snap_b, 'install', 'android-macos').run()
            self.assertNotIn('--set-active', str(ctx_not_whole.exception))


if __name__ == '__main__':
    unittest.main()
