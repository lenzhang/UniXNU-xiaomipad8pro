#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression cases that exercise the same public DarwinBoot calls before and after N31."""
from pathlib import Path
import runpy
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tooling/adt'))
from memory_plan import MemoryPlan, ranges, TAKEN_NOT
import ram_profiles

Fdt = runpy.run_path(str(ROOT / 'tooling/adt/test-memory-plan.py'))['Fdt']
PA = 0x81a00000
USED = 120 << 20  # tooling/adt/test-memory-plan.py kernel fixture


class Live(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mp = MemoryPlan()

    def setUp(self):
        f = ram_profiles.fixture('16g')
        self.banks, self.grants = f['ddr_regions'], f['memory']
        self.efi = [(a, n, 7) for a, n in self.banks]

    def plan(self, grants, **kw):
        return self.mp.build(Fdt().build(self.banks, grants, **kw), PA, self.efi, USED)

    def test_no_grants_even_when_efi_has_every_bank(self):
        self.assertEqual(self.plan([]).level, 255)

    def test_missing_high_grant(self):
        self.assertEqual(self.plan(self.grants[:1]).level, 255)

    def test_missing_banks(self):
        self.assertEqual(self.plan(self.grants, ddr=False).level, 255)

    def test_disabled_modem_stays_held(self):
        p = self.plan(self.grants, nodes=[('mpss@8ba00000', 0x8ba00000, 0xf600000, 'disabled')])
        self.assertEqual(p.level, 0)
        self.assertFalse(any(a < 0x9b000000 and a+n > 0x8ba00000 for a,n in ranges(p, 'low')))

    def test_broad_low_grant_does_not_release_coprocessors(self):
        p = self.plan(self.banks)
        self.assertTrue(self.mp.finalize(p, self.efi, []))
        for left,right in [(0x81200000,0x81400000), (0x9b300000,0x9c300000),
                           (0x9d200000,0x9eb00000), (0xa7600000,0xa7602000)]:
            self.assertFalse(any(a < right and a+n > left for a,n in ranges(p, 'outside')))

    def test_efi_holds_win_over_broader_grants(self):
        self.efi += [(0x900000000, 4096, 0), (0xbe000000, 4096, 4, 1 << 63),
                     (0xbe001000, 4096, 7), (0x900000000, 8192, 7)]
        p = self.plan(self.grants)
        self.assertEqual(p.level, 0)
        self.assertIn((0x900000000, 4096), ranges(p, 'excluded'))
        self.assertTrue(self.mp.finalize(p, self.efi[::-1], []))
        low = ranges(p, 'outside')
        self.assertFalse(any(a <= 0xbe000000 < a+n for a,n in low))
        self.assertIn(0xbe001000, [a for a,n in low])

    def test_no_reserved_pram(self):
        p = self.plan(self.grants, memreserve=[(0xbffe00000, 0x1000)])
        self.assertEqual(p.level, 0)
        self.assertLessEqual(p.pram_base + 0x100000, 0xbffe00000)

    def test_reclaim_whole_pages_to_the_fence(self):
        p = self.plan(self.grants)
        self.assertIn(0xd4e23000, [a+n for a,n in ranges(p, 'low')])

    def test_refusal_releases_prefix_once(self):
        p = self.plan(self.grants)
        runs = ranges(p, 'high')
        result, held, _, _, _, calls = self.mp.take(p, self.efi, {runs[2][0]})
        self.assertEqual((result, held), (TAKEN_NOT, 0))
        self.assertEqual(calls, [('take', *r) for r in runs[:3]] + [('give', *r) for r in runs[:2]])


if __name__ == '__main__':
    unittest.main()
