#!/usr/bin/env python3
"""Build the production NVRAM codec, fault model and image tool, then exercise a sparse offline LUN 0 fixture."""
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

import common
import nvram_path_b as path_b

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tooling/adt'))
import boot_args  # noqa: E402

BLOCK = 4096
DISK_BLOCKS = 332000
DATA_FIRST, STORE_FIRST, PAGES = 40000, 50000, 4096
DATA_LAST = STORE_FIRST + common.store_blocks(PAGES) + 1024 * 256 - 1
NVRAM_FIRST = DATA_LAST + 1 - 288 * 256 - 8
ESP = uuid.UUID(common.ESP_TYPE)
LINUX = uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4')
APFS = uuid.UUID('7c3457ef-0000-11aa-aa11-00306543ecac')
TEST_UUID = uuid.UUID('01234567-89ab-4cde-8fab-0123456789ab')
SEED = bytes(range(32))
TOOL = None
EFI = None


def read_at(path, lba, count):
    with path.open('rb') as stream:
        stream.seek(lba * BLOCK)
        return stream.read(count * BLOCK)


def write_at(path, lba, content):
    with path.open('r+b') as stream:
        stream.seek(lba * BLOCK)
        stream.write(content)


def disk_image(path, *, type_guid=LINUX, overlap=False, disk_id=TEST_UUID, generation=7,
               backup_disagrees=False, no_bind=False, partition=36, esp_first=4000, esp_last=16000,
               disk_blocks=DISK_BLOCKS):
    with path.open('wb') as stream:
        stream.truncate(disk_blocks * BLOCK)
    entries = bytearray(128 * 128)
    rows = [(1, LINUX, 100, 150, 'boot_a'), (2, APFS, 155, 192, 'apfs'),
            (35, ESP, esp_first, esp_last, 'esp'), (partition, type_guid, DATA_FIRST, DATA_LAST, 'macos_data')]
    if overlap:
        rows.append((39, LINUX, NVRAM_FIRST + 2, NVRAM_FIRST + 5, 'foreign'))
    for number, kind, first, last, label in rows:
        ident = uuid.uuid5(disk_id, label)
        off = (number - 1) * 128
        struct.pack_into('<16s16sQQQ', entries, off, kind.bytes_le, ident.bytes_le, first, last, 0)
        entries[off+56:off+56+2*len(label)] = label.encode('utf-16-le')

    for at, other, array in ((1, disk_blocks - 1, 2), (disk_blocks - 1, 1, disk_blocks - 5)):
        table = bytearray(entries)
        if backup_disagrees and at != 1:
            table[127] = 1
        header = bytearray(BLOCK)
        struct.pack_into('<8sIIIIQQQQ16sQIII', header, 0, b'EFI PART', 0x10000, 92, 0, 0, at, other, 6,
                         disk_blocks - 6, disk_id.bytes_le, array, 128, 128, zlib.crc32(table))
        struct.pack_into('<I', header, 16, zlib.crc32(header[:92]))
        write_at(path, at, header)
        write_at(path, array, table)
    write_at(path, STORE_FIRST, common.store_header_block(PAGES, SEED.hex(), generation,
                                                         bound_lba=None if no_bind else STORE_FIRST))


