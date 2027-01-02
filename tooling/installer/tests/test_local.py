#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The bootloader's partition commands done on the tablet, over a scratch tree in the shape of sysfs and /dev."""
import errno
import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import local  # noqa: E402

SLOTS = {12: '003F000000000000', 48: '0082000000000000'}


class Shell(local.LocalSerial):
    slots = SLOTS

    def __init__(self, root):
        super().__init__(root)
        self.commands = []
        self.esp_tree = None
        self.mount_fails = False

    def run(self, command, timeout=600, quiet=False):
        self.commands.append(command)
        if command.startswith('sgdisk -i '):
            return 'Partition GUID code: 0\nAttribute flags: ' + self.slots[int(command.split()[2])]
        if 'mount -t vfat -o ro /dev/sda35 /run/piano/esp-ro' in command:
            if self.mount_fails:
                raise RuntimeError('mount failed')
            target = self.path('/run/piano/esp-ro')
            target.mkdir(parents=True, exist_ok=True)
            if self.esp_tree and self.esp_tree.is_dir():
                shutil.copytree(self.esp_tree, target, dirs_exist_ok=True)
        elif command == 'umount /run/piano/esp-ro':
            shutil.rmtree(self.path('/run/piano/esp-ro'), ignore_errors=True)
            self.path('/run/piano/esp-ro').mkdir(parents=True, exist_ok=True)
        return ''


