# SPDX-License-Identifier: BSD-2-Clause-Patent
"""States a healthy tablet can be in that once stopped an installation (W-421): each goes on, or says what to do and writes nothing."""
import os
from pathlib import Path
import subprocess
import tempfile
import types
import unittest
from unittest import mock

import disks
import tablet_files
from layout import Refusal
from local import LocalSerial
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
        self.assertEqual(t.log, [('table',), ('erase', 'userdata'), ('erase', 'metadata'), ('next-boot', 'reset')])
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

    COVER = tablet.MENU_KEYBOARD

    def test_every_installation_and_update_gives_the_start_menu_the_covers_image(self):
        t = self.installed('android-macos')
        self.assertEqual(t.files()[self.COVER], b'cover image')
        # An Android with another image: the new one takes its place, and nothing is left beside it.
        for number, (mode, layout) in enumerate((('update', None), ('reinstall-macos', None), ('install', 'android-macos'))):
            with self.subTest(mode=mode):
                image = b'cover image %d' % number
                self.app(t, mode, layout, release=Release(t, version=f'0.{number + 3}.0', cover=image)).run()
                self.assertEqual({name: data for name, data in t.files().items() if 'PianoKeyboard' in name}, {self.COVER: image})
        # An installation from before this file existed gets it with its next update.
        (t.data('esp') / self.COVER).unlink()
        self.app(t, 'update', release=Release(t, version='0.6.0')).run()
        self.assertEqual(t.files()[self.COVER], b'cover image')

    def test_the_covers_image_is_the_drivers_own_file_at_the_path_the_start_menu_opens(self):
        repo = tablet.REPO
        self.assertIn(tablet_files.assembly.COVER, (repo / 'boards/piano/modules.toml').read_text())
        self.assertIn(self.COVER.replace('/', '\\\\'), (repo / 'firmware/bootmenu/pogo_uefi_platform.h').read_text())

    def test_an_android_without_the_covers_image_installs_and_an_image_already_there_stays(self):
        t = self.tablet()
        self.app(t, 'install', 'android-macos', release=Release(t, cover=None)).run()
        self.assertTrue(t.boot().startswith(b'hook'))
        self.assertNotIn(self.COVER, t.files())
        t = self.installed('android-macos')
        self.app(t, 'update', release=Release(t, version='0.3.0', cover=None)).run()
        self.assertTrue(t.boot().startswith(b'hook selector uefi0.3.0 |'))
        self.assertEqual(t.files()[self.COVER], b'cover image')

    def test_a_covers_image_that_cannot_be_written_does_not_stop_the_installation(self):
        room, put = tablet.TabletInstaller.room, tablet.TabletInstaller.put

        def full(root, files):
            tablet.need(not any('menu-keyboard' in str(path) for path in files), 'no room', 'room', volume='esp')
            return room(root, files)

        def broken(app, root, rel, source):
            if rel == self.COVER:
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                (root / (rel + '.NEW')).write_bytes(b'half')
                raise OSError(28, 'No space left on device')
            return put(app, root, rel, source)
        for change in (dict(room=staticmethod(full)), dict(put=broken)):
            for mode in ('install', 'update'):
                with self.subTest(mode=mode, change=list(change)):
                    t = self.installed('android-macos', release=None) if mode == 'update' else self.tablet()
                    if mode == 'update':
                        (t.data('esp') / self.COVER).unlink()
                    with mock.patch.multiple(tablet.TabletInstaller, **change):
                        self.app(t, mode, 'android-macos' if mode == 'install' else None, release=Release(t, version='0.3.0')).run()
                    self.assertTrue(t.boot().startswith(b'hook selector uefi0.3.0 |'))
                    self.assertFalse([name for name in t.files() if 'MCU_Upgrade' in name])

    def test_the_fingerprint_sensors_files_come_last_and_stop_nothing(self):
        fp, found = tablet.fingerprint, [b'1']

        def build(shell, target):
            target.mkdir(parents=True, exist_ok=True)
            files = {name: target / name for name in (fp.APPLICATION, *fp.MODELS, fp.SUMS) if found}
            for name, path in files.items():
                path.write_bytes(name.encode() + found[0])
            return files

        def there(t):
            return {name.rsplit('/', 1)[1]: data[-1:] for name, data in t.files().items() if name.startswith(fp.FOLDER + '/')}
        names, order, put = {fp.APPLICATION, *fp.MODELS, fp.SUMS}, [], tablet.TabletInstaller.put

        def watched(app, root, rel, source):
            order.append(rel)
            return put(app, root, rel, source)

        def broken(app, root, rel, source):
            if rel.endswith(list(fp.MODELS)[1]):
                raise OSError(28, 'No space left on device')
            return put(app, root, rel, source)
        t = self.installed('android-macos')   # as one of v1.3.7: none there
        self.assertEqual(there(t), {})
        with mock.patch.object(fp, 'build', build):
            with mock.patch.object(tablet.TabletInstaller, 'put', watched):
                self.app(t, 'update', release=Release(t, version='0.3.0')).run()
            self.assertEqual(there(t), dict.fromkeys(names, b'1'))
            self.assertLess(order.index(tablet.MENU), order.index(f'{fp.FOLDER}/{fp.APPLICATION}'))
            self.assertEqual([rel for rel in order if rel.startswith(fp.FOLDER)][-1], f'{fp.FOLDER}/{fp.SUMS}')
            found[0] = b'2'   # a later HyperOS
            self.app(t, 'update', release=Release(t, version='0.4.0')).run()
            self.assertEqual(there(t), dict.fromkeys(names, b'2'))
            found[0] = b'3'
            with mock.patch.object(tablet.TabletInstaller, 'put', broken):
                self.app(t, 'update', release=Release(t, version='0.5.0')).run()
            self.assertTrue(t.boot().startswith(b'hook selector uefi0.5.0 |'))
            self.assertEqual(there(t), {})   # never a mixture: macOS has its own copy
            self.app(t, 'update', release=Release(t, version='0.6.0')).run()
            found.clear()   # HyperOS is gone: what is there stays
            self.app(t, 'update', release=Release(t, version='0.7.0')).run()
            self.assertEqual(there(t), dict.fromkeys(names, b'3'))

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
        store.with_name(store.name + '.kind').write_text('ext4')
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
        self.assertLess(removed, next(i for i, c in enumerate(seen) if c.startswith('installer-device write-table ') and '--new' in c))

    def test_a_disk_in_use_stops_before_the_table_and_goes_on_once_it_is_free(self):
        """Something holds a partition: the kernel would keep the old table, and erase and format would write to its places."""
        for mode, layout in (('install', 'android-macos'), ('restore-android', None)):
            with self.subTest(mode):
                t = self.tablet()
                if layout is None:
                    self.app(t, 'install', 'android-macos').run()
                before, log = bytes(disks.Gpt(t.disk).entries), list(t.log)
                files = t.data('userdata').read_bytes(), t.boot()
                with mock.patch.object(t, 'is_held', lambda by='blockdev': True), mock.patch.object(tablet.time, 'sleep') as sleep, \
                        self.assertRaises(Refusal) as stop:
                    self.app(t, mode, layout).run()
                self.assertEqual((stop.exception.check, str(stop.exception)), ('disk-held', tablet.DISK_HELD))
                self.assertGreater(sleep.call_count, 3)
                self.assertEqual((bytes(disks.Gpt(t.disk).entries), t.log), (before, log))
                self.assertEqual((t.data('userdata').read_bytes(), t.boot()), files)
                busy = iter([True, True])
                with mock.patch.object(t, 'is_held', lambda by='blockdev': next(busy, False)), mock.patch.object(tablet.time, 'sleep'):
                    self.app(t, mode, layout).run()
                self.assertIn(('erase', 'userdata'), t.log)

    def test_a_kernel_that_keeps_the_old_table_gets_it_back_and_nothing_is_erased(self):
        t = self.tablet()
        before = bytes(disks.Gpt(t.disk).entries)
        written = []   # the holder comes after the check of the disk

        def held(by='blockdev'):
            written.append(by) if by == 'sgdisk' else None
            return bool(written)
        with mock.patch.object(t, 'is_held', held), mock.patch.object(tablet.time, 'sleep'), self.assertRaises(Refusal) as stop:
            self.app(t, 'install', 'android-macos').run()
        self.assertEqual((stop.exception.check, str(stop.exception)), ('kernel-table', tablet.DISK_HELD))
        self.assertEqual(t.log, [('table',), ('table-back',)])
        self.assertEqual(bytes(disks.Gpt(t.disk).entries), before)
        self.assertEqual(t.data('userdata').read_bytes(), b'photos')
        self.app(t, 'install', 'android-macos').run()   # after the restart it asks for
        self.assertTrue(t.boot().startswith(b'hook'))

    def test_a_kernel_that_takes_the_table_late_goes_on(self):
        t = self.tablet()
        with mock.patch.object(t, 'is_held', lambda by='blockdev': by == 'sgdisk'), mock.patch.object(tablet.time, 'sleep'):
            self.app(t, 'install', 'android-macos').run()
        self.assertTrue(t.boot().startswith(b'hook'))
        self.assertNotIn(('table-back',), t.log)

    def test_a_session_with_an_old_table_in_the_kernel_reads_it_again_or_stops(self):
        for busy in (True, False):
            with self.subTest(busy=busy):
                t = self.tablet()
                self.app(t, 'install', 'android-macos').run()
                start = next((t.root / 'sys/class/block').glob(f'sda{t.parts["macos_data"]["number"]}')) / 'start'
                start.write_text('48\n')
                log = list(t.log)
                app = self.app(t, 'reinstall-macos')
                with mock.patch.object(t, 'is_held', lambda by='blockdev': busy), mock.patch.object(tablet.time, 'sleep'):
                    if busy:
                        with self.assertRaises(Refusal) as stop:
                            app.run()
                        self.assertEqual((stop.exception.check, str(stop.exception)), ('kernel-table', tablet.STORAGE_IN_USE))
                        self.assertEqual(t.log, log)
                    else:
                        app.run()

    def with_foreign_partition(self, name):
        """An installed tablet with a partition of another tool behind userdata, and its number."""
        t = self.tablet()
        self.app(t, 'install', 'android-macos').run()
        data, number = t.parts['userdata'], max(p['number'] for p in t.parts.values()) + 1
        cut = data['last'] - (1 << 18)
        disks.Gpt(t.disk).sgdisk('--delete=34', f'--new=34:{data["first"]}:{cut}', f'--typecode=34:{data["kind"]}', '--change-name=34:userdata',
                                 f'--partition-guid=34:{data["guid"]}', f'--new={number}:{cut + 1}:{data["last"]}', f'--change-name={number}:{name}')
        t.table = None
        t.sysfs()
        return t, number

    def test_a_partition_with_a_chinese_name_does_not_stop_on_a_busy_disk(self):
        """The kernel shows other names than the table's, some with bytes that are no UTF-8, and cannot read the table again while the ESP
        or a cache is mounted."""
        for name in ('资料', '数据é盘', '一', 'mi_later data', '\U0001f4be'):
            for mode, change in (('update', True), ('reinstall-macos', False)):
                with self.subTest(name=name, mode=mode):
                    t, number = self.with_foreign_partition(name)
                    app = self.app(t, mode, **{'release': Release(t, version='0.3.0')} if change else {})
                    with mock.patch.object(t, 'is_held', lambda by='blockdev': True), mock.patch.object(tablet.time, 'sleep') as sleep:
                        app.run()
                    sleep.assert_not_called()
                    self.assertTrue(t.boot().startswith(b'hook'))
                    self.assertEqual(t.parts[name]['number'], number)

    def test_a_name_alone_stops_only_where_the_installer_writes(self):
        t, number = self.with_foreign_partition('资料')
        app = self.app(t, 'reinstall-macos')
        app.connect()

        def shown(at, name):
            t.sysfs()
            (t.root / f'sys/class/block/sda{at}/uevent').write_text(f'DEVNAME=sda{at}\nPARTN={at}\nPARTNAME={name}\n')
            return app.kernel_differs(app.table)
        userdata = t.parts['userdata']['number']
        self.assertEqual(shown(number, 'what sgdisk cannot print'), [])
        self.assertEqual(shown(number, 'userdata'), [str(number)])   # erase would find it by this name
        self.assertEqual(shown(userdata, 'older'), [str(userdata)])
        t.sysfs()
        (t.root / f'sys/class/block/sda{number}/start').write_text('48\n')
        self.assertEqual(app.kernel_differs(app.table), [str(number)])

    def test_a_mapping_still_read_is_tried_again_and_reported(self):
        for ends in (3, 99):
            with self.subTest(ends=ends), tempfile.TemporaryDirectory() as folder:
                node = Path(folder) / 'dev/mapper/stock-odm_a'
                node.parent.mkdir(parents=True)
                node.touch()
                tries = []

                class Reader(LocalSerial):
                    def run(self, command, **_):
                        # A real shell: what the command returns is the point.
                        tries.append(command)
                        tools = f'umount() {{ return 1; }}; dmsetup() {{ [ "$1" != remove ] || {{ [ {len(tries)} -ge {ends} ] && rm "{node}"; }}; }}; '
                        return super().run(tools + command, quiet=True)
                with mock.patch.object(stock_firmware.time, 'sleep'):
                    left = stock_firmware.release(Reader(folder))
                self.assertEqual((left, len(tries)), ([], 3) if ends == 3 else (['stock-odm_a'], stock_firmware.TRIES))

    def test_macos_starts_after_the_installer_where_hyperos_was_made_the_default(self):
        """The menu bar's default of Android sends every start to HyperOS, which cannot change it (W-425). The flag's byte here goes
        through the environment's `device` and bootflag.sh."""
        source, simple = tablet.REPO, tablet_files.Shell.simple
        default_android, flag_at = 0xE4, 73
        for mode, byte in (('install', 0), ('reinstall-macos', 0), ('update', 0xE4 | 2), ('restore-android', 0)):
            for state in ('writable', 'foreign', 'missing'):
                with self.subTest(mode, flag=state):
                    t = self.tablet()
                    if mode != 'install':
                        self.app(t, 'install', 'android-macos').run()
                    flag, board, device = (t.root / name for name in ('sdam', 'installer-board', 'device'))
                    first = 0x33 if state == 'foreign' else default_android
                    if state != 'missing':
                        flag.write_bytes(bytes(flag_at) + bytes([first]) + bytes(20))
                    board.write_text('')
                    device.write_text((source / 'tooling/installer/device').read_text().replace('/etc/installer-board', str(board))
                                      .replace('/opt/piano/src', str(source)))

                    def shell(files, words):
                        if words[:2] != ['installer-device', 'set-next-boot']:
                            return simple(files, words)
                        done = subprocess.run(['sh', device, *words[1:]], env={**os.environ, 'PIANO_BOOTFLAG_NVMEM': str(flag)},
                                              capture_output=True, text=True)
                        if done.returncode:
                            raise RuntimeError(done.stderr)
                        return done.stdout
                    release = {'release': Release(t, version='0.3.0')} if mode == 'update' else {}
                    app = self.app(t, mode, 'android-macos' if mode == 'install' else None, **release)
                    with mock.patch.object(tablet_files.Shell, 'simple', shell), mock.patch('builtins.print') as said:
                        app.run()
                    if state == 'missing':
                        self.assertFalse(flag.exists())
                    else:
                        self.assertEqual(flag.read_bytes()[flag_at], byte if state == 'writable' else first)
                    self.assertEqual('CHECK note boot-flag' in str(said.mock_calls), state != 'writable')
                    self.assertEqual(t.boot().startswith(b'hook'), mode != 'restore-android')

    def test_a_refusal_for_the_slot_names_its_check_and_what_it_saw(self):
        moves = 'ny update in Updater moves it to slot A'
        for line, layout, check, says in (
                (dict(active='a', android='updating', vab='merging:src_b'), 'android-macos', 'android-updating', 'has not finished a system update'),
                (dict(active='a', android='b'), 'android-macos', 'android-in-slot-b', moves),
                (dict(active='b', android='b'), 'macos', 'active-slot-b', moves),
                (dict(active='b', android='unknown'), 'android-macos', 'active-slot-b', moves)):
            t = self.tablet()
            t.slots, t.active_slot, t.changes = tablet_files.slots_line(t.triplet['vendor_boot_a'], **line), line['active'], 0
            with self.subTest(check=check), self.assertRaises(tablet.Refusal) as stopped:
                self.app(t, 'install', layout).run()
            self.assertEqual((stopped.exception.check, stopped.exception.seen['android'], t.changes), (check, line['android'], 0))
            self.assertIn(says, str(stopped.exception))

    def test_restoring_from_a_backup_whose_record_is_damaged_says_what_to_do(self):
        t = self.tablet()
        self.app(t, 'install', 'android-macos').run()
        (t.data('esp') / tablet.BACKUP / 'backup.json').write_bytes(bytes(300))
        before, t.log = (t.boot(), t.parts), []
        with self.assertRaisesRegex(tablet.Refusal, 'flash the official full HyperOS package') as stopped:
            self.app(t, 'restore-android').run()
        self.assertEqual((stopped.exception.check, t.log, t.boot(), t.parts), ('backup-record', [], *before))

    def test_archives_of_another_build_go_by_the_releases_list_all_together(self):
        assembly, page = tablet_files.assembly, self.folder / 'page'
        page.mkdir()
        names = ['kernel', 'kexts', 'setup']
        for name in names:
            (page / name).write_bytes(b'published ' + name.encode())
        published = {name: assembly.transfer.digest(page / name) for name in names}
        own = self.folder / 'own.sha256'
        own.write_text(f'{published["kernel"]}  kernel\n{"1" * 64}  kexts\n{published["setup"]}  setup\n')

        def release():
            return types.SimpleNamespace(source=page, sums=own, names=names, out=self.folder / 'out')
        for number, (listed, taken) in enumerate(((published, True), ({}, False), ({**published, 'setup': '2' * 64}, False),
                                                  ({'kexts': published['kexts']}, False))):
            with self.subTest(listed=listed), mock.patch.object(assembly.network, 'release_sums', lambda url: listed):
                cache, made = self.folder / f'cache-{number}', release()
                fetched = assembly.Progress(None, 'download', 0)
                if taken:
                    assembly.archives(made, cache, fetched)
                    self.assertEqual({name: (cache / name).read_bytes() for name in names}, {name: b'published ' + name.encode() for name in names})
                    self.assertEqual(assembly.parse_sha256sums(made.sums.read_text()), published)
                else:   # every file still has to be what a list says
                    with self.assertRaisesRegex(ValueError, 'SHA-256'):
                        assembly.archives(made, cache, fetched)


if __name__ == '__main__':
    unittest.main()
