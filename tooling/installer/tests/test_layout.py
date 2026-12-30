# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The layouts the installer offers on a file-backed disk with this model's factory table, through the sgdisk commands it runs."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import disks  # noqa: E402
import layout  # noqa: E402
from board import layout_pad2 as pad  # noqa: E402

GIB = pad.GIB


class Layouts(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.disk = disks.factory_disk(Path(folder.name) / 'disk.img')

    def table(self):
        return layout.parse(disks.report(self.disk))

    def apply(self, name, sizes=None):
        old = self.table()
        new = layout.plan(old, name, sizes)
        disks.Gpt(self.disk).sgdisk(*layout.commands(old, new)[1:-1])
        self.assertEqual(self.table(), new)
        return new

    def test_every_layout_is_written_and_recognised(self):
        kinds = {
            'macos': 'macos',
            'android-macos': 'macos',
            'windows-macos': 'windows-macos',
            'android-windows-macos': 'windows-macos',
            'linux-macos': 'linux-macos',
            'android-linux-macos': 'linux-macos',
            'windows-linux-macos': 'windows-linux-macos',
            'android-windows-linux-macos': 'windows-linux-macos',
        }
        self.assertEqual(set(kinds), set(layout.LAYOUTS))
        self.assertEqual(layout.validate(self.table()), 'stock')
        for name, kind in kinds.items():
            with self.subTest(name):
                new = self.apply(name)
                self.assertEqual(layout.validate(new), kind)
                want_tail = ['userdata', 'esp', 'macos_data',
                             *(['windows_data'] if 'windows' in name else []),
                             *(['linux_rootfs'] if 'linux' in name else []),
                             'macos_nvram']
                self.assertEqual([p.name for p in new.parts[33:]], want_tail)
                if 'windows' in name:
                    self.assertEqual(new.part('windows_data').kind, 'EBD0A0A2-B9E5-4433-87C0-68B6B72699C7')
                self.assertEqual(new.parts[:33], layout.stock(new).parts[:33])
                first, pages = layout.pool(new.part('macos_data'))
                macos = new.part('macos_data')
                self.assertGreaterEqual(first, macos.first)
                self.assertLessEqual(first + pad.window_blocks(pages // GIB) + pad.STORE_RESERVE - 1, macos.last)

    def test_all_eight_layouts_across_measured_capacities(self):
        for blocks, (label, _) in sorted(pad.MEASURED.items()):
            disk = self.disk.with_name(f'disk-{label}.img')
            disks.factory_disk(disk, blocks=blocks)
            base = layout.parse(disks.report(disk))
            for name in layout.LAYOUTS:
                with self.subTest(capacity=label, layout=name):
                    new = layout.plan(base, name)
                    got = layout.shares(new, name)
                    self.assertGreaterEqual(got['macos'], layout.LEAST_GIB['macos'])
                    self.assertEqual(list(got)[-1], 'macos')
                    want_kind = '-'.join(s for s in ('windows', 'linux', 'macos') if s in layout.LAYOUT_SYSTEMS[name])
                    self.assertEqual(layout.validate(new), want_kind)
                    if 'windows' in name:
                        self.assertEqual(new.part('windows_data').kind, 'EBD0A0A2-B9E5-4433-87C0-68B6B72699C7')
                        self.assertEqual(got['windows'], 48 if label == '256GB' else 64)
                    self.assertEqual(layout.pool(new.part('macos_data'))[1] % 256, 0)

    def test_the_store_is_whole_mib(self):
        """The volumes in the store are laid out in whole MiB (tooling/persist/volumes/system_disk.py geometry), which is asked only
        after the partitions are erased."""
        for name in layout.LAYOUTS:
            for shared in (1, 3, 8):
                new = layout.plan(self.table(), name, dict(shared=shared))
                self.assertEqual(layout.pool(new.part('macos_data'))[1] % 256, 0)

    def test_back_to_the_factory_table(self):
        before = self.table()
        self.apply('android-linux-macos')
        old = self.table()
        disks.Gpt(self.disk).sgdisk(*layout.commands(old, layout.stock(old))[1:-1])
        self.assertEqual([(p.first, p.last, p.name, p.kind) for p in self.table().parts],
                         [(p.first, p.last, p.name, p.kind) for p in before.parts])

    def test_an_older_table_gets_the_boot_guards_partition(self):
        whole = self.apply('android-linux-macos')
        disks.Gpt(self.disk).sgdisk(f'--delete={whole.parts[-1].number}')
        old = self.table()
        self.assertEqual(layout.validate(old), 'linux-macos')
        new = layout.with_nvram(old)
        self.assertEqual((new, layout.with_nvram(new)), (whole, whole))
        self.assertEqual(len([word for word in layout.commands(old, new) if word.startswith(('--delete', '--new'))]), 1)

    def test_a_table_whose_entries_are_not_in_disk_order(self):
        new = self.apply('android-macos')
        parts = {p.name: p for p in new.parts}
        a, b = parts['esp'], parts['macos_data']
        swapped = [layout.replace(b, number=a.number) if p is a else layout.replace(a, number=b.number) if p is b else p for p in new.parts]
        table = layout.replace(new, parts=swapped)
        self.assertEqual(layout.validate(table), 'macos')
        self.assertIs(layout.with_nvram(table), table)

    def test_sizes_the_user_chose_and_legacy_shared_table_compatibility(self):
        # Fresh v1.2.0 layouts have no shared_data by default and give all reclaimed space to macOS.
        fresh = self.apply('android-windows-linux-macos', dict(android=64, windows=48, linux=64))
        fresh_made = layout.shares(fresh, 'android-windows-linux-macos')
        self.assertNotIn('shared', fresh_made)
        self.assertFalse(fresh.has(layout.SHARED_NAME))
        self.assertEqual((fresh_made['android'], fresh_made['windows'], fresh_made['linux']), (64, 48, 64))

        # Legacy v1.0.0 / v1.1.0 tables that already carry shared_data still validate and report 'shared' in shares().
        new = self.apply('android-windows-linux-macos', dict(android=64, windows=48, linux=64, shared=8))
        self.assertEqual(layout.validate(new), 'windows-linux-macos')
        made = layout.shares(new, 'android-windows-linux-macos')
        self.assertEqual((made['android'], made['windows'], made['linux'], made['shared']), (64, 48, 64, 8))
        for sizes, message in ((dict(windows=16), 'windows needs at least'),
                               (dict(linux=1), 'linux needs at least'),
                               (dict(android=460), 'macOS needs at least')):
            with self.assertRaisesRegex(ValueError, message):
                layout.plan(new, 'android-windows-linux-macos', sizes)

    def test_the_other_type_bk07_has_on_some_tablets(self):
        table = self.table()
        bk07 = table.part('bk07')
        for changed, fine in ((layout.replace(bk07, kind=layout.board.ALSO['bk07']), True), (layout.replace(bk07, kind='X'), True),
                              (layout.replace(bk07, kind=layout.board.ALSO['bk07'], last=bk07.last - 1), False)):
            other = layout.replace(table, parts=[changed if p is bk07 else p for p in table.parts])
            if fine:
                self.assertEqual(layout.validate(other), 'stock')
            else:
                with self.assertRaisesRegex(ValueError, 'Protected partition 24'):
                    layout.validate(other)

    def test_a_table_that_is_not_this_tablets_is_refused(self):
        table = disks.Gpt(self.disk)
        table.sgdisk('--change-name=20:other')
        with self.assertRaisesRegex(ValueError, 'Protected partition 20'):
            layout.validate(self.table())

    def test_installed_windows_partitions_are_recognised_and_measured(self):
        planned = self.apply('android-windows-linux-macos')
        win = planned.part('windows_data')
        msr_blocks = 16 * layout.MIB // layout.SECTOR
        winre_blocks = 496 * layout.MIB // layout.SECTOR
        for with_winre, winre_type in ((False, None), (True, layout.WINDOWS_WINRE_TYPE), (True, layout.WINDOWS_TYPE)):
            with self.subTest(with_winre=with_winre, winre_type=winre_type):
                c_blocks = (win.last - win.first + 1) - msr_blocks - (winre_blocks if with_winre else 0)
                split_parts = []
                for p in planned.parts:
                    if p.name != 'windows_data':
                        split_parts.append(p)
                        continue
                    msr = layout.made(planned, 0, win.first, msr_blocks, layout.WINDOWS_MSR_NAME)
                    c_part = layout.made(planned, 0, msr.last + 1, c_blocks, layout.WINDOWS_C_NAME)
                    split_parts.extend([msr, c_part])
                    if with_winre:
                        winre = layout.replace(layout.made(planned, 0, c_part.last + 1, winre_blocks, layout.WINDOWS_WINRE_NAME),
                                               kind=winre_type)
                        split_parts.append(winre)
                numbered = [layout.replace(p, number=i) for i, p in enumerate(split_parts, 1)]
                split = layout.replace(planned, parts=numbered)
                self.assertEqual(layout.validate(split), 'windows-linux-macos')
                self.assertTrue(split.has(layout.WINDOWS_MSR_NAME) and split.has(layout.WINDOWS_C_NAME))
                if with_winre:
                    self.assertTrue(split.has(layout.WINDOWS_WINRE_NAME))
                self.assertEqual(layout.shares(split, 'android-windows-linux-macos')['windows'], 64)
                self.assertEqual(layout.with_nvram(split), split)
                without_nvram = layout.replace(split, parts=split.parts[:-1])
                self.assertEqual(layout.validate(without_nvram), 'windows-linux-macos')
                added = layout.with_nvram(without_nvram)
                self.assertEqual(added.parts[:-1], without_nvram.parts)
                self.assertTrue(added.has(layout.NVRAM_NAME))

        # Incomplete or conflicting Windows partitions endanger nothing: an update leaves them, an installation replaces them.
        msr_only = [layout.replace(p, name=layout.WINDOWS_MSR_NAME, kind=layout.WINDOWS_MSR_TYPE)
                    if p.name == 'windows_data' else p for p in planned.parts]
        c_only = [layout.replace(p, name=layout.WINDOWS_C_NAME, kind=layout.WINDOWS_TYPE)
                  if p.name == 'windows_data' else p for p in planned.parts]
        winre_only = [layout.replace(p, name=layout.WINDOWS_WINRE_NAME, kind=layout.WINDOWS_WINRE_TYPE)
                      if p.name == 'windows_data' else p for p in planned.parts]
        for bad_parts in (msr_only, c_only, winre_only):
            with mock.patch('builtins.print') as log:
                self.assertEqual(layout.validate(layout.replace(planned, parts=bad_parts)), 'windows-linux-macos')
            self.assertIn('CHECK note windows-partitions', log.call_args.args[0])
        both = [p for p in planned.parts if p.name != 'macos_nvram']
        extra_msr = layout.made(planned, len(both) + 1, planned.parts[-1].first, msr_blocks, layout.WINDOWS_MSR_NAME)
        extra_c = layout.made(planned, len(both) + 2, extra_msr.last + 1, msr_blocks, layout.WINDOWS_C_NAME)
        with mock.patch('builtins.print'):
            self.assertEqual(layout.validate(layout.replace(planned, parts=[*both, extra_msr, extra_c])), 'windows-linux-macos')

    def test_partitions_nobody_here_knows_do_not_stop_an_installation(self):
        """Another tool's partitions: names with a space, an apostrophe, the same twice, none, a numbering with gaps, other types."""
        planned = self.apply('android-macos')
        gpt, first = disks.Gpt(self.disk), planned.part('macos_data').first
        mib = 1 << 8
        gpt.sgdisk('--delete=36', '--delete=37', *(word for number, name in (
            (37, 'Basic data partition'), (38, 'Basic data partition'), (40, "a user's very long partition name"), (44, ''))
            for word in (f'--new={number}:{first + number * mib}:{first + number * mib + mib - 1}', f'--change-name={number}:{name}')))
        table = self.table()
        self.assertEqual([p.name for p in table.parts[35:]], ['Basic data partition'] * 2 + ["a user's very long partition name", ''])
        self.assertEqual(layout.validate(table), 'stock')
        with mock.patch('builtins.print') as log:
            layout.unknown_parts(table)
        lines = [call.args[0] for call in log.call_args_list]
        self.assertEqual(lines[0], 'CHECK note partition-numbering numbers=34+35+37+38+40+44')
        self.assertEqual(len([line for line in lines if line.startswith('CHECK note partition-unknown')]), 4)
        for name in layout.LAYOUTS:
            new = layout.plan(table, name)
            self.assertFalse(layout.unrecognised(new))
        self.assertEqual(self.apply('macos').parts[:33], planned.parts[:33])
        # Two of a name the installer looks for: which one is meant?
        gpt = disks.Gpt(self.disk)
        gpt.sgdisk('--change-name=37:esp')
        with self.assertRaisesRegex(ValueError, 'Duplicate partition names: esp'):
            layout.validate(self.table())

    @unittest.skipUnless(shutil.which('sgdisk'), 'no sgdisk on this host')
    def test_the_real_sgdisk_takes_the_commands(self):
        """The host's sgdisk counts an image file in 512-byte sectors: the entries after the protected ones, on a table of their own."""
        old = self.table()
        new = layout.plan(old, 'android-windows-linux-macos')
        image = self.disk.with_name('sectors.img')
        with image.open('wb') as out:
            out.truncate(disks.BLOCKS * 512)
        cmd = [word for word in layout.commands(old, new)[1:-1] if not word.startswith('--delete')]
        subprocess.run(['sgdisk', *cmd, image], check=True, stdout=subprocess.DEVNULL)
        shown = subprocess.run(['sgdisk', '--print', image], check=True, stdout=subprocess.PIPE, text=True).stdout
        for part in new.parts[33:]:
            shown += subprocess.run(['sgdisk', f'--info={part.number}', image], check=True, stdout=subprocess.PIPE, text=True).stdout
        read = layout.parse(re.sub(r'Sector size \(logical.*\): 512', 'Sector size (logical/physical): 4096/4096', shown))
        self.assertEqual(read.parts, new.parts[33:])

    def test_factory_64_entry_256gb_gpt_is_accepted_and_planned_below_128_entry_limit(self):
        """Retail factory 256 GB UFS has 64 GPT entries (sectors=64167936, last=64167932 == sectors - 4). validate() accepts
        both 64-entry (sectors - 4) and 128-entry (sectors - 6) tables, and plan()/with_nvram() bound partitions <= sectors - 6."""
        disk256 = self.disk.with_name('factory-256gb-64.img')
        disks.factory_disk_64(disk256, blocks=64167936)
        base = layout.parse(disks.report(disk256))
        self.assertEqual((base.sectors, base.last), (64167936, 64167932))
        self.assertEqual(layout.validate(base), 'stock')
        for name in layout.LAYOUTS:
            with self.subTest(layout=name):
                planned = layout.plan(base, name)
                self.assertLessEqual(max(p.last for p in planned.parts), 64167936 - 6)
                self.assertEqual(layout.validate(layout.replace(planned, last=64167936 - 6)),
                                 '-'.join(s for s in ('windows', 'linux', 'macos') if s in layout.LAYOUT_SYSTEMS[name]))
        # Out-of-range last usable LBA is still rejected.
        for bad_last in (64167936 - 3, 64167936 - 11):
            with self.assertRaisesRegex(ValueError, 'UFS disk geometries'):
                layout.validate(layout.replace(base, last=bad_last))

    def test_plan_merge_shared_preserves_preceding_partition_lba_and_guid_across_layouts(self):
        base = layout.parse(disks.report(self.disk))
        for name, expected_target in (('macos', 'macos_data'),
                                      ('android-macos', 'macos_data'),
                                      ('android-linux-macos', 'linux_rootfs'),
                                      ('android-windows-macos', 'windows_data')):
            with self.subTest(layout=name):
                legacy = layout.plan(base, name, sizes={'shared': 4})
                self.assertTrue(legacy.has('shared_data'))
                before_prev = legacy.part(expected_target)
                before_shared = legacy.part('shared_data')
                res = layout.plan_merge_shared(legacy)
                self.assertTrue(res['can_merge'])
                self.assertEqual(res['merge_into'], expected_target)
                merged = res['table']
                self.assertFalse(merged.has('shared_data'))
                after_prev = merged.part(expected_target)
                self.assertEqual((after_prev.number, after_prev.first, after_prev.kind, after_prev.guid, after_prev.flags),
                                 (before_prev.number, before_prev.first, before_prev.kind, before_prev.guid, before_prev.flags))
                self.assertEqual(after_prev.last, before_shared.last)
                self.assertTrue(merged.has('macos_nvram'))

        # Installed split Windows (windows_winre before shared_data) safely refuses in-place extension.
        win_legacy = layout.plan(base, 'android-windows-macos', sizes={'shared': 4})
        wpart = win_legacy.part('windows_data')
        shpart = win_legacy.part('shared_data')
        nvpart = win_legacy.part('macos_nvram')
        msr = layout.made(win_legacy, wpart.number, wpart.first, 4096, layout.WINDOWS_MSR_NAME)
        wc = layout.made(win_legacy, wpart.number + 1, msr.last + 1, (wpart.last - wpart.first + 1) - 8192, layout.WINDOWS_C_NAME)
        winre = layout.made(win_legacy, wpart.number + 2, wc.last + 1, 4096, layout.WINDOWS_WINRE_NAME)
        split_parts = [*win_legacy.parts[:wpart.number - 1], msr, wc, winre,
                       layout.replace(shpart, number=wpart.number + 3),
                       layout.replace(nvpart, number=wpart.number + 4)]
        split_tbl = layout.replace(win_legacy, parts=split_parts)
        self.assertEqual(layout.validate(split_tbl), 'windows-macos')
        refused = layout.plan_merge_shared(split_tbl)
        self.assertFalse(refused['can_merge'])


if __name__ == '__main__':
    unittest.main()
