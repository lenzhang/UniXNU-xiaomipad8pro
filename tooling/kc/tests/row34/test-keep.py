#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Row 34: the kept Apple extensions, their libraries, order, architecture, imports and rollback on synthetic collections."""

from pathlib import Path
import tempfile
import unittest

from row34_fixture import (BASE, CONST, CONTROLLER, EXEC, HID, L2TP, LIBRARIES, PERSONALITY, PPP, PPPOE, SEVEN, TOOLS, owned,
                           run, slot, stock)
from fileset_kc import Kernelcache
from kc_layout import prelink_info
from row34_inventory import load_order, problems

KEEP = (TOOLS / 'kc-keep.txt').read_text().split()
BEFORE = [name for name in KEEP if name not in SEVEN]


class KeepTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.base, self.kernel, self.output = (self.root / name for name in ('base.bin', 'kernel.macho', 'out.bin'))
        self.base.write_bytes(stock())
        self.kernel.write_bytes(owned.replacement_kernel())
        moved = run(TOOLS / 'kc_layout.py', self.base, self.kernel, '--check-linked', '--move')    # as build-kc-k27.sh does
        self.assertEqual(moved.returncode, 0, moved.stdout + moved.stderr)

    def link(self, keep):
        result = run(TOOLS / 'kc-build.py', self.base, self.kernel, self.output, '--keep', *keep)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        checked = run(TOOLS / 'check-kc-output.py', self.output)
        self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
        return Kernelcache(self.output.read_bytes())

    def rows(self, kc):
        return prelink_info(kc)['_PrelinkInfoDictionary']

    def test_the_list_names_each_root_once(self):
        self.assertEqual(len(KEEP), len(set(KEEP)))
        self.assertLessEqual(set(SEVEN), set(KEEP))
        self.assertIn('com.apple.iokit.EndpointSecurity', KEEP)     # xprotectd ends at once without it (W-665)

    def test_every_file_system_of_apples_collection_is_kept_or_has_a_reason(self):
        # com.apple.filesystems.* of the 27.3.1 mac17j collection (26C91). Its table and the reasons: tooling/kc/README.md.
        apple = {f'com.apple.filesystems.{name}' for name in (
            'acfs', 'acfsctl', 'apfs', 'autofs', 'cd9660', 'cddafs', 'hfs.kext', 'lifs', 'nfs', 'smbfs', 'tmpfs', 'udf', 'webdav')}
        left_out = {'com.apple.filesystems.acfs', 'com.apple.filesystems.acfsctl'}
        self.assertEqual(apple - set(KEEP), left_out)
        readme = (TOOLS / 'README.md').read_text()
        self.assertEqual([name for name in sorted(left_out) if f'`{name.rsplit(".", 1)[1]}`' not in readme], [])

    def test_the_former_list_links_none_of_them(self):
        kc = self.link(BEFORE)
        self.assertFalse(kc.entries.keys() & {*SEVEN, PPP})
        self.assertEqual(len(problems(kc, self.rows(kc), SEVEN)), len(SEVEN))

    def test_libraries_come_along_and_load_first(self):
        kc = self.link(KEEP)
        added = kc.entries.keys() - self.link(BEFORE).entries.keys()
        self.assertEqual(added, {*SEVEN, PPP})
        self.assertEqual(problems(kc, self.rows(kc), SEVEN), [])
        order = load_order(self.rows(kc), SEVEN)
        for first, then in ((HID, CONTROLLER), (HID, PERSONALITY), (PPP, L2TP), (PPP, PPPOE)):
            self.assertLess(order.index(first), order.index(then))
        targets = {site: target for site, _, target, *_ in kc.chained_sites()}
        for name in SEVEN:
            site = BASE + slot(name, CONST)
            self.assertEqual(targets[site], BASE + 0xe0000)    # the kernel import, in the replacement kernel
            for i, library in enumerate(LIBRARIES[name], 1):
                self.assertEqual(targets[site + 8 * i], BASE + EXEC[library])

    def test_a_root_named_twice_links_once(self):
        once = self.link(SEVEN[:1]).data
        self.assertEqual(self.link(SEVEN[:1] * 2).data, once)

    def test_missing_and_duplicate_libraries_are_named(self):
        self.base.write_bytes(stock(leave_out=(PPP,)))
        kc = Kernelcache(self.base.read_bytes())
        self.assertEqual(problems(kc, self.rows(kc), (L2TP,)), [f'{PPP}: absent from the prelink list'])
        self.base.write_bytes(stock(listed_twice=(PPP,)))
        kc = Kernelcache(self.base.read_bytes())
        self.assertEqual(problems(kc, self.rows(kc), (PPPOE,)), [f'{PPP}: listed 2 times'])
        rows = [{'CFBundleIdentifier': 'a', 'OSBundleLibraries': {'b': '1'}},
                {'CFBundleIdentifier': 'b', 'OSBundleLibraries': {'a': '1'}}]
        with self.assertRaisesRegex(ValueError, 'dependency cycle'):
            load_order(rows, ['a'])

    def test_another_architecture_is_named(self):
        kc = Kernelcache(stock(subtype=0))
        found = problems(kc, self.rows(kc), (PPP,))
        self.assertEqual(len(found), 1)
        self.assertIn('not an arm64e kext bundle', found[0])

    def test_an_import_the_kernel_lacks_stops_the_link(self):
        self.kernel.write_bytes(owned.replacement_kernel().replace(owned.IMPORT.encode(), b'_fixture_absent'))
        result = run(TOOLS / 'kc-build.py', self.base, self.kernel, self.output, '--keep', *SEVEN)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn('no unique kernel symbol', result.stderr)
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()
