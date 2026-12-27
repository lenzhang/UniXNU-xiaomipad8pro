#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos, tests/installer/test_install.py (cases only),
# drivers/soc/wifi/tests/model_firmware.py. See NOTICE-full-chip-1227.md.
"""Exercise the saved-map reader and the installer layout reader on synthetic units."""
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_unit_probe as fixtures
import unit_probe
import unit_profile


def probe(text, **fields):
    return unit_probe.build_profile('json', dict(map=text, **fields), fixtures.lp)


class BoardProfile(unittest.TestCase):
    def test_memory_and_layout_are_independent(self):
        for size, text in [(16, fixtures.PAD1_MAP), (24, fixtures.pad2_triple_os_map()[0])]:
            memory = json.loads(next((HERE.parent / 'adt/fixtures').glob(f'{size}g-*.json')).read_text())
            cells = [v for pair in memory['ddr_regions'] for v in pair]
            profile = probe(text, dram={'dt_reg': cells}, fastboot='(bootloader) product: piano',
                            board={'socs': [[0x100ffff, 5], [0x100027f, 3], [618, 7]], 'future': 'ok'})
            self.assertEqual(profile['ram_class_gib'], size)
            self.assertEqual(profile['partitions']['esp']['number'], 37 if size == 16 else 35)
            self.assertEqual(profile['board']['compatible_socs'], [[0x100027f, 3], [618, 7]])
            self.assertEqual(profile['board']['wifi']['board'], 'bd_p81.elf')

    def test_absent_optional_fields(self):
        result = probe(fixtures.stock_map())
        self.assertEqual(result['board']['name'], 'piano')
        self.assertEqual(result['board']['socs'], [])
        self.assertEqual(result['board']['wifi']['regdb'], 'regdb_xiaomi.bin')
        self.assertNotIn('second', result['board']['wifi'])

    def test_no_foreign_resources_or_layout_veto(self):
        for board in ({'socs': [[555, 1]]}, {'soc_id': 555, 'socs': [[639, 1]]}, {'product': 'other'}):
            profile = probe(fixtures.PAD1_MAP, board=board)
            self.assertEqual(profile['layout_kind'], 'single-pool')
            self.assertFalse(profile['board']['wifi'])
            self.assertEqual(probe(fixtures.PAD1_MAP, board=profile['board'])['board'], profile['board'])

    def test_installer_resolves_again_from_table(self):
        text, table = fixtures.pad2_triple_os_map()
        saved = probe(text, board={'soc_id': 618})
        saved.update(layout_kind=fixtures.lp.TRIPLE_OS_MARKER, layout_spec=fixtures.PAD2_TRIPLE_OS_SPEC, layout=table)
        saved['board']['wifi']['board'] = 'not-a-local-resource'
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'layout.json'
            path.write_text(json.dumps(saved))
            layout, _ = unit_profile.resolve(path)
        self.assertEqual(layout.board['wifi']['board'], 'bd_p81.elf')
        self.assertEqual(layout.board['soc_id'], 618)
        self.assertEqual(layout.board['wifi'], unit_profile.resolve()[0].board['wifi'])

    def test_shared_project_different_super(self):
        import board_profile as bp
        base = dict(bp.VARIANTS[0], project_ids=['A', 'B'])
        other = dict(base, name='other-layout', project_ids=['B', 'C'], super_last_lba=base['super_last_lba'] + 1,
                     wifi_firmware={'board': {'name': 'other.elf'}}, second='second.elf')
        with patch.object(bp, 'VARIANTS', [base, other]):
            first = other['super_last_lba'] + 1
            blocks = fixtures.common.LUN0_BLOCKS
            text = '\n'.join(f'userdata=sda34 {first * 8} {(blocks - 5 - first) * 8}'
                             if line.startswith('userdata=') else line for line in fixtures.stock_map().splitlines())
            for ids in (['C', 'B'], ['B'], []):
                result = probe(text, board={'project_ids': ids})
                self.assertEqual(result['android_prefix_end_lba'], first)
                self.assertEqual(result['board']['wifi']['board'], 'other.elf')
                self.assertEqual(result['board']['wifi']['second'], 'second.elf')
                self.assertEqual(probe(fixtures.stock_map(), board={'project_ids': ['B']})['board']['name'], 'piano')
            self.assertFalse(probe(text, board={'project_ids': ['A']})['board']['wifi'])


if __name__ == '__main__':
    unittest.main()
