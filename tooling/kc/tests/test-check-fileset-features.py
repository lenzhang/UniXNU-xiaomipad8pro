#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Ensure that a marker in a different fileset entry cannot pass."""
import importlib.util
from pathlib import Path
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
        ]}]}

    def section_data(self, section):
        return {32: b'\x12\x34' + bytes(14), 48: b'feature\0' + bytes(8)}[section['fileoff']]

    def symbols(self, entry):
        return []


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


if __name__ == '__main__':
    unittest.main()
