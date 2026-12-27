#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The matching rules of accessories: personality-only bundles of a stock collection, through the real builder. No Apple bytes."""

from pathlib import Path
import tempfile
import unittest

from accessory_fixture import HID, KPI, L2TP, NO_EXECUTABLE, PPP, TOOLS, owned, run, stock_with
from fileset_kc import Kernelcache
from kc_layout import prelink_info

RULES, ABSENT, CHAINED = 'com.apple.driver.AppleTopCaseDriverV2', 'fixture.absent-library', 'fixture.after-rules'


def rules(identifier, *libraries):
    return {'CFBundleIdentifier': identifier, 'CFBundleVersion': '1.0', '_PrelinkExecutableLoadAddr': NO_EXECUTABLE,
            '_PrelinkExecutableSourceAddr': NO_EXECUTABLE, 'OSBundleLibraries': dict.fromkeys((KPI, *libraries), '1.0'),
            'IOKitPersonalities': {'trackpad': {'CFBundleIdentifier': HID, 'IOProviderClass': 'IOHIDInterface'}}}


class CodelessTests(unittest.TestCase):
    def link(self, *rows, keep=(HID,)):
        with tempfile.TemporaryDirectory() as directory:
            base, kernel, output = (Path(directory) / name for name in ('base.bin', 'kernel.macho', 'out.bin'))
            base.write_bytes(stock_with(*rows))
            kernel.write_bytes(owned.replacement_kernel())
            result = run(TOOLS / 'kc-build.py', base, kernel, output, '--keep', *keep)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            checked = run(TOOLS / 'check-kc-output.py', output)
            self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
            kc = Kernelcache(output.read_bytes())
        self.assertNotIn(RULES, kc.entries)
        return {row['CFBundleIdentifier']: row for row in prelink_info(kc)['_PrelinkInfoDictionary']}

    def test_rules_stay_and_claim_no_executable(self):
        row = self.link(rules(RULES, HID)).get(RULES)
        self.assertIsNotNone(row, 'the accessory rules were dropped from the collection')
        self.assertEqual(row['IOKitPersonalities'], rules(RULES)['IOKitPersonalities'])
        self.assertFalse([key for key in row if key.startswith('_PrelinkExecutable')])

    def test_rules_go_with_a_library_that_goes(self):
        rows = self.link(rules(RULES, ABSENT), rules(CHAINED, PPP))
        self.assertFalse({RULES, CHAINED} & rows.keys())
        self.assertIn(CHAINED, self.link(rules(CHAINED, PPP), keep=(L2TP,)))

    def test_a_kext_with_an_executable_still_needs_the_keep_list(self):
        self.assertNotIn(PPP, self.link(rules(RULES, HID)))


if __name__ == '__main__':
    unittest.main()