class Partitions(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.shell = Shell(self.root)
        (self.root / 'dev').mkdir()
        # A disk's nodes carry any name of a start: the names of partitions are what counts.
        for node, number, name in (('sdc12', 12, 'boot_a'), ('sdc48', 48, 'boot_b'), ('sda35', 35, 'esp')):
            place = self.root / 'sys/class/block' / node
            place.mkdir(parents=True)
            (place / 'uevent').write_text(f'MAJOR=8\nDEVNAME={node}\nDEVTYPE=partition\nPARTN={number}\nPARTNAME={name}\n')
            (place / 'size').write_text('16\n')
            (self.root / 'dev' / node).write_bytes(b'\xee' * 8192)
        (self.root / 'run/piano').mkdir(parents=True)
        (self.root / 'run/piano/abl-cmdline').write_text('quiet androidboot.serialno=0a1b2c androidboot.x=1\n')
        self.fastboot = local.LocalFastboot(self.shell, '/dev/disk/internal')

    def test_the_bootloaders_variables(self):
        self.assertEqual([self.fastboot.variable(n) for n in ('current-slot', 'serialno', 'partition-size:boot_a')], ['a', '0a1b2c', '0x2000'])
        with self.assertRaisesRegex(RuntimeError, 'battery-voltage'):
            self.fastboot.variable('battery-voltage')

    def test_serialno_recovers_when_uefi_starts_without_abl_bootargs(self):
        esp = self.root / 'esp-media'
        self.shell.esp_tree = esp
        for cmdline in ('', 'rdinit=/init piano.installer=1\n', 'androidboot.serialno=\n', None):
            path = self.root / 'run/piano/abl-cmdline'
            if cmdline is None:
                path.unlink(missing_ok=True)
            else:
                path.write_text(cmdline)

            # 1. ESP backup.json (mounted read-only and cleanly unmounted before connect() checks mounts).
            shutil.rmtree(esp, ignore_errors=True)
            backup = esp / 'EFI/UniXNU/Installer/backup/backup.json'
            state = esp / 'EFI/UniXNU/Installer/state.json'
            backup.parent.mkdir(parents=True, exist_ok=True)
            backup.write_text(json.dumps({'serial': 'deadbeef'}))
            state.write_text(json.dumps({'serial': 'cafebabe'}))
            self.shell.commands.clear()
            self.assertEqual(self.fastboot.variable('serialno'), 'deadbeef')
            self.assertEqual(self.shell.commands, [
                'mkdir -p /run/piano/esp-ro && mount -t vfat -o ro /dev/sda35 /run/piano/esp-ro',
                'umount /run/piano/esp-ro',
            ])
            self.assertFalse((self.root / 'run/piano/esp-ro').exists())

            # 2. ESP state.json when backup.json is absent or unreadable.
            backup.write_text('{broken json')
            self.assertEqual(self.fastboot.variable('serialno'), 'cafebabe')

        # 3. Direct ESP files in a scratch root (e.g. already mounted at /run/setup-esp or root tree).
        shutil.rmtree(esp, ignore_errors=True)
        mounted_state = self.root / 'run/setup-esp/EFI/UniXNU/Installer/state.json'
        mounted_state.parent.mkdir(parents=True, exist_ok=True)
        mounted_state.write_text(json.dumps({'serial': '11223344'}))
        self.shell.commands.clear()
        self.assertEqual(self.fastboot.variable('serialno'), '11223344')
        self.assertEqual(self.shell.commands, [])
        shutil.rmtree(self.root / 'run/setup-esp')

        # 4. Uninitialized or unmountable ESP falls back to /proc/device-tree/serial-number, then /sys/devices/soc0/serial_number.
        self.shell.mount_fails = True
        dt = self.root / 'proc/device-tree/serial-number'
        dt.parent.mkdir(parents=True, exist_ok=True)
        dt.write_bytes(b'aabbccdd\x00')
        self.assertEqual(self.fastboot.variable('serialno'), 'aabbccdd')
        dt.unlink()

        soc = self.root / 'sys/devices/soc0/serial_number'
        soc.parent.mkdir(parents=True, exist_ok=True)
        soc.write_text('42\n')
        self.assertEqual(self.fastboot.variable('serialno'), '0000002a')
        soc.write_text('0x0a1b2c3d\n')
        self.assertEqual(self.fastboot.variable('serialno'), '0a1b2c3d')
        soc.unlink()

        with self.assertRaisesRegex(RuntimeError, 'Missing fastboot variable serialno'):
            self.fastboot.variable('serialno')

    def test_a_partition_is_found_beside_one_whose_name_is_no_utf8(self):
        self.assertEqual([local.kernel_name(n) for n in ('esp', '资料', '数据é盘', 'a一b', '\x7f\x9f\xa0')], ['esp', 'D!', 'pn\xe9\xd8', 'a', '!!\xa0'])
        other = self.root / 'sys/class/block/sda1'   # the first that is read
        other.mkdir(parents=True, exist_ok=True)
        (other / 'uevent').write_bytes(b'DEVNAME=sda1\nPARTN=1\nPARTNAME=' + local.kernel_name('数据é盘').encode('latin-1') + b'\n')
        self.assertEqual(self.fastboot.active_slot(), 'a')

    def test_a_partition_is_found_while_a_mapping_goes_away(self):
        """touch.py ends with its mapping of Android's odm between the list of the block devices and their reading (tablet 1, 2027-01-02)."""
        read = local.read_uevent
        for error in (FileNotFoundError(errno.ENOENT, 'gone'), OSError(errno.ENODEV, 'gone while it was open')):
            mapping = self.root / 'sys/class/block/dm-0'
            mapping.mkdir(parents=True, exist_ok=True)
            (mapping / 'uevent').write_text('DEVNAME=dm-0\nDEVTYPE=disk\n')
            seen = []

            def gone(place):
                if place.name == 'dm-0':
                    seen.append(place)
                    raise error
                return read(place)
            with mock.patch.object(local, 'read_uevent', gone):
                self.assertEqual(self.fastboot.sysfs('esp').name, 'sda35')
            self.assertTrue(seen)

    def test_a_table_that_names_no_slot_or_both_is_refused(self):
        for slots in ({12: '0' * 16, 48: '0' * 16}, {12: SLOTS[12], 48: SLOTS[12]}):
            self.shell.slots = slots
            with self.assertRaisesRegex(ValueError, 'Active boot slots.*start HyperOS normally once') as stopped:
                self.fastboot.active_slot()
            self.assertNotIn('--set-active', str(stopped.exception))   # Android may be whole in the other slot only
        # The bootloader told the kernel which slot it started: no reason to stop.
        cmdline = self.root / 'run/piano/abl-cmdline'
        cmdline.parent.mkdir(parents=True, exist_ok=True)
        cmdline.write_text('rdinit=/init androidboot.slot_suffix=_a\n')
        self.assertEqual(self.fastboot.active_slot(), 'a')

    def test_a_flashed_partition_holds_the_image(self):
        image = self.root / 'image'
        image.write_bytes(b'boot' * 1000)
        self.fastboot.flash('boot_a', image)
        self.assertEqual((self.root / 'dev/sdc12').read_bytes(), b'boot' * 1000 + b'\xee' * 4192)
        self.assertEqual(self.shell.commands, ['blockdev --setrw /dev/sdc && blockdev --setrw /dev/sdc12'])
        self.assertEqual((self.root / 'dev/sdc48').read_bytes(), b'\xee' * 8192)

    def test_an_image_that_does_not_fit_writes_nothing(self):
        image = self.root / 'image'
        image.write_bytes(bytes(8193))
        with self.assertRaisesRegex(ValueError, 'does not fit'):
            self.fastboot.flash('boot_a', image)
        self.assertEqual((self.root / 'dev/sdc12').read_bytes(), b'\xee' * 8192)

    def test_what_a_partition_gives_back_wrong_is_written_again(self):
        image, disk = self.root / 'image', self.root / 'dev/sdc12'
        image.write_bytes(b'a boot image')
        fsync, pwrite = local.os.fsync, local.os.pwrite
        for times in (0, 1, 3, 1000):
            faults, written = iter(range(times)), []

            def spoil(fd):
                fsync(fd)
                if next(faults, None) is not None:
                    with disk.open('r+b') as other:
                        other.seek(4)
                        other.write(b'bad!')
            with self.subTest(times=times), mock.patch.object(local, 'CHUNK', 4), mock.patch.object(local.os, 'fsync', spoil), \
                    mock.patch.object(local.os, 'pwrite', lambda fd, data, at: written.append(at) or pwrite(fd, data, at)):
                if times < 1000:
                    self.fastboot.flash('boot_a', image)
                    self.assertEqual(disk.read_bytes()[:12], b'a boot image')
                    self.assertEqual(written, [0, 4, 8] + [4] * times)
                else:
                    with self.assertRaisesRegex(ValueError, 'keeps returning wrong data'):
                        self.fastboot.flash('boot_a', image)

    def test_erasing_discards_the_partition_alone(self):
        self.fastboot.erase('esp')
        self.assertEqual(self.shell.commands, ['blockdev --setrw /dev/sda && blockdev --setrw /dev/sda35', 'blkdiscard /dev/sda35'])
        with self.assertRaisesRegex(ValueError, 'No partition named userdata'):
            self.fastboot.erase('userdata')


class Commands(unittest.TestCase):
    def test_a_failed_command_says_what_it_printed(self):
        shell = local.LocalSerial()
        with mock.patch('builtins.print'):
            self.assertEqual(shell.run('echo done'), 'done')
            with self.assertRaisesRegex(RuntimeError, 'the reason'):
                shell.run('echo the reason >&2; false')


if __name__ == '__main__':
    unittest.main()
