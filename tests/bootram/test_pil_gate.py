#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the live PIL gate (DarwinBoot 0015 over 0012..0014 and the 0006 readers).

Builds plans from the measured 24g fixture through the production live FDT parser and MemoryPlan.h (tooling/adt/memory_plan.py),
drives MemoryPlanFinalizePilMpss with the gate verdicts, and runs the production AdspState.h SMEM/SMP2P/GLINK/AOSS reader
(compiled from DarwinBoot 0006 against the live MemoryPlan.h) over stopped, running, unreadable and budget-exhausted states.
The PIL spans (the modem span and the pil-tail, 88,064 pages / 344 MiB) are adopted only when all three gates hold: pil gate
0xf. Any running or unreadable coprocessor, an unknown DMA list or a missing/ambiguous mpss route leaves today's held result."""
import re
import runpy
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE = ROOT / 'firmware/memory'
sys.path.insert(0, str(ROOT / 'tooling/adt'))
from memory_plan import (MemoryPlan, ranges, ADSP_STOPPED, ADSP_RUNNING, ADSP_UNKNOWN,
                         PIL_MPSS, PIL_ADSP, PIL_DMA, PIL_ADOPTED, PIL_GATES)
import ram_profiles

Fdt = runpy.run_path(str(ROOT / 'tooling/adt/test-memory-plan.py'))['Fdt']
PIL_MODEM = (0x89e00000, 0x11200000)      # the step-3 console: 70,144 pages
PIL_TAIL = (0x9ee00000, 0x4600000)        # ... and 17,920 pages
PIL_PAGES = 88064
PIL_BYTES = 344 << 20
PIL_ROW = (0x89e00000, 0xa3500000 - 0x89e00000)
MPSS = (0x8ba00000, 0xf600000)
LOW_BANK = (0x80000000, 0x80000000)
RUNTIME = 1 << 63


