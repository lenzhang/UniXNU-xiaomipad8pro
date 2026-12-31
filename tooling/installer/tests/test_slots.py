#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 33dc48b079b14cae0fbaed21758069d8c376000a, tests/installer/test_slots.py.
# Changed: tooling/installer path, plus Piano's two-vbmeta layout (vbmeta + vbmeta_system without vbmeta_vendor) with HyperOS 4's
# mi_product; an update is pending only when misc says so.
"""Which slot holds the Android that starts, told from super, vbmeta and misc images made here as a system update leaves them."""
import hashlib
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock
import zlib

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE)]
import off_charge  # noqa: E402
import slots  # noqa: E402

PAGE = slots.PAGE
METADATA = 16 * PAGE
CHAINED = dict(vbmeta=('vendor_dlkm',), vbmeta_system=('system', 'product'), vbmeta_vendor=('vendor',))
# HyperOS 4 on this tablet. Its mi_product is one data block, which has no hash tree: the root digest is that block's own, and what
# follows it (the block a tree would start with) is error correction data.
ONE_BLOCK = 'mi_product'
PIANO = dict(vbmeta=('vendor_dlkm', 'vendor', ONE_BLOCK), vbmeta_system=('system', 'product'))
PARTITIONS = [name for names in CHAINED.values() for name in names] + [ONE_BLOCK]
# Each partition is one data block and one hash tree block, in two runs of super that both slots use.
FIRST = 64


