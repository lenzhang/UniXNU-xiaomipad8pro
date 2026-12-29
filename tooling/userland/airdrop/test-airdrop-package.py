#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
"""piano-airdrop-defaults in the kit: PianoHelper's task, the manifest's unit and the staged bytes."""
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent))
import stage

UNIT = 'piano-airdrop-defaults'
DEST = f'/usr/local/libexec/{UNIT}'


class Package(unittest.TestCase):
    def test_it_is_a_once_a_boot_task(self):
        rows = (ROOT / 'tooling/userland/startup-jobs/tasks.h').read_text().split('{ .scope')
        [row] = [row for row in rows if f'"com.unixnu.{UNIT}"' in row]
        self.assertIn('= SYSTEM', row)
        self.assertIn(f'"{DEST}", NULL', row)
        self.assertIn('AT_LOAD | ONLY_ONCE', row)

    def test_the_kit_carries_it_switched_on(self):
        plan = stage.load_manifest(ROOT / 'configs/userland.toml')
        plan = dict(plan, units=[unit for unit in plan['units'] if unit['name'] == UNIT])
        [unit] = plan['units']
        self.assertTrue(unit['on'] and unit['default_on'] and not unit['planned'])
        with tempfile.TemporaryDirectory(prefix='airdrop-stage-') as tmp:
            [(file, data)] = stage.build_all(plan, Path(tmp) / 'build')
            tree = stage.staging_tree(plan, [(file, data)])
        self.assertEqual((file['dest'], file['owner'], file['mode']), (DEST, 'root:wheel', '0755'))
        self.assertEqual(data, (HERE / f'{UNIT}.sh').read_bytes())
        self.assertEqual(tree[f'files/{UNIT}/{UNIT}'], (data, 0o755))


if __name__ == '__main__':
    unittest.main()
