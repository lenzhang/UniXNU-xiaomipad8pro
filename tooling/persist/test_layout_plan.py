#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only tests of layout_plan.py on synthetic stock tables of two disk sizes: the sizes a user chooses, the store in what macOS
gets, both raw copies of the table, and what an installation that keeps the other systems leaves alone."""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402
import layout_pad2 as pad  # noqa: E402
import layout_plan as plan  # noqa: E402
import unit_profile  # noqa: E402
import test_sku_storage as sku  # noqa: E402

B = common.LBA
DISKS = (124552192, 257933312)


class Plans(unittest.TestCase):
    def each(self):
        for blocks in DISKS:
            head, tail = sku.synthetic_stock(blocks, f'plan-{blocks}')
            with self.subTest(blocks=blocks):
                yield blocks, head, tail, plan.read_gpt(head, tail)

    def test_the_factory_table_of_the_model(self):
        for blocks, _, _, table in self.each():
            self.assertEqual(plan.validate(table), 'stock')
            shape = [(p.number, p.first, p.last, p.name, p.kind) for p in table.parts]
            self.assertEqual(shape, [(p.number, p.first, p.last, p.name, p.kind) for p in plan.factory(blocks).parts])

    def test_macos_gets_what_the_chosen_sizes_leave(self):
        for blocks, head, tail, table in self.each():
            for layout, systems in plan.LAYOUT_SYSTEMS.items():
                sizes = {s: n for s, n in dict(android=40, linux=50, shared=7).items() if s == 'shared' or s in systems}
                new = plan.plan(table, layout, sizes)
                self.assertEqual(plan.shares(new, layout), {**sizes, 'macos': plan.shares(new, layout)['macos']})
                macos = new.part('macos_data')
                self.assertNotEqual(macos.blocks % pad.GIB, 0)              # not cut down to whole GiB
                placed = sorted(new.parts, key=lambda p: p.first)
                self.assertLess(new.last - placed[-1].last, pad.TAIL_MIN + pad.ALIGN)
                self.assertGreaterEqual(new.last - placed[-1].first + 1, pad.TAIL_MIN)
                self.assertEqual(new.parts[:33], table.parts[:33])
                self.assertEqual(new.parts[33].guid, table.parts[33].guid)

    def test_the_store_is_the_largest_whole_mib_that_fits_and_where_the_driver_looks(self):
        for _, _, _, table in self.each():
            macos = plan.plan(table, 'android-macos').part('macos_data')
            first, pages = plan.pool(macos)
            window = common.store_blocks(pages)
            self.assertEqual(first, common.store_first(macos.last, window))
            self.assertGreaterEqual(first, macos.first + 1024)              # NativeUfs's room before a store on this partition
            self.assertLess(first - common.store_blocks(pages + 256) + window, macos.first + 1024)
            self.assertEqual(pages % 256, 0)                                # the volumes in it are laid out in whole MiB
            self.assertNotEqual(pages % pad.GIB, 0)

    def test_sizes_that_do_not_fit_are_named(self):
        table = plan.factory(DISKS[0])
        for layout, sizes, message in (('android-linux-macos', dict(linux=1), 'linux needs at least 24 GiB'),
                                       ('android-macos', dict(android=460), 'macOS needs at least 64 GiB'),
                                       ('android-macos', dict(linux=64), 'no size for linux'), ('ubuntu', {}, 'Unknown requested layout')):
            with self.assertRaisesRegex(ValueError, message):
                plan.plan(table, layout, sizes)

    def test_both_copies_are_rendered_and_read_back(self):
        for _, head, tail, table in self.each():
            new = plan.plan(table, 'android-linux-macos', dict(linux=48))
            new_head, new_tail = plan.render(new, head, tail)
            self.assertEqual(plan.read_gpt(new_head, new_tail), new)
            self.assertEqual(new_head[2 * B:2 * B + 33 * 128], head[2 * B:2 * B + 33 * 128])
            self.assertEqual((new_head[:B], new_tail[:B]), (head[:B], tail[:B]))
            self.assertEqual(plan.render(plan.stock(new), new_head, new_tail), (head, tail))     # and back to the factory's bytes
            for at in (B + 40, 2 * B + 34 * 128 + 40):                      # a header field, an entry
                torn = bytearray(new_head)
                torn[at] ^= 1
                with self.assertRaisesRegex(ValueError, 'damaged'):
                    plan.read_gpt(bytes(torn), new_tail)
            with self.assertRaisesRegex(ValueError, 'differ'):              # written half
                plan.read_gpt(head, new_tail)
            half_head, half_tail = new_head[:3 * B] + head[3 * B:], new_tail[:3 * B] + tail[3 * B:]
            for pair, whole in (((head, new_tail), table), ((head, half_tail), table), ((half_head, new_tail), new), ((new_head, half_tail), new)):
                self.assertEqual(plan.read_either(*pair), whole)            # the primary when it is whole, else the backup copy
            for wiped in (bytes(B), new_head[B:B + 32] + bytes(B - 32), new_head[B:B + 24] + b'\xff' * 16 + new_head[B + 40:2 * B]):
                self.assertEqual(plan.read_either(new_head[:B] + wiped + new_head[2 * B:], new_tail), new)
            with self.assertRaisesRegex(ValueError, 'both copies'):
                plan.read_either(half_head, half_tail)
            with self.assertRaisesRegex(ValueError, 'both copies'):
                plan.read_either(bytes(6 * B), bytes(5 * B))

    def test_the_guard_partition_moves_nothing_of_an_installed_table(self):
        for blocks, head, tail, table in self.each():
            spec = pad.default_spec(blocks)
            entries = pad.triple_os(spec)['entries']
            old = plan.replace(table, parts=table.parts[:33] + [plan.replace(table.parts[33], last=entries[0]['last'])] + [
                plan._made(table, e['number'], e['first'], e['blocks'], e['name']) for e in entries[1:]])
            old.parts[36] = plan.replace(old.parts[36], flags='0000000000000004', guid='11111111-2222-3333-4444-555555555555')
            new = plan.keep_partitions(old, 'android-linux-macos')
            self.assertEqual(new.parts[:-1], old.parts)
            guard, want = new.parts[-1], pad.nvram_entry(pad.triple_os(spec))
            self.assertEqual((guard.number, guard.name, guard.first, guard.last, guard.kind),
                             tuple(want[k] for k in ('number', 'name', 'first', 'last', 'type_guid')))
            self.assertEqual(guard.blocks * B, 8 << 20)
            self.assertIs(plan.keep_partitions(new, 'android-linux-macos'), new)
            command = plan.commands(old, new)
            self.assertEqual([w for w in command if w.startswith('--new')], [f'--new=39:{guard.first}:{guard.last}'])
            self.assertFalse([w for w in command if w.startswith('--delete')])
            with self.assertRaisesRegex(ValueError, 'has linux-macos'):
                plan.keep_partitions(old, 'android-macos')
            with self.assertRaisesRegex(ValueError, 'has stock'):
                plan.keep_partitions(table, 'android-macos')

    def test_another_table_is_refused(self):
        table = plan.factory(DISKS[0])
        kind = {True: plan.ALSO['bk07'], False: 'X'}   # bk07 has one of two types
        other = {fine: plan.replace(table, parts=[plan.replace(p, kind=kind[fine]) if p.name == 'bk07' else p for p in table.parts])
                 for fine in kind}
        self.assertEqual(plan.validate(other[True]), 'stock')
        with self.assertRaisesRegex(ValueError, 'Protected partition 24'):
            plan.validate(other[False])
        moved = plan.replace(table, parts=[plan.replace(p, last=p.last - 1) if p.name == 'rescue' else p for p in table.parts])
        with self.assertRaisesRegex(ValueError, 'Protected partition 32'):
            plan.validate(moved)
        extra = plan.replace(table, parts=table.parts + [plan.Partition(35, table.last, table.last, 'other', pad.LINUX_TYPE, 'X')])
        with self.assertRaisesRegex(ValueError, 'Overlapping'):
            plan.validate(extra)

    def test_a_profile_of_chosen_sizes_builds_the_planned_tables(self):
        """layout_pad2.py --layout, the unit profile loader and the GPT builder agree with the planner on every byte."""
        for blocks, head, tail, table in self.each():
            with tempfile.TemporaryDirectory() as folder:
                folder = Path(folder)
                path = folder / 'profile.json'
                subprocess.run([sys.executable, str(HERE / 'layout_pad2.py'), '--blocks', str(blocks), '--layout', 'android-linux-macos',
                                '--linux-gib', '40', '--json', str(path)], check=True, stdout=subprocess.DEVNULL)
                profile = json.loads(path.read_text())
                pins = sku.pins_of(head, tail)
                profile['stock_gpt'] = {'head_sha256': pins[0], 'tail_sha256': pins[1]}
                path.write_text(json.dumps(profile))
                layout = unit_profile.profile_of(path)
                self.assertEqual(layout.root_parts, ('linux_rootfs',))
                (folder / 'stock').mkdir()
                (folder / 'stock' / 'sda-gpt-head.bin').write_bytes(head)
                (folder / 'stock' / 'sda-gpt-tail.bin').write_bytes(tail)
                subprocess.run([sys.executable, str(HERE / 'build-gpt-pad2.py'), '--backup-dir', str(folder / 'stock'), '--profile',
                                str(path), '--out', str(folder / 'out')], check=True, stdout=subprocess.DEVNULL)
                new = plan.plan(table, 'android-linux-macos', dict(linux=40))
                self.assertEqual(plan.render(new, head, tail)[0], (folder / 'out/new-primary.bin').read_bytes())
                self.assertEqual(plan.render(new, head, tail)[1][B:], (folder / 'out/new-backup.bin').read_bytes())
                self.assertEqual((layout.data_store_lba, pad.seed_pages(layout.table)), plan.pool(new.part('macos_data')))

    def test_sgdisk_text(self):
        table = plan.plan(plan.factory(DISKS[0], 'AAAAAAAA-0000-4000-8000-000000000001'), 'android-macos')
        text = (f'Disk /dev/sda: {table.sectors} sectors, 475.1 GiB\nSector size (logical/physical): 4096/4096 bytes\n'
                f'Disk identifier (GUID): {table.guid}\nFirst usable sector is 6, last usable sector is {table.last}\n')
        text += ''.join(f'  {p.number}  {p.first}  {p.last}  1.0 GiB  8300  {p.name}\n' for p in table.parts)
        text += ''.join(f'Partition GUID code: {p.kind} (x)\nPartition unique GUID: {p.guid}\nAttribute flags: {p.flags}\n'
                        f"Partition name: '{p.name}'\n" for p in table.parts)
        self.assertEqual(plan.parse(text), table)


if __name__ == '__main__':
    unittest.main()
