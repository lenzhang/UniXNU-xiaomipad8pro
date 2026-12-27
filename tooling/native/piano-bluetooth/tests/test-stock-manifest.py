#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic project carry. Never build, launch or inspect a system executable."""
import plistlib
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

root = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(root / 'tooling/userland'))
import stage

old = 'piano-bluetooth-path1'
job = '/Library/LaunchDaemons/com.unixnu.' + old + '.plist'
other = 'piano-v131-diagnostics'


class Stock(unittest.TestCase):
    def test_plan(self):
        plan = stage.load_manifest(root / 'configs/userland.toml')
        self.assertNotIn(old, plan['addons'])
        self.assertNotIn(old, {u['name'] for u in plan['units']})
        self.assertIn(other, plan['addons'])
        self.assertFalse(hasattr(stage, 'add_bluetooth_runtime'))
        self.assertFalse((root / 'tooling/native/piano-bluetooth' / Path(job).name).exists())
        tasks = root / 'tooling/userland/startup-jobs/tasks.h'   # the helper's own jobs, in the desktop's tree
        if tasks.exists():
            self.assertNotIn(old, tasks.read_text())

    def test_carry(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = {}
            rows = []
            for unit, dest in [(old, job), (old, '/private/var/piano/bluetooth-path1/bin/BlueTool'),
                               (old, '/usr/local/libexec/piano-bluetooth-start'), (other, '/usr/local/bin/fixture')]:
                name = f'files/{unit}/{len(rows)}'
                data[name] = plistlib.dumps({'Label': Path(job).stem}) if dest == job else b'inert'
                rows.append([unit, 'daemon' if dest == job else 'file', '1', '0644', 'root', 'wheel',
                             stage.sha(data[name]), name, dest, Path(job).stem if dest == job else '-'])
            data['manifest.tsv'] = ''.join('\t'.join(r) + '\n' for r in rows).encode()
            for name, content in data.items():
                f = Path(tmp) / name
                f.parent.mkdir(exist_ok=True, parents=True)
                f.write_bytes(content)
            (Path(tmp) / 'SHA256SUMS').write_text(''.join(f'{stage.sha(v)}  {k}\n' for k, v in data.items()))
            args = SimpleNamespace(carry=tmp, no_carry=False, carry_unit=[], carry_file=[], drop=[])
            plan = stage.load_manifest(root / 'configs/userland.toml')
            plan['addons'] = [u for u in plan['addons'] if u in (old, other)]
            carried, report = stage.carry_units(args, plan, [])
            self.assertEqual([f['unit'] for f, _ in carried], [other])
            self.assertIn(old, report['dropped'])
            args.carry_unit = [old]
            args.carry_dest = [job]
            carried, report = stage.carry_units(args, plan, [])
            self.assertEqual([f['unit'] for f, _ in carried], [other])
            self.assertNotIn(old, report['carried'])


if __name__ == '__main__':
    unittest.main()