class PathB(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='nvram-b-', dir=ROOT / 'out')
        self.addCleanup(self.temp.cleanup)
        self.dir = Path(self.temp.name)
        self.disk = self.dir / 'lun0.img'
        self.binding, self.region = self.dir / 'binding.bin', self.dir / 'region.bin'

    def tool(self, step, *, check=True, disk=None, partition=36, anchor=STORE_FIRST):
        return subprocess.run([str(TOOL), step, str(disk or self.disk), str(partition), str(anchor),
                               str(self.binding), str(self.region)], check=check, capture_output=True, text=True)

    def test_offline_round_trip_and_exact_aperture(self):
        disk_image(self.disk)
        marker = b'\x5a' * BLOCK
        guard = (0, 1, 2, 100, 155, 4000, STORE_FIRST - 1, STORE_FIRST, STORE_FIRST + 1,
                 NVRAM_FIRST - 1, NVRAM_FIRST + 8, DATA_LAST, DISK_BLOCKS-5, DISK_BLOCKS-1)
        for block in (0, 100, 155, 4000, STORE_FIRST - 1, STORE_FIRST + 1, NVRAM_FIRST - 1, NVRAM_FIRST + 8, DATA_LAST):
            write_at(self.disk, block, marker)
        before = {block: read_at(self.disk, block, 1) for block in guard}
        self.assertIn(f'LBA {NVRAM_FIRST}, 8 blocks', self.tool('prepare').stdout)
        self.assertEqual(read_at(self.disk, NVRAM_FIRST, 8), bytes(32768))
        self.tool('install')
        self.assertEqual(read_at(self.disk, NVRAM_FIRST, 8), self.region.read_bytes())
        self.assertEqual(before, {block: read_at(self.disk, block, 1) for block in guard})
        self.assertIn('Already provisioned', self.tool('install').stdout)
        bind, data = self.binding.read_bytes(), self.region.read_bytes()
        self.binding.unlink()
        self.region.unlink()
        self.tool('capture')
        self.assertEqual((self.binding.read_bytes(), self.region.read_bytes()), (bind, data))
        self.assertEqual(len(bind), 96)
        self.assertEqual(struct.unpack_from('<QQI', bind, 72), (STORE_FIRST, PAGES, 7))

    def test_both_gpt_copies_and_owner_aperture_required(self):
        for changes in ({'type_guid': APFS}, {'overlap': True}, {'backup_disagrees': True}, {'no_bind': True}):
            with self.subTest(**changes):
                disk_image(self.disk, **changes)
                self.assertNotEqual(self.tool('prepare', check=False).returncode, 0)
                self.assertFalse(self.binding.exists())
        disk_image(self.disk, partition=12)
        self.assertNotEqual(self.tool('prepare', check=False, partition=12).returncode, 0)

    def test_foreign_unit_or_generation(self):
        disk_image(self.disk)
        self.tool('prepare')
        for changes in ({'disk_id': uuid.uuid5(TEST_UUID, 'another owner')}, {'generation': 8}):
            with self.subTest(**changes):
                other = self.dir / 'other.img'
                disk_image(other, **changes)
                self.assertNotEqual(self.tool('install', check=False, disk=other).returncode, 0)
                self.assertEqual(read_at(other, NVRAM_FIRST, 8), bytes(32768))

    def test_occupied_and_unprovisioned(self):
        disk_image(self.disk)
        self.assertNotEqual(self.tool('capture', check=False).returncode, 0)
        self.tool('prepare')
        write_at(self.disk, NVRAM_FIRST + 7, b'foreign data')
        self.assertNotEqual(self.tool('install', check=False).returncode, 0)
        self.assertTrue(read_at(self.disk, NVRAM_FIRST + 7, 1).startswith(b'foreign data'))
        alias = self.dir / 'alias'
        alias.symlink_to(self.disk)
        self.assertNotEqual(self.tool('install', check=False, disk=alias).returncode, 0)

    def test_leftover_bytes_without_a_slot_header_are_never_prepared_over(self):
        # A kit that initializes an unformatted tail may do so only by zeroing its
        # own temporary copy. The tool itself refuses every occupied extent,
        # whether or not a slot opens with the format header.
        disk_image(self.disk)
        raw = random.Random(0xFBE).randbytes(32768)
        for name, aperture in (('leftover', raw), ('bare-header', b'PNVRSLT1' + raw[8:])):
            with self.subTest(aperture=name):
                write_at(self.disk, NVRAM_FIRST, aperture)
                captured = self.tool('capture', check=False)
                self.assertEqual((captured.returncode, captured.stderr.strip()),
                                 (1, 'NVRAM image: no committed slot for this binding'))
                prepared = self.tool('prepare', check=False)
                self.assertEqual((prepared.returncode, prepared.stderr.strip()),
                                 (1, 'NVRAM image: the reserved extent is occupied'))
                self.assertEqual((self.binding.exists(), self.region.exists()), (False, False))
                self.assertEqual(read_at(self.disk, NVRAM_FIRST, 8), aperture)

    def test_production_efi_adapter(self):
        disk_image(self.disk)
        self.tool('prepare')
        self.tool('install')
        subprocess.run([str(EFI), str(self.disk), str(self.binding), str(NVRAM_FIRST)], check=True)

    def test_two_corrupt_slots_cannot_capture(self):
        disk_image(self.disk)
        self.tool('prepare')
        self.tool('install')
        write_at(self.disk, NVRAM_FIRST + 1, b'bad')
        write_at(self.disk, NVRAM_FIRST + 5, b'bad')
        self.binding.unlink()
        self.region.unlink()
        self.assertNotEqual(self.tool('capture', check=False).returncode, 0)

    def test_binding_survives_esp_rebuild_and_supports_rollback(self):
        disk_image(self.disk)
        self.tool('prepare')
        root = [[['name', 2, b'/\0', None]], [
            [[['name', 7, b'chosen\0', None],
              ['nvram-bank-size', 4, struct.pack('<I', 8192), None],
              ['nvram-bank-count', 4, struct.pack('<I', 1), None],
              ['nvram-proxy-data', 8192, bytes(8192), None],
              ['unknown-meta', 3, b'new', None]], []]]]
        adt = boot_args.serialize(root)
        kc = self.dir / 'kc'
        kc.write_bytes(path_b.KC_MARKER)
        seed = {'pages': PAGES, 'identity_sha256': SEED.hex()}
        store = {'partition': 'macos_data', 'first_lba': STORE_FIRST}
        args = ['native-ufs-root=1', 'native-ufs-pool-only=1', 'data-persist=2']
        new, record = path_b.stage(boot_args, adt, self.binding, seed, store, args, kc)
        props = {p[0]: p[2] for p in boot_args.chosen(boot_args.load(new))[0]}
        self.assertEqual(props[path_b.PROP], self.binding.read_bytes() + bytes(24))
        self.assertEqual(props['unknown-meta'], b'new')
        self.assertEqual(record['data_first_lba'], STORE_FIRST)
        self.assertEqual(path_b.stage(boot_args, adt, None, seed, store, args, kc, prior=new), (new, record))
        alternate, alternate_record = path_b.stage(boot_args, adt, None,
                                                     dict(seed, identity_sha256='a' * 64), store, args, kc, prior=new)
        self.assertTrue(alternate_record['requires_self_contained_data'])
        alt_props = {p[0]: p[2] for p in boot_args.chosen(boot_args.load(alternate))[0]}
        self.assertEqual(alt_props[path_b.PROP][-1], 1)
        self.assertEqual(path_b.stage(boot_args, new, None, seed, store, args, b'old KC'), (adt, None))
        for changed in (['data-persist=0'], ['data-persist=1'], ['data-persist=1'] + args,
                        args + ['sheng-data-reset=1'], args + ['native-ufs-root-part=linux_rootfs'],
                        args + ['data-store-part=linux_data'], args + ['data-store-lba=123'],
                        args + ['data-store-replace']):
            self.assertEqual(path_b.stage(boot_args, new, None, seed, store, changed, kc), (adt, None))
            with self.assertRaises(SystemExit):
                path_b.stage(boot_args, adt, self.binding, seed, store, changed, kc)