class PilGateFixtures(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mp = MemoryPlan()
        cls.fixture = ram_profiles.fixture('24g')
        cls.banks = cls.fixture['ddr_regions']
        cls.grants = list(cls.fixture['memory'])
        cls.efi = cls.final_map()

    @classmethod
    def final_map(cls):
        # The final EFI map of a boot: PIL_Reserved as the FD leaves it (non-runtime type 0, UNCACHED_UNBUFFERED), the rest of
        # the low bank and each high bank conventional.
        rows = [(base, size, 7) for base, size in cls.banks if base >= 1 << 32]
        rows += [(0x80000000, PIL_ROW[0] - 0x80000000, 7),
                 (PIL_ROW[0], PIL_ROW[1], 0, 0x400),
                 (PIL_ROW[0] + PIL_ROW[1], 0x100000000 - (PIL_ROW[0] + PIL_ROW[1]), 7)]
        return rows

    def fdt(self, nodes=()):
        return Fdt().build(self.banks, self.grants, list(self.fixture['reserved_memory']), nodes=list(nodes))

    def build(self, nodes=()):
        return self.mp.build(self.fdt(nodes), 0x81a00000, [(base, size, 7) for base, size in self.banks], 120 << 20)

    def state(self, plan):
        return (ranges(plan, 'outside'), plan.outside_bytes, ranges(plan, 'kept'), plan.pil_pages)

    def test_live_mpss_route_extraction(self):
        cases = [
            ('mpss@8ba00000', 'disabled', 1, 0),
            ('mpss_region@8ba00000', None, 1, 1),
            ('mpss_region@8ba00000', 'okay', 1, 1),
            ('mpss_region@8ba00000', 'disabled', 1, 0),
            ('mpss_region@8ba00000', 'ok', 0, 0),
            ('mpss_region@8ba00000', 'enabled', 0, 0),
            ('mpss@8ba00000', None, 0, 0),
            ('mpss@8ba00000', 'okay', 0, 0),
            ('mpss@8ba00000', 'ok', 0, 0),
        ]
        for name, status, count, unproven in cases:
            with self.subTest(name=name, status=status):
                p = self.build([(name, MPSS[0], MPSS[1], status)])
                self.assertEqual(p.level, 0)
                self.assertEqual((p.pil_mpss_count, p.pil_mpss_unproven), (count, unproven))
                self.assertEqual(p.pil_mpss_node.rstrip(b'\0'), name.encode() if count else b'')
        # Two route candidates, or rows outside PIL_MODEM, leave the route absent (gate (a) fails closed).
        for nodes in ([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled'),
                       ('mpss_region@8ba00000', MPSS[0], MPSS[1], None)],
                      [('mpss_region@8ba00000', 0x9b000000, MPSS[1], None)],
                      [('mpss@8ba00000', 0x89d00000, MPSS[1], 'disabled')]):
            p = self.build(nodes)
            self.assertEqual((p.pil_mpss_count, p.pil_mpss_unproven), (0, 0), nodes)
            self.assertEqual(p.pil_mpss_node.rstrip(b'\0'), b'')
        # The live low run still holds the board MPSS row until adoption (test_live.py's invariant).
        p = self.build([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')])
        self.assertFalse(any(a < MPSS[0] + MPSS[1] and a + n > MPSS[0] for a, n in ranges(p, 'low')))

    def test_gate_f_adopts_344_mib_only_when_stopped(self):
        # Disabled node: gate (a) needs no survey; the ADSP reader stopped and the DMA list known give 0xf.
        for nodes, mpss_verdict in (
                ([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')], None),
                ([('mpss_region@8ba00000', MPSS[0], MPSS[1], None)], ADSP_STOPPED),
                ([('mpss_region@8ba00000', MPSS[0], MPSS[1], 'okay')], ADSP_STOPPED)):
            with self.subTest(nodes=nodes):
                base_plan = self.build()
                self.assertTrue(self.mp.finalize(base_plan, self.efi, []))
                base = self.state(base_plan)
                plan = self.build(nodes)
                if mpss_verdict is None:
                    self.assertTrue(self.mp.finalize_pil(plan, self.efi, [], adsp=ADSP_STOPPED))
                else:
                    self.assertTrue(self.mp.finalize_pil(plan, self.efi, [], adsp=ADSP_STOPPED, mpss=mpss_verdict))
                self.assertEqual(plan.pil_gate, PIL_GATES | PIL_ADOPTED)
                self.assertEqual(plan.pil_pages, PIL_PAGES)
                spans = [(base_, size) for base_, size in ranges(plan, 'outside') if base_ in (PIL_MODEM[0], PIL_TAIL[0])]
                self.assertEqual(spans, [PIL_MODEM, PIL_TAIL], 'adopted spans are runs of their own')
                self.assertEqual(plan.outside_bytes, base[1] + PIL_BYTES)
                held, total = self.mp.held(plan, self.efi)
                self.assertEqual(sum(size for _, size, _ in held) + plan.outside_bytes, LOW_BANK[1])
        # The plain finalize (no ADSP read) leaves the spans out, as before the restoration.
        plan = self.build([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')])
        self.assertTrue(self.mp.finalize(plan, self.efi, []))
        self.assertEqual(plan.pil_gate, PIL_MPSS | PIL_DMA)
        self.assertEqual((plan.pil_pages, plan.pil_gate & PIL_ADOPTED), (0, 0))
        self.assertFalse(any(a < PIL_MODEM[0] + PIL_MODEM[1] and a + n > PIL_MODEM[0] for a, n in ranges(plan, 'outside')))

    def test_running_unreadable_or_unknown_holds_today(self):
        cases = [
            # nodes, adsp, mpss, dma, gate
            ([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')], ADSP_RUNNING, None, [], PIL_MPSS | PIL_DMA),
            ([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')], ADSP_UNKNOWN, None, [], PIL_MPSS | PIL_DMA),
            ([('mpss_region@8ba00000', MPSS[0], MPSS[1], None)], ADSP_STOPPED, ADSP_RUNNING, [], PIL_ADSP | PIL_DMA),
            ([('mpss_region@8ba00000', MPSS[0], MPSS[1], None)], ADSP_STOPPED, ADSP_UNKNOWN, [], PIL_ADSP | PIL_DMA),
            ([('mpss_region@8ba00000', MPSS[0], MPSS[1], None)], ADSP_RUNNING, ADSP_RUNNING, [], PIL_DMA),
            ([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')], ADSP_STOPPED, None, None, PIL_MPSS | PIL_ADSP),
            ([], ADSP_UNKNOWN, None, None, 0),  # the closed gate is 0x0
            ([('mpss@8ba00000', MPSS[0], MPSS[1], 'okay')], ADSP_STOPPED, None, [], PIL_ADSP | PIL_DMA),
        ]
        for nodes, adsp, mpss, dma, gate in cases:
            with self.subTest(nodes=nodes, adsp=adsp, mpss=mpss, dma=dma):
                plan = self.build(nodes)
                if mpss is None:
                    self.assertTrue(self.mp.finalize_pil(plan, self.efi, dma, adsp=adsp))
                else:
                    self.assertTrue(self.mp.finalize_pil(plan, self.efi, dma, adsp=adsp, mpss=mpss))
                baseline = self.build(nodes)
                self.assertTrue(self.mp.finalize_pil(baseline, self.efi, dma, adsp=ADSP_UNKNOWN, mpss=ADSP_UNKNOWN))
                self.assertEqual(plan.pil_gate, gate)
                self.assertFalse(plan.pil_gate & PIL_ADOPTED)
                self.assertEqual(plan.pil_pages, 0)
                self.assertEqual(ranges(plan, 'outside'), ranges(baseline, 'outside'))
                self.assertEqual(plan.outside_bytes, baseline.outside_bytes)
                self.assertFalse(any(a in (PIL_MODEM[0], PIL_TAIL[0]) for a, _ in ranges(plan, 'outside')))

    def test_runtime_foreign_owner_and_dma_hole(self):
        # A runtime PIL row or a non-zero type is not adopted, though the gates hold.
        for attribute, kind in ((RUNTIME, 0), (0, 11)):
            with self.subTest(attribute=attribute, kind=kind):
                efi = [(b, n, 7) for b, n in self.banks if b >= 1 << 32]
                efi += [(0x80000000, PIL_ROW[0] - 0x80000000, 7), (PIL_ROW[0], PIL_ROW[1], kind, attribute),
                        (PIL_ROW[0] + PIL_ROW[1], 0x100000000 - (PIL_ROW[0] + PIL_ROW[1]), 7)]
                plan = self.build([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')])
                self.assertTrue(self.mp.finalize_pil(plan, efi, [], adsp=ADSP_STOPPED))
                self.assertEqual((plan.pil_gate, plan.pil_pages), (PIL_GATES, 0))
                held_plan = self.build([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')])
                self.assertTrue(self.mp.finalize_pil(held_plan, efi, [], adsp=ADSP_UNKNOWN))
                self.assertEqual(ranges(plan, 'outside'), ranges(held_plan, 'outside'))
        # An inherited-DMA page inside the pil-tail is kept out and not counted.
        dma = [(0xa0000000, 0x2000)]
        plan = self.build([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')])
        self.assertTrue(self.mp.finalize_pil(plan, self.efi, dma, adsp=ADSP_STOPPED))
        self.assertEqual(plan.pil_gate, PIL_GATES | PIL_ADOPTED)
        self.assertEqual(plan.pil_pages, PIL_PAGES - 2)
        self.assertEqual(ranges(plan, 'kept'), dma)
        self.assertEqual([(a, n) for a, n in ranges(plan, 'outside') if a >= PIL_TAIL[0] and a < PIL_TAIL[0] + PIL_TAIL[1]],
                         [(PIL_TAIL[0], 0xa0000000 - PIL_TAIL[0]),
                          (0xa0002000, PIL_TAIL[0] + PIL_TAIL[1] - 0xa0002000)])

    def test_fastrpc_carve_leaves_adopted_pil_spans_intact(self):
        efi = [(b, n, 7) for b, n in self.banks if b >= 1 << 32]
        efi += [(0x89d80000, 0x80000, 7), (PIL_ROW[0], PIL_ROW[1], 0, 0x400),
                (0xbd980000, 0x4680000, 7)]
        plan = self.build([('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')])
        self.assertTrue(self.mp.finalize_pil(plan, efi, [], adsp=ADSP_STOPPED))
        spans = [(a, n) for a, n in ranges(plan, 'outside') if a in (PIL_MODEM[0], PIL_TAIL[0])]
        self.assertEqual(spans, [PIL_MODEM, PIL_TAIL])
        before = (plan.outside_bytes, plan.pil_pages, list(ranges(plan, 'outside')))
        base, size = self.mp.reserve_fastrpc(plan, 0)
        self.assertEqual((size, base + size), (0x1900000, 0xc2000000))
        self.assertEqual((plan.outside_bytes, plan.pil_pages), (before[0] - size, before[1]))
        self.assertEqual([(a, n) for a, n in ranges(plan, 'outside') if a in (PIL_MODEM[0], PIL_TAIL[0])], spans)
        self.assertEqual(ranges(plan, 'kept'), [(base, size)])

    def test_live_adsp_state_reader_and_finalize(self):
        """Run the production AdspState.h (SMEM/SMP2P/GLINK/AOSS reads only) extracted from DarwinBoot 0006 against the live
        MemoryPlan.h: stopped gives gate 0xf / 88,064 pages, running, unknown, budget and stock-unproven states stay held."""
        with tempfile.TemporaryDirectory(prefix='piano-pil-gate-') as folder:
            root = Path(folder)
            driver = root / 'DarwinBootPkg/Driver'
            driver.mkdir(parents=True)
            patch = next((ROOT / 'firmware/patches/darwinboot').glob('0006-*.patch')).read_text()
            for name in ('DarwinBootPkg/Driver/AdspState.h', 'DarwinBootPkg/Driver/InheritedDma.h', 'Test/adsp-state.c'):
                m = re.search(r'(?ms)^diff --git a/%s b/%s\n(.*?)(?=^diff --git |\Z)' % (re.escape(name), re.escape(name)), patch)
                self.assertIsNotNone(m, name)
                body = ''.join(line[1:] for line in m.group(1).splitlines(True)
                               if line.startswith('+') and not line.startswith('+++'))
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(body)
            (driver / 'MemoryPlan.h').write_text((SOURCE / 'MemoryPlan.h').read_text())
            binary = root / 'adsp-state'
            subprocess.run(['clang', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-fno-sanitize-recover=all', '-I', str(SOURCE), str(root / 'Test/adsp-state.c'),
                            '-o', str(binary)], check=True)
            output = subprocess.check_output([str(binary)], text=True)
            for pattern in (r'adsp-state stopped \(apps items only\)\s+-> stopped why 0',
                            r'adsp-state running \(slave-kernel ready\)\s+-> running why 5',
                            r'adsp-state unknown \(SMEM page unmapped\)\s+-> unknown why 1',
                            r'mpss-state MPSS running \(SMP2P item 435\)\s+-> running why 5',
                            r'pil-adopt: stopped reader -> outside 3 runs, \+88064 pages \(360710144 bytes\), gate 0xf',
                            r'pil-adopt: ADSP running -> refused, identical to today',
                            r'pil-adopt: ADSP unknown -> refused, identical to today',
                            r'pil-adopt: stock MPSS stopped -> 1 unproven row proven, gate 0xf, 88064 pages',
                            r'pil-adopt: stock MPSS running -> held, gate \(a\) n',
                            r'pil-adopt: stock MPSS unknown \(unmapped\) -> held, gate \(a\) n',
                            r'pil-adopt: stock MPSS unknown \(budget\) -> held, gate \(a\) n',
                            r'PASS: ADSP/MPSS state'):
                self.assertRegex(output, pattern)


if __name__ == '__main__':
    unittest.main()
