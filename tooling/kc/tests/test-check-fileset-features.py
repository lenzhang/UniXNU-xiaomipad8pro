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

    def test_hex_wildcard_skips_one_byte_per_marker(self):
        result = self.check('__text', hex=['04000094 ???????? 40000054'])
        self.assertEqual(result['hex'], {'04000094 ???????? 40000054': '0x1200'})
        with self.assertRaisesRegex(ValueError, 'absent'):
            self.check('__text', hex=['04000094 ?????? 40000054'])
        for needle in ('????????', '04000094 ?', '0400009g', ''):
            with self.subTest(needle=needle), self.assertRaises(ValueError):
                self.check('__text', hex=[needle])

    def test_function_scope_ends_at_the_next_symbol(self):
        symbols = {'_f': 0x1200, '_g': 0x1208, '_next': 0x1210}
        result = self.check('__text', symbols, function='_f', hex=['04000094 ????????'], branches=['_next'])
        self.assertEqual(result['function'], {'_f': ['0x1200', '0x1208']})
        self.assertEqual(result['branches'], {'_next': ['0x1200']})
        self.assertEqual(self.check('__text', symbols, function='_g', hex=['40000054'])['hex'],
                         {'40000054': '0x1208'})
        with self.assertRaisesRegex(ValueError, "'40000054' absent from __TEXT,__text _f"):
            self.check('__text', symbols, function='_f', hex=['40000054'])
        with self.assertRaisesRegex(ValueError, 'no direct branch to _next from __TEXT,__text _g'):
            self.check('__text', symbols, function='_g', branches=['_next'])
        # The last function of a section runs to the section's end.
        self.assertEqual(self.check('__text', {'_g': 0x1208}, function='_g', hex=['40000054'])['function'],
                         {'_g': ['0x1208', '0x1210']})

    def test_function_scope_needs_a_symbol_in_the_text_section_and_a_marker(self):
        with self.assertRaisesRegex(ValueError, 'function _f is outside the owning section'):
            self.check('__text', {'_f': 0x1100}, function='_f', hex=['40000054'])
        with self.assertRaisesRegex(ValueError, 'require a __text section'):
            self.check('__const', {'_f': 0x1000}, function='_f', hex=['1234'])
        with self.assertRaisesRegex(ValueError, 'no feature markers'):
            self.check('__text', {'_f': 0x1200}, function='_f')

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
