#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/wifi/tests/model_firmware.py.
"""Compile the installed layout lookup with both real and synthetic stock descriptions."""
import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))


class BoardHeader(unittest.TestCase):
    def test_piano_members(self):
        import board_profile as bp
        import wifi_board_header as header
        root = HERE.parents[1]
        pins = json.loads((root / 'firmware/known-sets/os4.0.5.json').read_text())
        stock = {f['name'] for f in pins['files'] if f['pin'].startswith('wifi-')}
        self.assertEqual(stock, set(bp.WIFI.values()) | {'amss20.bin'})
        output = header.generate(bp.VARIANTS)
        for row in bp.VARIANTS:
            for name in bp.resolve(row['super_last_lba'] + 1)['wifi'].values():
                self.assertIn(json.dumps(name), output)
        self.assertNotIn('bd_p81gl.elf', output)
        self.assertNotIn('amss20.bin', output)
        with self.assertRaisesRegex(ValueError, 'amss'):
            header.generate([dict(bp.VARIANTS[0], wifi_firmware={'amss': {'name': 'other.bin'}})])

    def test_each_layout_gets_its_own_files(self):
        import board_profile as bp
        import wifi_board_header as header
        payload = b'unit-board'
        digest = hashlib.sha256(payload).hexdigest()
        variant = dict(name='fixture', super_last_lba=100, second='second.elf',
                       wifi_firmware={'board': dict(name='unit.elf', size=len(payload), sha256=digest),
                                      'regdb': dict(name='local.bin')})
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / 'WifiBoard.h').write_text(header.generate([*bp.VARIANTS, variant]))
            (root / 'check.cpp').write_text('''
#include "WifiBoard.h"
#include <cassert>
#include <cstring>
using namespace pianowifi;
int main() {
  auto files = wifiBoardForUnit([](const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) {
    assert(!strcmp(name, "userdata"));
    *lun = 0;
    *first = 101;
    *blocks = 1024;
    return 1;
  });
  assert(!strcmp(files.board.name, "unit.elf") && !strcmp(files.regdb.name, "local.bin"));
  assert(!strcmp(files.second.name, "second.elf") && !strcmp(files.phy.name, "phy_ucode20.elf"));
  const uint8_t digest[] = {''' + ', '.join(str(v) for v in bytes.fromhex(digest)) + '''};
  assert(files.board.bytes == 10 && !memcmp(files.board.digest, digest, sizeof digest));
  auto other = wifiBoardFiles(3632128);
  assert(!strcmp(other.board.name, "bd_p81.elf") && !other.board.digest && !other.second.name);
  auto missing = wifiBoardForUnit([](const char *, uint32_t *, uint64_t *, uint64_t *) { return 0; });
  assert(!strcmp(missing.board.name, "bd_p81.elf") && !missing.second.name);
}
''')
            subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', 'check.cpp', '-o', 'check'],
                           cwd=root, check=True)
            subprocess.run([str(root / 'check')], check=True)


if __name__ == '__main__':
    unittest.main()
