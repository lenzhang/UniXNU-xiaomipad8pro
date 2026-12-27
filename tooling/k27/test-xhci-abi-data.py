#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The ABI data of data/usb-xhci belongs to the collections the pins documents name, and a collection picks its own file.

No Apple file is needed: xhci-abi.py checks the data against the collection itself in every build (check-kc, route-ir0).
"""
import hashlib
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
spec = importlib.util.spec_from_file_location('xhci_abi', HERE / 'xhci-abi.py')
abi_tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(abi_tool)
FILES = {path: json.loads(path.read_text()) for path in sorted((REPO / 'data/usb-xhci').glob('abi-*.json'))}
PINS = {path.name: json.loads(path.read_text()) for path in sorted((REPO / 'tooling/repro').glob('pins*.json'))}


class AbiData(unittest.TestCase):
    def test_every_pinned_collection_has_its_data(self):
        by_collection = {abi['provenance']['kernelcache_sha256']: path for path, abi in FILES.items()}
        self.assertEqual(len(by_collection), len(FILES))
        for name, pins in PINS.items():
            with self.subTest(pins=name):
                path = by_collection.get(pins['kernelcache']['sha256'])
                self.assertIsNotNone(path, 'no ABI data for the pinned collection')
                self.assertEqual(path.name, f'abi-{pins["ipsw"]["build"]}-mac17j.json')
                self.assertIn(pins['ipsw']['build'], FILES[path]['provenance']['kernelcache'])

    def test_every_file_is_complete_and_only_addresses_differ(self):
        first = FILES[abi_tool.DEFAULT_ABI]
        for path in FILES:
            with self.subTest(path=path.name):
                abi = abi_tool.load_abi(path)
                self.assertRegex(abi['interrupter_routing']['text_sha256'], r'^[0-9a-f]{64}$')
                self.assertEqual([row[1:] for row in abi['slots']], [row[1:] for row in first['slots']])
                self.assertEqual(abi['interrupter_routing']['sites'], first['interrupter_routing']['sites'])
                for key in ('instance_size', 'base_slots', 'macros', 'methods', 'isochronous_work'):
                    self.assertEqual(abi[key], first[key], key)
                abi_tool.self_test(abi)

    def test_a_collection_selects_its_own_data(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            saved, abi_tool.DATA = abi_tool.DATA, t
            try:
                for name in ('one', 'two', 'other'):
                    (t / f'{name}.bin').write_bytes(name.encode())
                for name in ('one', 'two'):
                    digest = hashlib.sha256(name.encode()).hexdigest()
                    (t / f'abi-{name}.json').write_text(json.dumps({'provenance': {'kernelcache_sha256': digest}}))
                self.assertEqual(abi_tool.select_abi(t / 'one.bin'), t / 'abi-one.json')
                self.assertEqual(abi_tool.select_abi(t / 'two.bin'), t / 'abi-two.json')
                with self.assertRaisesRegex(abi_tool.Refused, 'derive'):
                    abi_tool.select_abi(t / 'other.bin')
            finally:
                abi_tool.DATA = saved

    def test_the_link_step_selects_by_the_collection(self):
        # route-ir0 without --abi must ask for the data of the collection it is given, not take one build's file
        with tempfile.TemporaryDirectory() as t:
            kc = Path(t) / 'kc.bin'
            kc.write_bytes(b'a collection nobody made data for')
            got = subprocess.run([sys.executable, '-B', HERE / 'xhci-abi.py', 'route-ir0', kc, '--out', Path(t) / 'out.bin'],
                                 capture_output=True, text=True)
            self.assertNotEqual(got.returncode, 0)
            self.assertIn('was made from this collection', got.stderr)


if __name__ == '__main__':
    unittest.main()
