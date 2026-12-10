#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Ensure that a marker in a different fileset entry cannot pass."""
import importlib.util
from pathlib import Path
import struct
import sys
import unittest

TOOLING = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLING))
spec = importlib.util.spec_from_file_location('checker', TOOLING / 'check-fileset-features.py')
checker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(checker)


class Fixture:
    def macho(self, name):
        return {'segments': [{'name': '__TEXT', 'sections': [
            {'name': '__const', 'va': 0x1000, 'size': 16, 'fileoff': 32},
            {'name': '__cstring', 'va': 0x1100, 'size': 16, 'fileoff': 48},
            {'name': '__text', 'va': 0x1200, 'size': 16, 'fileoff': 64},
            {'name': '__vtable', 'va': 0x1300, 'size': 24, 'fileoff': 80},
        ]}]}

    def section_data(self, section):
        return {
            32: b'\x12\x34' + bytes(14),
            48: b'feature\0' + bytes(8),
            64: struct.pack('<4I', 0x94000004, 0x17ffffff, 0x54000040, 0),
            80: bytes(24),
        }[section['fileoff']]

    def symbols(self, entry):
        return []

    def chained_sites(self):
        return [(0x1310, 0, 0x1200, True, 0, True, 0)]


class CheckFilesetFeatures(unittest.TestCase):
    def check(self, section, link_map=None, **markers):
        return checker.check_features(Fixture(), {
            'case': {'entry': 'com.example.fixture', 'section': ['__TEXT', section], **markers},
        }, link_map or {})['case']

    def test_reports_addresses(self):
        result = self.check('__const', hex=['1234'])
        self.assertEqual(result['hex'], {'1234': '0x1000'})

    def test_string_in_different_section_cannot_pass(self):
        with self.assertRaisesRegex(ValueError, "'feature' absent"):
            self.check('__const', strings=['feature'])

    def test_link_map_symbol_must_be_in_the_requested_section(self):
        self.assertEqual(self.check('__const', {'_table': 0x1000}, symbols=['_table'])['symbols'],
                         {'_table': '0x1000'})
        for addr in (0x1010, 0x1100, 0x1500):
            with self.subTest(addr=addr), self.assertRaisesRegex(ValueError, '_table absent'):
                self.check('__const', {'_table': addr}, symbols=['_table'])

    def test_direct_branch_resolves_calls_and_backward_tail_calls(self):
        targets = {'_next': 0x1210, '_start': 0x1200}
        result = self.check('__text', targets, branches=list(targets))
        self.assertEqual(result['branches'], {'_next': ['0x1200'], '_start': ['0x1204']})
        with self.assertRaisesRegex(ValueError, 'no direct branch'):
            self.check('__text', {'_other': 0x120c}, branches=['_other'])

    def test_vtable_slot_requires_exact_chained_target_in_owning_section(self):
        symbols = {'__ZTV4Demo': 0x1300, '_method': 0x1200, '_other': 0x1204}
        table = '__ZTV4Demo'
        result = self.check('__vtable', symbols, vtable_slots={table: {'0x0': '_method'}})
        self.assertEqual(result['vtable_slots'][table]['0x0'],
                         {'site': '0x1310', 'target': '0x1200', 'symbol': '_method'})
        with self.assertRaisesRegex(ValueError, 'does not resolve to _other'):
            self.check('__vtable', symbols, vtable_slots={table: {'0x0': '_other'}})
        with self.assertRaisesRegex(ValueError, 'outside the owning section'):
            self.check('__vtable', symbols, vtable_slots={table: {'0x8': '_method'}})
        with self.assertRaisesRegex(ValueError, 'outside the owning section'):
            self.check('__const', symbols, vtable_slots={table: {'0x0': '_method'}})


if __name__ == '__main__':
    unittest.main()