def tree(version, name):
    return hashlib.sha256(f'{version} {name}'.encode()).digest() * (PAGE // 32)


def vbmeta(descriptors, flags=0):
    header = slots.AVB['AvbVBMetaHeader']()
    data = b''.join(bytes(d.encode()) for d in descriptors)
    header.descriptors_size, header.auxiliary_data_block_size, header.flags = len(data), len(data), flags
    return (bytes(header.encode()) + data).ljust(64 << 10, b'\0')


def hashtree(version, name):
    d = slots.AVB['AvbHashtreeDescriptor']()
    d.dm_verity_version, d.image_size, d.tree_offset, d.tree_size = 1, PAGE, PAGE, PAGE
    d.data_block_size = d.hash_block_size = PAGE
    d.fec_num_roots = d.fec_offset = d.fec_size = d.flags = 0
    d.hash_algorithm, d.partition_name, d.salt = 'sha256', name, name.encode()
    if name == ONE_BLOCK:
        d.tree_size = 0
    d.root_digest = hashlib.sha256(d.salt + (data(version, name) if name == ONE_BLOCK else tree(version, name))).digest()
    return d


def data(version, name):
    return (f'{version} {name}' if name == ONE_BLOCK else name).encode().ljust(PAGE, b'\0')


def vendor_boot(version):
    return f'vendor_boot {version}'.encode() * 100


def hash_descriptor(version):
    d = slots.AVB['AvbHashDescriptor']()
    d.image_size, d.hash_algorithm, d.partition_name, d.salt, d.flags = 1000, 'sha256', 'vendor_boot', b'salt', 0
    d.digest = hashlib.sha256(d.salt + vendor_boot(version)[:1000]).digest()
    return d


def metadata(slot, empty=False):
    """The liblp metadata of SLOT: a run of one block for the data and one elsewhere for the tree of each partition, or none (EMPTY)."""
    parts, runs = b'', b''
    for i, name in enumerate(PARTITIONS):
        parts += struct.pack('<36s4I', f'{name}_{slot}'.encode(), 4, 2 * i, 0 if empty else 2, 0)
        for block in (FIRST + i, FIRST + len(PARTITIONS) + i):
            runs += struct.pack('<QIQI', PAGE // 512, 0, block * PAGE // 512, 0)
    header = struct.pack('<IHHI', 0x414C5030, 10, 2, 256).ljust(80, b'\0')
    header += struct.pack('<12I', 0, len(PARTITIONS), 52, len(parts), 2 * len(PARTITIONS), 24, 0, 0, 48, 0, 0, 64)
    return (header.ljust(256, b'\0') + parts + runs).ljust(METADATA, b'\0')


def write_images(folder, a='1', b='2', written=None, flags=(0, 0), misc=(slots.NONE, 0), chained=PIANO, wanted=hash_descriptor, empty=''):
    """Images in FOLDER of a tablet whose vbmeta describe version A in slot A and B in slot B. WRITTEN is the version in super, of
    all partitions or of each; MISC the status and the source slot Android recorded; WANTED(version) vbmeta's descriptor of
    vendor_boot; EMPTY a slot without blocks in super, as the factory leaves B."""
    written = {name: written for name in PARTITIONS} if isinstance(written, str) else written
    for slot, version, flag in (('a', a, flags[0]), ('b', b, flags[1])):
        for image, names in chained.items():
            found = [hashtree(version, name) for name in names] + [wanted(version)] * (image == 'vbmeta')
            (folder / f'{image}_{slot}').write_bytes(vbmeta(found, flag if image == 'vbmeta' else 0))
    geometry = struct.pack('<II32sIII', 0x616C4467, 52, b'', METADATA, 3, PAGE).ljust(PAGE, b'\0')
    blocks = [data(written[name], name) for name in PARTITIONS] + [tree(written[name], name) for name in PARTITIONS]
    tables = b''.join(metadata(slot, slot == empty) for slot in 'ab')
    (folder / 'super').write_bytes((bytes(PAGE) + 2 * geometry + tables).ljust(FIRST * PAGE, b'\0') + b''.join(blocks))
    (folder / 'misc').write_bytes(bytes(32 << 10) + struct.pack('<BIBB', 2, 0x56740AB0, *misc) + bytes(57))
    return lambda name: folder / name


class Slots(unittest.TestCase):
    def tablet(self, *args, status=0, source=0, with_vbmeta_vendor=True, **kw):
        return write_images(Path(self.enterContext(tempfile.TemporaryDirectory())), *args, misc=(status, source),
                            chained=CHAINED if with_vbmeta_vendor else PIANO, **kw)

    def test_the_slot_whose_system_is_in_super(self):
        for active in 'ab':
            self.assertEqual(slots.android(self.tablet(written='1'), active), 'a')
            self.assertEqual(slots.android(self.tablet(written='2'), active), 'b')

    def test_piano_layout_without_vbmeta_vendor_detects_slot_a_and_b(self):
        for active in 'ab':
            self.assertEqual(slots.android(self.tablet(written='1', with_vbmeta_vendor=False), active), 'a')
            self.assertEqual(slots.android(self.tablet(written='2', with_vbmeta_vendor=False), active), 'b')

    def test_the_same_version_in_both_slots_starts_from_the_active_one(self):
        for active in 'ab':
            self.assertEqual(slots.android(self.tablet(a='1', b='1', written='1'), active), active)

    def test_two_whole_slots_of_different_versions_do_not_tell(self):
        path = self.tablet(a='1', b='1', written='1')
        with path('vbmeta_b').open('r+b') as image:
            image.seek(60 << 10)
            image.write(b'another version, in partitions that no vbmeta describes')
        self.assertEqual(slots.android(path, 'a'), 'unknown')

    def test_an_active_slot_without_verification_does_not_tell(self):
        self.assertEqual(slots.android(self.tablet(a='1', b='1', written='1', flags=(1, 0)), 'a'), 'unknown')

    def test_a_partition_that_fits_neither_slot_is_no_update_unless_misc_says_so(self):
        """Android records an update in misc before it needs userdata. What the hash trees do not explain is named, not refused."""
        for name in PIANO['vbmeta'] + PIANO['vbmeta_system']:
            written = dict.fromkeys(PARTITIONS, '1') | {name: '3'}
            for active in 'ab':
                self.assertEqual(slots.inspect(self.tablet(written=written, with_vbmeta_vendor=False), active), (
                    'unknown', f'vab=none whole=a:0,b:0 misfit=a:{name},b:vendor_dlkm+vendor+mi_product+system+product'))
            for source, active in ((0, 'b'), (1, 'a')):
                for status in (slots.SNAPSHOTTED, slots.MERGING):
                    path = self.tablet(written=written, with_vbmeta_vendor=False, status=status, source=source)
                    self.assertEqual(slots.android(path, active), 'updating')

    def test_feedback_46f8f264_stock_hyperos_4_is_in_slot_a(self):
        """The stock OS4.0.6.0 tablet that installer 1.3.1 refused with android=updating vab=none whole=a:0,b:0. Every HyperOS 4 has
        mi_product; B is empty as the factory leaves it, or holds what the update before this one overwrote."""
        salt, digest = ('4d2fb35350b06ec6e1731408c6d21ceee6c2c468255b6a06de792be3e6eb5a24',
                        '8d4f6517b7eab4d1fc3666f7927044e880b17f7537abe822ed66013b532fbe27')

        def wanted(version):
            d = hash_descriptor(version)
            d.image_size, d.salt, d.digest = 41750528, bytes.fromhex(salt), bytes.fromhex(digest)
            return d

        import tablet_files
        for empty, misfit in (('b', 'EMPTY'), ('', 'vendor_dlkm+vendor+mi_product+system+product')):
            t = tablet_files.Tablet(Path(self.enterContext(tempfile.TemporaryDirectory())) / 'tablet')
            write_images(t.root / 'dev/disk/by-partlabel', written='1', wanted=wanted, empty=empty)
            self.assertEqual(slots.report(tablet_files.Shell(t)),
                             f'SLOTS active=a android=a vendor_boot_a=41750528:{salt}:{digest} '
                             f'vab=none whole=a:1,b:0 misfit=a:-,b:{misfit}')

    def test_the_line_says_why_a_slot_is_not_whole(self):
        path = self.tablet(written='1', with_vbmeta_vendor=False)
        path('vbmeta_a').write_bytes(vbmeta([hashtree('1', name) for name in ('vendor', 'new part,x')]))
        self.assertEqual(slots.check(path, 'a'), (False, 'new_part_x.absent'))
        path('vbmeta_a').write_bytes(vbmeta([hashtree('1', 'vendor')], flags=2))
        self.assertEqual(slots.check(path, 'a'), (None, 'OFF'))
        path('vbmeta_a').write_bytes(vbmeta([]))
        path('vbmeta_system_a').write_bytes(vbmeta([]))
        self.assertEqual(slots.check(path, 'a'), (None, 'NOTREES'))
        path('super').write_bytes(b'')
        self.assertEqual(slots.check(path, 'b'), (None, 'UNREADABLE'))

    def test_misc_that_does_not_hold_the_record_is_not_shown_as_no_update(self):
        path = self.tablet(written='1')
        path('misc').write_bytes(bytes(64 << 10))
        self.assertEqual(slots.inspect(path, 'a')[1].split()[0], 'vab=norecord')
        for data in (b'', bytes(8 << 10)):
            path('misc').write_bytes(data)
            self.assertEqual(slots.inspect(path, 'a')[1].split()[0], 'vab=unreadable')
        path('misc').unlink()
        self.assertEqual(slots.inspect(path, 'a')[0], 'a')
        self.assertEqual(slots.inspect(path, 'a')[1].split()[0], 'vab=unreadable')

    def test_android_says_that_it_is_updating(self):
        """The partitions vbmeta does not describe can be merging still when every one it does describe is whole."""
        self.assertEqual(slots.android(self.tablet(written='1', status=slots.MERGING), 'a'), 'updating')
        # Made in slot B for slot A, which starts next; made in slot A, and slot A starts again without it.
        self.assertEqual(slots.android(self.tablet(written='2', status=slots.SNAPSHOTTED, source=1), 'a'), 'updating')
        self.assertEqual(slots.android(self.tablet(written='1', status=slots.SNAPSHOTTED, source=0), 'a'), 'a')

    def test_a_system_of_ones_own_is_not_taken_for_an_update(self):
        self.assertEqual(slots.android(self.tablet(written='mine', flags=(3, 0)), 'a'), 'unknown')
        path = self.tablet(written='mine')
        path('vbmeta_a').write_bytes(vbmeta([]))
        path('vbmeta_system_a').write_bytes(vbmeta([]))
        path('vbmeta_vendor_a').write_bytes(vbmeta([]))
        self.assertEqual(slots.android(path, 'a'), 'unknown')
        path('vbmeta_a').write_bytes(bytes(64 << 10))
        self.assertEqual(slots.android(path, 'a'), 'unknown')
        self.assertEqual(slots.wanted(path), '-')

    def test_what_vbmeta_a_wants_of_vendor_boot(self):
        want = slots.wanted(self.tablet(written='2'))
        with tempfile.NamedTemporaryFile() as image:
            for version, fits in (('1', True), ('2', False)):
                Path(image.name).write_bytes(vendor_boot(version) + b'footer')
                self.assertEqual(slots.goes_with(image.name, want), fits)
        self.assertEqual(slots.wanted(self.tablet(written='1', flags=(3, 0))), '-')

    def test_inspect_and_report_expose_vab_and_whole_tokens(self):
        partial = dict.fromkeys(PARTITIONS, '1') | {'vendor': '2'}
        merging, snapshotted = slots.MERGING, slots.SNAPSHOTTED
        for active, images, expected in (
                ('a', dict(written='1'), ('a', 'none', 'a:1,b:0')),
                ('a', dict(written='2'), ('b', 'none', 'a:0,b:1')),
                ('a', dict(written='1', status=merging, source=1), ('updating', 'merging:src_b', 'a:1,b:0')),
                ('a', dict(written=partial, status=merging, source=1), ('updating', 'merging:src_b', 'a:0,b:0')),
                ('a', dict(written='2', status=snapshotted, source=1), ('updating', 'snapshotted:src_b', 'a:0,b:1')),
                ('b', dict(written='1', status=snapshotted, source=0), ('updating', 'snapshotted:src_a', 'a:1,b:0')),
                ('a', dict(written='1', status=snapshotted, source=0), ('a', 'snapshotted:src_a', 'a:1,b:0')),
                ('a', dict(written='mine', flags=(3, 3)), ('unknown', 'none', 'a:-,b:-'))):
            android, tokens = slots.inspect(self.tablet(**images), active)
            found = dict(token.split('=') for token in tokens.split())
            self.assertEqual((android, found['vab'], found['whole']), expected)

        import tablet_files
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        t = tablet_files.Tablet(folder / 'tablet')
        src = self.tablet(written=partial, status=slots.MERGING, source=1, with_vbmeta_vendor=False)
        by_label = t.root / 'dev/disk/by-partlabel'
        for name in ('vbmeta_a', 'vbmeta_b', 'vbmeta_system_a', 'vbmeta_system_b', 'super', 'misc'):
            (by_label / name).write_bytes(src(name).read_bytes())
        line = slots.report(tablet_files.Shell(t))
        self.assertRegex(line, r'^SLOTS active=a android=updating vendor_boot_a=\S+ vab=merging:src_b whole=a:0,b:0 '
                               r'misfit=a:vendor,b:vendor_dlkm\+mi_product\+system\+product$')



class OffCharge(unittest.TestCase):
    """The number the storage driver needs to let HyperOS charge a tablet that is off: only with a whole HyperOS in slot A."""
    def build(self, change=None, boot='1', **kw):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        path = write_images(folder, **{'written': '1', **kw})
        path('vendor_boot_a').write_bytes(vendor_boot(boot))
        if change:
            change(path)
        shell = mock.Mock(path=lambda name: path(name.removeprefix('/dev/disk/by-partlabel/')))
        target = folder / 'work/off-charge'
        with mock.patch('builtins.print') as said:
            self.assertEqual(off_charge.build(shell, target), target)
        self.assertEqual('charging=HyperOS' in said.call_args.args[0], target.read_text() != '0\n')
        return target.read_text(), path

    def test_a_whole_hyperos_gives_the_checksum_of_slot_bs_table(self):
        text, path = self.build()
        with path('super').open('rb') as disk:
            disk.seek(3 * PAGE + METADATA)
            block = disk.read(PAGE)
        self.assertEqual(block[:4], struct.pack('<I', slots.HEADER_MAGIC))
        self.assertEqual(text, f'{zlib.crc32(block) & 0x7fffffff}\n')
        self.assertNotEqual(self.build(empty='b')[0], text)   # an update of HyperOS writes that table: another number
        with mock.patch.object(zlib, 'crc32', return_value=0x80000000):
            self.assertEqual(self.build()[0], '1\n')          # 0 means no

    def test_anything_less_is_no(self):
        def geometry(at, value):
            def change(path):
                with path('super').open('r+b') as disk:
                    for copy in (1, 2):
                        disk.seek(copy * PAGE + at)
                        disk.write(struct.pack('<I', value))
            return change
        for name, case in {
                'slot B holds the system': dict(written='2'), 'a system of the user': dict(flags=(2, 0)),
                'another vendor_boot': dict(boot='2'), 'no vendor_boot': dict(change=lambda path: path('vendor_boot_a').unlink()),
                'one slot': dict(change=geometry(44, 1)), 'no super': dict(change=lambda path: path('super').unlink()),
                'no vbmeta': dict(change=lambda path: path('vbmeta_a').write_bytes(bytes(PAGE)))}.items():
            with self.subTest(name):
                self.assertEqual(self.build(**case)[0], '0\n')


if __name__ == '__main__':
    unittest.main()
