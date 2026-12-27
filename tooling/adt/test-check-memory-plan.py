#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""End-to-end check-ram-window.py simulation through the production MemoryPlan C binding."""
import hashlib
import importlib.util
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
DEVICE = TOOLS.parents[1]
sys.path.insert(0, str(TOOLS))
import adt_memory_plan
sys.path.insert(0, str(DEVICE / 'tooling/kc'))
import kc_layout  # noqa: E402


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


fixtures = load('memory_fixtures', TOOLS / 'test-memory-plan.py')
adt_fixtures = load('adt_fixtures', TOOLS / 'test-adt-memory-plan.py')


def kc(path, span_mib=120, base=None):
    base = kc_layout.LINK_BASE if base is None else base
    header = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 12, 1, 72, 0, 0)
    segment = struct.pack('<II16sQQQQiiII', 0x19, 72, b'__TEXT', base, span_mib << 20, 0, 0, 5, 5, 0, 0)
    path.write_bytes(header + segment)


class CheckMemoryPlan(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='check-memory-plan-')
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def case(self, name, sku='16g', span_mib=120, universal=True):
        root = self.root / name
        root.mkdir()
        adt = root / 'piano.adt'
        raw = adt_fixtures.old_tree()
        adt.write_bytes(adt_memory_plan.add_memory_plan_placeholders(raw) if universal else raw)
        collection = root / 'kernel.kc'
        kc(collection, span_mib)
        banks, grants = fixtures.sku(sku)
        fdt = root / 'live.dtb'
        fdt.write_bytes(fixtures.Fdt().build(banks, grants, fixtures.HELD))
        efi = root / 'efi.json'
        efi.write_text(json.dumps({'map': [{'base': hex(base), 'size': hex(size), 'type': 7}
                                           for base, size in banks]}))
        return adt, collection, fdt, efi

    def run_check(self, adt, collection, *extra):
        result = subprocess.run([sys.executable, str(TOOLS / 'check-ram-window.py'), '--adt', str(adt), '--kc', str(collection),
                                 *map(str, extra)], capture_output=True, text=True, cwd=DEVICE)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_16g_l0(self):
        adt, collection, fdt, efi = self.case('16g')
        out = self.run_check(adt, collection, '--fdt', fdt, '--efi-map', efi)
        self.assertIn('MemoryPlan L0', out)
        self.assertIn('window 0x880000000..0xbffe00000', out)   # the window ends at /pram's start
        self.assertIn('/pram 0xbffe00000', out)
        self.assertIn('excluded 3', out)
        self.assertIn('bootstrap limit 64 pages', out)

    def test_24g_l0(self):
        adt, collection, fdt, efi = self.case('24g', sku='24g')
        out = self.run_check(adt, collection, '--fdt', fdt, '--efi-map', efi)
        self.assertIn('MemoryPlan L0', out)
        self.assertIn('MAIN end 0xe00000000', out)
        self.assertIn('/pram 0xdffe00000', out)
        self.assertIn('..0xdffe00000 (', out)   # pad2: the window ends at /pram's start too

    def test_missing_fdt_is_refused(self):
        adt, collection, _, efi = self.case('missing')
        result = subprocess.run([sys.executable, str(TOOLS / 'check-ram-window.py'), '--adt', str(adt),
                                 '--kc', str(collection), '--efi-map', str(efi)], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('MemoryPlan L255 (reason 1)', result.stdout)

    def test_used_strands_small_high_runs(self):
        adt, collection, fdt, efi = self.case('used', span_mib=600)
        out = self.run_check(adt, collection, '--fdt', fdt, '--efi-map', efi)
        self.assertIn('MemoryPlan L0', out)
        self.assertIn('window 0x8c0000000..', out)
        self.assertRegex(out, r'stranded [1-9][0-9]* MiB')

    def test_partial_adt_is_not_misclassified_as_l2(self):
        adt, collection, _, _ = self.case('partial', universal=False)
        raw = bytearray(adt.read_bytes())
        off, end = adt_memory_plan.find_chosen(raw)
        raw[end:end] = adt_fixtures.prop('piano-memory-plan', bytes(80))
        struct.pack_into('<I', raw, off, struct.unpack_from('<I', raw, off)[0] + 1)
        adt.write_bytes(raw)
        result = subprocess.run([sys.executable, str(TOOLS / 'check-ram-window.py'), '--adt', str(adt),
                                 '--kc', str(collection)], capture_output=True, text=True, cwd=DEVICE)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('incomplete memory-plan placeholder set', result.stdout + result.stderr)

    def test_old_adt_stays_l2(self):
        adt, collection, _, _ = self.case('legacy', universal=False)
        fd = self.root / 'legacy.fd'
        fd.write_bytes(b'fixture')
        Path(str(fd) + '.ram-window').write_text(f'{hashlib.sha256(b"fixture").hexdigest()} 0x340000000')
        out = self.run_check(adt, collection, '--fd', fd)
        self.assertIn('window with the run whole: 0x8c0004000..0xbffc04000', out)
        self.assertIn('of 48 bootstrap table pages', out)


if __name__ == '__main__':
    unittest.main(verbosity=2)