if __name__ == '__main__':
    (ROOT / 'out').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='nvram-build-', dir=ROOT / 'out') as tmp:
        tools = Path(tmp)
        cc = [os.environ.get('CC', 'clang'), '-std=c11', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
              '-Wall', '-Wextra', '-Werror',
              '-I', str(ROOT / 'package/include')]
        tests = tools / 'path-b-tests'
        subprocess.run([*cc, '-I', str(ROOT / 'firmware/nvram'),
                        str(ROOT / 'firmware/nvram/test/path-b.c'), '-o', str(tests)], check=True)
        subprocess.run([str(tests)], check=True)
        # The stand-in services in efi.c implement the interfaces used by
        # the production adapter, without an external UEFI checkout.
        for header in ('Library/DevicePathLib.h', 'Protocol/BlockIo.h', 'Protocol/DevicePath.h'):
            path = tools / header
            path.parent.mkdir(exist_ok=True)
            path.touch()
        EFI = tools / 'efi-tests'
        subprocess.run([*cc, '-I', str(tools),
                        '-I', str(ROOT / 'firmware/nvram'), str(ROOT / 'firmware/nvram/test/efi.c'),
                        '-o', str(EFI)], check=True)
        TOOL = tools / 'image'
        subprocess.run([*cc, str(ROOT / 'tooling/persist/nvram-path-b-image.c'), '-o', str(TOOL)], check=True)
        unittest.main()
