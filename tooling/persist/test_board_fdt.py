#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos tests/boot/test_boot_compose.py.
"""Synthetic ABL trees through the production tuple editor and DarwinBoot memory planner."""
import hashlib
import json
import runpy
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
mem = runpy.run_path(str(HERE.parent / 'adt/test-memory-plan.py'))
gpu = runpy.run_path(str(HERE.parent / 'k27/gen-piano-gpu-inputs.py'))
BASE = (0x100027f, 31)
MORE = [(618, 9), (0x100026a, 7)]  # arbitrary fixture revisions


class Tree(mem['Fdt']):
    def __init__(self, pairs):
        super().__init__()
        self.pairs = pairs

    def cells(self):
        super().cells()
        self.u32(4)  # NOP
        self.prop('unrelated', b'abc')
        if self.pairs:
            self.prop('qcom,msm-id', b''.join(struct.pack('>II', *pair) for pair in self.pairs))
        self.pairs = [(1, 2)]  # same property on the reserved-memory child


def tree(pairs, size='16g'):
    return Tree(pairs).build(*mem['sku'](size), mem['HELD'])


class BootTree(unittest.TestCase):
    def test_every_soc_and_memory(self):
        import board_fdt as fdt
        planner = mem['MemoryPlan']()
        self.addCleanup(planner._tmp.cleanup)
        for size in ('16g', '24g'):
            before = tree([BASE], size)
            out = fdt.list_socs(before, [BASE, (999, 1), *MORE, MORE[0]])
            self.assertEqual(fdt.stock_socs(out), [BASE, *MORE])
            self.assertEqual(out, tree([BASE, *MORE], size))  # includes child, strings, offsets and padding
            self.assertEqual(fdt.list_socs(out, MORE), out)
            self.assertEqual(gpu['read_fdt'](out).u32s('qcom,msm-id'), list(BASE + MORE[0] + MORE[1]))
            banks, _ = mem['sku'](size)
            plan = planner.build(out, mem['FDT_PA'], mem['conventional'](banks), 120 * mem['MiB'])
            self.assertEqual(plan.level, 0)
            self.assertEqual(plan.main_end, max(base + length for base, length in banks))

    def test_only_pinned_input_can_supply_extra_pairs(self):
        import board_fdt as fdt
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            path, live, pins = root / 'boot.dtb', root / 'piano-live.dtb', root / 'pins.json'
            path.write_bytes(tree([BASE]))
            stock = tree(MORE)
            pins.write_text(json.dumps({'live_dtb': {'sha256': hashlib.sha256(stock).hexdigest()}}))
            with patch.object(fdt, 'PINS', pins):
                self.assertEqual(fdt.boot_tree(path), path.read_bytes())
                live.write_bytes(stock + b'other')
                self.assertEqual(fdt.boot_tree(path), path.read_bytes())
                live.write_bytes(stock)
                self.assertEqual(fdt.prepare(path, root).read_bytes(), tree([BASE, *MORE]))
                self.assertEqual(path.read_bytes(), tree([BASE]))
                pins.write_text(json.dumps({'boot_socs': MORE}))
                live.unlink()
                self.assertEqual(fdt.boot_tree(path), tree([BASE, *MORE]))
                pins.unlink()
                self.assertEqual(fdt.boot_tree(path), path.read_bytes())

    def test_nested_property_and_bounds(self):
        import board_fdt as fdt
        with self.assertRaisesRegex(ValueError, 'names no SoC'):
            fdt.list_socs(tree([]), MORE)
        foreign = tree([(999, 1)])
        self.assertEqual(fdt.list_socs(foreign, MORE), foreign)
        data = tree([BASE])
        for bad in (data[:-1], data[:8] + bytes(4) + data[12:], data.replace(b'qcom,msm-id\0', b'qcom,msm-idx')):
            with self.assertRaises(ValueError):
                fdt.list_socs(bad, MORE)


if __name__ == '__main__':
    unittest.main()
