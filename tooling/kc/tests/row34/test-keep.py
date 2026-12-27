#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Row 34: the kept Apple extensions, their libraries, order, architecture, imports and rollback on synthetic collections."""

from pathlib import Path
import tempfile
import unittest

from row34_fixture import (BASE, CONTROLLER, EXEC, HID, L2TP, LIBRARIES, PAGE, PERSONALITY, PPP, PPPOE, SEVEN, TOOLS, UDF,
                           WEBDAV, CONST, owned, run, slot, stock, tools_with_keep)
from fileset_kc import Kernelcache
from kc_layout import prelink_info
from row34_inventory import load_order, problems

KEEP = (TOOLS / 'kc-keep.txt').read_text().split()
KEPT = [name for name in KEEP if name in SEVEN]
BEFORE = [name for name in KEEP if name not in SEVEN]


class KeepTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.base, self.kernel, self.output = (self.root / name for name in ('base.bin', 'kernel.macho', 'out.bin'))
        self.base.write_bytes(stock())
        self.kernel.write_bytes(owned.replacement_kernel())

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
        self.assertLessEqual(set(SEVEN) - set(KEPT), {UDF, WEBDAV})
        self.assertFalse([name for name in KEEP if 'endpointsecurity' in name.lower()])

    def test_the_former_list_links_none_of_them(self):
        kc = self.link(BEFORE)
        self.assertFalse(kc.entries.keys() & {*SEVEN, PPP})
        self.assertEqual(len(problems(kc, self.rows(kc), SEVEN)), len(SEVEN))

    def test_libraries_come_along_and_load_first(self):
        roots = [name for name in KEPT if name not in (UDF, WEBDAV)]
        kc = self.link(BEFORE + roots)
        added = kc.entries.keys() - self.link(BEFORE).entries.keys()
        self.assertEqual(added, {*roots, PPP})
        self.assertEqual(problems(kc, self.rows(kc), roots), [])
        order = load_order(self.rows(kc), roots)
        for first, then in ((HID, CONTROLLER), (HID, PERSONALITY), (PPP, L2TP), (PPP, PPPOE)):
            self.assertLess(order.index(first), order.index(then))
        targets = {site: target for site, _, target, *_ in kc.chained_sites()}
        for name in roots:
            site = BASE + slot(name, CONST)
            self.assertEqual(targets[site], BASE + 0xe0000)    # the kernel import, in the replacement kernel
            for i, library in enumerate(LIBRARIES[name], 1):
                self.assertEqual(targets[site + 8 * i], BASE + EXEC[library])

    def test_a_root_named_twice_links_once(self):
        once = self.link(KEPT[:1]).data
        self.assertEqual(self.link(KEPT[:1] * 2).data, once)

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
        result = run(TOOLS / 'kc-build.py', self.base, self.kernel, self.output, '--keep', *KEPT)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn('no unique kernel symbol', result.stderr)
        self.assertFalse(self.output.exists())

    def test_the_added_kexts_leave_the_kernel_layout_alone_and_roll_back(self):
        former = self.link(BEFORE).data
        plans = []
        for name, keep in (('before', BEFORE), ('after', [k for k in KEEP if k not in (UDF, WEBDAV)])):
            (self.root / name).mkdir()
            shell = self.root / name / 'segaddrs.sh'
            layout = tools_with_keep(self.root / name, keep) / 'kc_layout.py'
            result = run(layout, self.base, self.kernel, '--write', shell)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            plans.append(shell.read_bytes())
        self.assertEqual(*plans)
        self.assertNotEqual(self.link(KEPT).data, former)
        self.assertEqual(self.link(BEFORE).data, former)

    def test_a_kext_under_the_kernel_text_is_reported_before_the_link(self):
        layout = tools_with_keep(self.root, [*BEFORE, UDF, WEBDAV]) / 'kc_layout.py'
        result = run(layout, self.base, self.kernel, '--check-linked')
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"CONFLICT kexts ['{UDF}', '{WEBDAV}']", result.stdout)


if __name__ == '__main__':
    unittest.main()
