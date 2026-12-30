# SPDX-License-Identifier: BSD-2-Clause-Patent
"""States a healthy tablet can be in that once stopped an installation (W-421): each goes on, or says what to do and writes nothing."""
import subprocess
import types
import unittest
from unittest import mock

import tablet_files
from tablet_files import Case, Release, tablet
import stock_firmware


class Healthy(Case):
    def failing(self, app, start, error):
        """APP's shell, with ERROR in place of the commands that begin with START."""
        run = app.channel.run

        def fail(command, **kwargs):
            if command.startswith(start):
                raise error
            return run(command, **kwargs)
        return mock.patch.object(app.channel, 'run', fail)

    def test_optional_parts_that_fail_in_any_way_do_not_stop_the_installation(self):
        for error in (subprocess.TimeoutExpired('installer-device', 120), OSError(5, 'Input/output error'), KeyError('soc_id')):
            for command in ('installer-device sensors', 'piano-net address'):
                with self.subTest(command=command, error=type(error).__name__):
                    t = self.tablet()
                    app = self.app(t, 'install', 'android-macos')
                    with self.failing(app, command, error):
                        app.run()
                    self.assertEqual(('EFI/UniXNU/firmware/piano-sensors.pack' in t.files()) or any(
                        name.endswith('piano-sensors.pack') for name in t.files()), command != 'installer-device sensors')
                    self.assertTrue(t.boot().startswith(b'hook'))

    def test_a_mount_left_by_a_failed_step_is_taken_away_and_another_one_stops_before_any_write(self):
        t = self.tablet()
        app = self.app(t, 'install', 'android-macos')
        run, left = app.channel.run, {'/run/persist', '/run/setup-esp'}

        def mounts(command, **kwargs):
            if command.startswith('umount '):
                point = command.split()[1]
                if point == '/run/persist':
                    raise RuntimeError('umount: busy')   # a read that hangs keeps it: another disk, read-only
                if point in left:
                    left.discard(point)
                    return ''
            out = run(command, **kwargs)
            return out + ''.join(f'\n/dev/disk/by-partlabel/x {point} ext4 ro 0 0' for point in sorted(left)) \
                if command == 'installer-device inspect' else out
        with mock.patch.object(app.channel, 'run', mounts):
            app.run()
        self.assertEqual(left, {'/run/persist'})
        self.assertTrue(t.boot().startswith(b'hook'))

        t = self.tablet()
        app, left = self.app(t, 'install', 'android-macos'), {'/mnt/mine'}
        run, t.changes, t.log = app.channel.run, 0, []
        with mock.patch.object(app.channel, 'run', mounts), self.assertRaisesRegex(ValueError, 'still in use') as stopped:
            app.run()
        self.assertEqual((stopped.exception.check, stopped.exception.seen), ('storage-mounted', dict(points='/mnt/mine')))
        self.assertEqual((t.changes, t.log), (0, []))

    def test_an_environment_that_does_not_report_the_slots_installs(self):
        for line in ('', 'SLOTS active=a'):
            t = self.tablet()
            t.slots = line
            self.app(t, 'install', 'android-macos').run()
            self.assertTrue(t.boot().startswith(b'hook'))

    def android_updated(self, t, boot=True):
        """What HyperOS's full package leaves in slot A: its own boot partitions and hash of vendor_boot."""
        for name in tablet.TRIPLET if boot else ('init_boot_a', 'vendor_boot_a'):
            t.triplet[name] = (name.replace('_a', '') + ' newer android ').encode().ljust(len(t.triplet[name]) - 8, b'n') + b' android'
            (t.root / 'dev/disk/by-partlabel' / name).write_bytes(t.triplet[name])
        t.slots = tablet_files.slots_line(t.triplet['vendor_boot_a'])

    def backup(self, t):
        return {name: t.files()[f'{tablet.BACKUP}/android/{name}.img'] for name in tablet.TRIPLET}

    def test_every_mode_takes_the_android_that_was_updated_since_the_last_installation(self):
        for mode, layout in (('install', 'android-macos'), ('install', 'macos'), ('reinstall-macos', None), ('update', None)):
            with self.subTest(mode=mode, layout=layout):
                t = self.installed('android-macos')
                self.android_updated(t)
                self.app(t, mode, layout, release=Release(t, version='0.3.0')).run()
                self.assertTrue(t.boot().startswith(b'hook selector uefi0.3.0 |'))
                self.assertTrue(t.boot().endswith(t.triplet['boot_a'][-64:]))
                self.assertEqual(self.backup(t), t.triplet)
                # And that is what restoring goes back to.
                self.app(t, 'restore-android').run()
                self.assertEqual({name: t.boot(name) for name in tablet.TRIPLET}, t.triplet)

    def test_restoring_over_androids_own_boot_partitions_leaves_them(self):
        t = self.installed('android-macos')
        self.android_updated(t)
        t.log.clear()
        self.app(t, 'restore-android').run()
        self.assertEqual(t.log, [('table',), ('erase', 'userdata'), ('erase', 'metadata')])
        self.assertEqual({name: t.boot(name) for name in tablet.TRIPLET}, t.triplet)

    def test_a_rooted_init_boot_does_not_stop_another_installation(self):
        for mode, layout in (('install', 'android-macos'), ('reinstall-macos', None), ('update', None)):
            with self.subTest(mode=mode):
                t = self.installed('android-macos')
                first = self.backup(t)
                rooted = b'init_boot magisk'.ljust(len(t.triplet['init_boot_a']), b'!')
                (t.root / 'dev/disk/by-partlabel/init_boot_a').write_bytes(rooted)
                self.app(t, mode, layout, release=Release(t, version='0.3.0')).run()
                self.assertTrue(t.boot().startswith(b'hook selector uefi0.3.0 |'))
                self.assertEqual((t.boot('init_boot_a'), self.backup(t)), (rooted, first))

    def test_a_cut_while_the_backup_is_replaced_leaves_a_whole_one_or_none(self):
        t = self.installed('android-macos')
        self.android_updated(t)
        t.changes = 0
        self.app(t, 'reinstall-macos').run()
        count = t.changes
        for cut in range(0, count, 4):
            with self.subTest(cut=cut, of=count):
                t = self.installed('android-macos')
                self.android_updated(t)
                app, t.changes, t.cut = self.app(t, 'reinstall-macos'), 0, cut
                with self.assertRaises(tablet_files.Stop):
                    app.run()
                self.app(t, 'reinstall-macos').run()
                self.assertEqual(self.backup(t), t.triplet)
                self.assertTrue(t.boot().endswith(t.triplet['boot_a'][-64:]))

    def test_a_partition_of_android_that_stays_busy_does_not_stop_what_was_read(self):
        shell = types.SimpleNamespace(run=mock.Mock(side_effect=RuntimeError('umount: busy')), path=lambda name: name)
        reader = stock_firmware.Stock(shell)
        reader.mounted = {'odm_a': 'x', 'vendor_a': 'y'}
        reader.close()
        self.assertEqual((reader.mounted, shell.run.call_count), ({}, 2))

    def test_an_old_shared_volume_that_does_not_mount_stops_only_the_update_that_needs_it(self):
        t = self.tablet()
        self.app(t, 'install', 'android-macos', sizes={'shared': 4}).run()
        (t.data('shared_data') / 'notes.txt').write_text('mine')
        for version, stops in (('1.3.2', False), ('1.1.0', True)):
            app = self.app(t, 'update', release=Release(t, version='1.4.0'), keep_shared=True)
            with mock.patch.object(tablet, 'parse_version', lambda text, real=tablet.parse_version, v=version: real(v)), \
                    mock.patch.object(app, 'shared', side_effect=RuntimeError('mount: wrong fs type')):
                if stops:
                    with self.assertRaisesRegex(RuntimeError, 'wrong fs'):
                        app.run()
                else:
                    app.run()
                    self.assertTrue(t.boot().startswith(b'hook'))

    def test_linux_with_file_system_errors_keeps_its_size_and_the_update_goes_on(self):
        t = self.tablet()
        self.app(t, 'install', 'android-linux-macos', sizes={'shared': 32}).run()
        store = t.data('linux_rootfs')
        store.unlink()
        store.mkdir()
        (store / '.kind').write_text('ext4')
        app = self.app(t, 'update', release=Release(t, version='0.3.0'), keep_shared=False)
        with self.failing(app, 'e2fsck', RuntimeError('UNEXPECTED INCONSISTENCY; RUN fsck MANUALLY.')):
            app.run()
        self.assertNotIn('shared_data', t.parts)
        self.assertTrue(any('0.3.0' in name for name in t.files()))

    def test_copies_of_downloads_make_room_for_a_new_version(self):
        t = self.tablet()
        self.app(t, 'install', 'android-macos').run()
        app, asked = self.app(t, 'update', release=Release(t, version='0.3.0')), []

        def room(root, files):
            asked.append((root / tablet.ESP_CACHE).exists())
            if asked[-1]:
                raise ValueError('which has 0 MiB free')
        cached = t.data('esp') / tablet.ESP_CACHE / 'uefi/00'
        cached.parent.mkdir(parents=True)
        cached.write_bytes(b'module')
        with mock.patch.object(tablet.TabletInstaller, 'room', staticmethod(room)):
            app.run()
        self.assertIn(True, asked)
        self.assertFalse(asked[-1])
        self.assertTrue(t.boot().startswith(b'hook'))

    def test_a_backup_without_a_readable_record_is_made_again(self):
        t = self.tablet()
        self.app(t, 'install', 'android-macos').run()
        record = t.data('esp') / tablet.BACKUP / 'backup.json'
        record.write_bytes(bytes(record.stat().st_size))   # FAT after a cut: the length without the data
        for mode in ('reinstall-macos', 'install'):   # Android's kernel comes from the boot_a there is
            self.app(t, mode, 'android-macos' if mode == 'install' else None).run()
            self.assertEqual(tablet.fields(record)['android'], {})
            self.assertTrue(t.boot().startswith(b'hook'))
            record.write_bytes(b'')

    def test_android_partitions_left_mapped_are_taken_away_before_the_table_is_written(self):
        t = self.tablet()
        app = self.app(t, 'install', 'android-macos')
        node = app.path('/dev/mapper/stock-odm_a')
        node.parent.mkdir(parents=True, exist_ok=True)
        node.touch()
        run, seen = app.channel.run, []

        def shell(command, **kwargs):
            seen.append(command)
            if 'dmsetup remove stock-odm_a' in command:
                node.unlink()
                return ''
            return run(command, **kwargs)
        with mock.patch.object(app.channel, 'run', shell):
            app.run()
        removed = next(i for i, c in enumerate(seen) if 'dmsetup remove' in c)
        self.assertLess(removed, next(i for i, c in enumerate(seen) if c.startswith('sgdisk ') and '--new' in c))

    def test_a_refusal_for_the_slot_names_its_check_and_what_it_saw(self):
        for line, layout, check in (
                (dict(active='a', android='updating', vab='merging:src_b'), 'android-macos', 'android-updating'),
                (dict(active='a', android='b'), 'android-macos', 'android-in-slot-b'),
                (dict(active='b', android='b'), 'macos', 'active-slot-b')):
            t = self.tablet()
            t.slots, t.active_slot, t.changes = tablet_files.slots_line(t.triplet['vendor_boot_a'], **line), line['active'], 0
            with self.subTest(check=check), self.assertRaises(tablet.Refusal) as stopped:
                self.app(t, 'install', layout).run()
            self.assertEqual((stopped.exception.check, stopped.exception.seen['android'], t.changes), (check, line['android'], 0))

    def test_restoring_from_a_backup_whose_record_is_damaged_says_what_to_do(self):
        t = self.tablet()
        self.app(t, 'install', 'android-macos').run()
        (t.data('esp') / tablet.BACKUP / 'backup.json').write_bytes(bytes(300))
        before, t.log = (t.boot(), t.parts), []
        with self.assertRaisesRegex(tablet.Refusal, 'flash the official full HyperOS package') as stopped:
            self.app(t, 'restore-android').run()
        self.assertEqual((stopped.exception.check, t.log, t.boot(), t.parts), ('backup-record', [], *before))

    def test_a_release_page_with_other_archives_stops_before_any_write_and_no_answer_does_not(self):
        assembly = tablet_files.assembly
        names = [assembly.tool('tooling/build/support/prebuilt.py')['ARCHIVE_NAMES'][role] for role in assembly.ROLES]
        own = self.folder / 'prebuilt.sha256'
        own.write_text(''.join(f'{"1" * 64}  {name}\n' for name in names))
        same = dict.fromkeys(names, '1' * 64)
        for listed, cached, published, stops in (
                (same, False, 'a1' * 32, None), ({}, False, None, None), ({**same, names[1]: '2' * 64}, False, None, names[1]),
                ({**same, names[1]: '2' * 64}, True, None, None), (same, False, 'b2' * 32, 'installer.img')):
            with self.subTest(listed=listed, cached=cached, published=published), \
                    mock.patch.object(assembly.network, 'released_initramfs', lambda url: published), mock.patch.object(assembly, 'SUMS', own), \
                    mock.patch.object(assembly.network, 'release_sums', lambda url: listed), \
                    mock.patch.object(assembly.transfer, 'find_cached_file', lambda name, **kw: cached):
                t = self.tablet()
                app = self.app(t, 'install', 'android-macos')
                app.assembly_module['check_release'] = assembly.check_release
                t.changes, t.log = 0, []
                if stops:
                    with self.assertRaisesRegex(tablet.Refusal, 'another build') as stopped:
                        app.run()
                    self.assertEqual((stopped.exception.check, stopped.exception.seen, t.log), ('release-other-build', dict(files=stops), []))
                else:
                    app.run()
                    self.assertTrue(t.boot().startswith(b'hook'))


if __name__ == '__main__':
    unittest.main()
