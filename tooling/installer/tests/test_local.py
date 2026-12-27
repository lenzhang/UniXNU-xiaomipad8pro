#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The bootloader's partition commands done on the tablet, over a scratch tree in the shape of sysfs and /dev."""
from pathlib import Path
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

    def run(self, command, timeout=600, quiet=False):
        self.commands.append(command)
        if command.startswith('sgdisk -i '):
            return 'Partition GUID code: 0\nAttribute flags: ' + self.slots[int(command.split()[2])]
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

    def test_a_table_that_names_no_slot_or_both_is_refused(self):
        for slots in ({12: '0' * 16, 48: '0' * 16}, {12: SLOTS[12], 48: SLOTS[12]}):
            self.shell.slots = slots
            with self.assertRaisesRegex(RuntimeError, 'Active boot slots'):
                self.fastboot.active_slot()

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

    def test_a_partition_that_reads_back_differently_is_an_error(self):
        image, disk = self.root / 'image', self.root / 'dev/sdc12'
        image.write_bytes(b'boot')
        fsync = local.os.fsync

        def spoil(fd):
            fsync(fd)
            with disk.open('r+b') as other:
                other.write(b'bad!')
        with mock.patch.object(local.os, 'fsync', spoil), self.assertRaisesRegex(ValueError, 'reads back differently'):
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
