#!/usr/bin/env python3
"""MemoryPlan host fixtures: the measured 16g and 24g units, the inferred 12g/8g maps, and adversarial FDT/EFI maps."""
import importlib.util
import re
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ram_profiles
from memory_plan import (MemoryPlan, Plan, Range, ranges, TAKEN_AS_BUILT, TAKEN_AS_L1, TAKEN_NOT, OUT_OF_RESOURCES,
                         PIL_MPSS, PIL_ADSP, PIL_DMA, PIL_ADOPTED, ADSP_STOPPED, ADSP_RUNNING, ADSP_UNKNOWN)

MiB = 1 << 20
GiB = 1 << 30
PAGE = 4096
RUNTIME = 1 << 63
FDT_PA = 0x81a00000
# The capacities come from tooling/adt/fixtures/*.json (IMPL-WP8: one fixture per capacity, the probe's input and the plan it
# must give). The low rows and the held rows are pad1's measured 16g map on every one of them (the low bank is the same on
# every unit); the holes are each capacity's own where a unit gave them (16g: pad1, 9 + 2 + 139 MiB; 24g: pad2, 13 + 2 +
# 203 MiB) and pad1's on the two nobody measured.
MEASURED = ram_profiles.fixture('16g')
LOW_BANK = MEASURED['ddr_regions'][0]
LOW_GRANTS = [row for row in MEASURED['memory'] if row[0] < (1 << 32)]
HELD = list(MEASURED['reserved_memory'])
HIGH_HOLES = [(base, base + size) for base, size in MEASURED['holes']]
SKUS = ram_profiles.names()


class Fdt:
    def __init__(self):
        self.struct = bytearray()
        self.strings = bytearray()
        self.names = {}

    def u32(self, value):
        self.struct += struct.pack('>I', value)

    def begin(self, name):
        self.u32(1)
        self.struct += name.encode() + b'\0'
        self.struct += bytes(-len(self.struct) % 4)

    def end(self):
        self.u32(2)

    def prop(self, name, value):
        if name not in self.names:
            self.names[name] = len(self.strings)
            self.strings += name.encode() + b'\0'
        self.u32(3)
        self.struct += struct.pack('>II', len(value), self.names[name])
        self.struct += value
        self.struct += bytes(-len(self.struct) % 4)

    def cells(self):
        self.prop('#address-cells', struct.pack('>I', 2))
        self.prop('#size-cells', struct.pack('>I', 2))

    def build(self, banks, grants, held=(), memreserve=(), ddr=True, nodes=()):
        self.begin('')
        self.cells()
        if ddr:
            self.begin('ddr-regions')
            for i, (base, size) in enumerate(banks):
                self.prop(f'region{i}', struct.pack('>QQ', base, size))
            self.end()
        self.begin('memory')
        self.prop('device_type', b'memory\0')
        self.prop('reg', b''.join(struct.pack('>QQ', base, size) for base, size in grants))
        self.end()
        self.begin('reserved-memory')
        self.cells()
        for i, (base, size) in enumerate(held):
            self.begin(f'held-{i}@{base:x}')
            self.prop('reg', struct.pack('>QQ', base, size))
            self.end()
        for name, base, size, status in nodes:      # named reserved-memory children, with an optional status string
            self.begin(name)
            self.prop('reg', struct.pack('>QQ', base, size))
            if status is not None:
                self.prop('status', status.encode() + b'\0')
            self.end()
        self.end()
        self.end()
        self.u32(9)
        reserves = b''.join(struct.pack('>QQ', base, size) for base, size in memreserve) + bytes(16)
        off_rsv = 40
        off_struct = off_rsv + len(reserves)
        off_strings = off_struct + len(self.struct)
        total = off_strings + len(self.strings)
        header = struct.pack('>10I', 0xd00dfeed, total, off_struct, off_strings, off_rsv, 17, 16, 0,
                             len(self.strings), len(self.struct))
        return header + reserves + self.struct + self.strings


def sku(name):
    # One fixture per capacity (tooling/adt/fixtures/<name>-*.json): its /ddr-regions banks and its /memory rows.
    fixture = ram_profiles.fixture(name)
    return list(fixture['ddr_regions']), list(fixture['memory'])


def conventional(banks):
    return [(base, size, 7) for base, size in banks]


class MemoryPlanFixtures(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mp = MemoryPlan()

    def build(self, name, used=120 * MiB):
        banks, grants = sku(name)
        fdt = Fdt().build(banks, grants, HELD)
        return self.mp.build(fdt, FDT_PA, conventional(banks), used)

    def assert_pram_outside_window(self, p):
        """The /pram panic region (1 MiB, 2 MiB-aligned: XNU maps it at every boot, test-adt-panic-pram.py) stays outside the
        managed window and inside MAIN. The window ends at /pram's start: no 2 MiB block-offset guard and no unmanaged tail
        between them (the 1 MiB tail above /pram stays unmanaged)."""
        self.assertEqual(p.pram_base % (2 * MiB), 0, '/pram stays 2 MiB-aligned')
        self.assertEqual(p.pram_base, p.main_end - 2 * MiB, '/pram is the block below MAIN\'s end')
        self.assertLessEqual(p.window_base + p.window_size, p.pram_base, 'the window never covers /pram')
        self.assertLessEqual(p.pram_base + 1 * MiB, p.main_end, '/pram (1 MiB) is inside MAIN')
        self.assertTrue(p.level != 0 or p.window_base + p.window_size == p.pram_base, 'L0: the window ends at /pram')

    def test_four_skus(self):
        """Each capacity's fixture is the probe's input, and the plan MemoryPlan builds from it is the fixture's `expected`
        (IMPL-WP8: the fixtures drive these tests; no SKU geometry is written here). The 24g row is the 24 GB unit's own
        plan since 2026-12-10 (24g-pad2-measured): its holes are 218 MiB where the inferred map had pad1's 150 MiB."""
        self.assertEqual(SKUS, ('8g', '12g', '16g', '24g'))
        for name in SKUS:
            fixture = ram_profiles.fixture(name)
            want = fixture['expected']
            holes = [(base, base + size) for base, size in fixture['holes']]
            with self.subTest(sku=name):
                p = self.build(name)
                self.assertEqual((p.level, p.reason), (want['level'], 0))
                self.assertEqual(p.window_base, want['window_base'])
                self.assertEqual(p.main_end, want['main_end'])
                self.assertEqual(p.window_size, want['window_bytes'])
                self.assertEqual(p.main_end - p.window_base, want['main_span'], 'MAIN is the span of the fixture')
                self.assertEqual(p.window_size, (want['main_span'] - 2 * MiB), 'the window is MAIN less 2 MiB')
                self.assertEqual(p.pram_base, want['pram_base'])
                self.assert_pram_outside_window(p)
                self.assertEqual((p.dram_base, p.dram_size), (want['dram_base'], want['dram_size']))
                self.assertEqual(p.dram_size, int(name[:-1]) * GiB)
                self.assertEqual(ranges(p, 'excluded'), [(a, b - a) for a, b in holes])
                self.assertEqual([(base, base + size) for base, size in want['excluded']], holes)
                self.assertEqual(p.usable, p.window_size - sum(b - a for a, b in holes))
                if 'usable' in want:                      # the unit's own /chosen piano-memory-plan (usable)
                    self.assertEqual(p.usable, want['usable'])
                self.assertGreater(p.low_count, 0)
                self.assertEqual(p.outside_bytes, sum(size for _, size in ranges(p, 'low')))
        self.assertGreaterEqual(self.build('16g').usable, 13 * GiB - 4 * MiB,
                                '16g never regresses below today\'s 13308 MiB window')
        self.assertEqual(self.build('16g').window_size, 14 * GiB - 2 * MiB, 'pad1: the window top moved up 2 MiB (was 14 GiB - 4 MiB)')
        self.assertEqual(self.build('16g').pram_base, 0xbffe00000)

    def test_24g_is_the_measured_units_plan(self):
        """H3's 24g row is the 24 GB unit's own plan (24g-pad2-measured, STATUS-20261210 F1): banks 2 + 6 + 16 GiB and
        holes 13.02 + 2 + 203 MiB, usable 22,308.0 MiB under the window-at-/pram rule; the inferred map it replaces (2 + 6 + 8 + 8 GiB, pad1's holes)
        gave 22,374 MiB, 68 MiB the unit does not have. The unit's own probed plan (4 MiB window headroom) read usable
        22,306.0 MiB; the rule that ends the window at /pram adds the 2 MiB block between them."""
        fixture = ram_profiles.fixture('24g')
        self.assertEqual((fixture['evidence'], Path(ram_profiles.get('24g').path).name), ('measured', '24g-pad2-measured.json'))
        self.assertEqual([size for _, size in fixture['ddr_regions']], [2 * GiB, 6 * GiB, 16 * GiB])
        p = self.build('24g')
        self.assertEqual([(base, base + size) for base, size in ranges(p, 'banks')],
                         [(0x80000000, 0x100000000), (0x880000000, 0xa00000000), (0xa00000000, 0xe00000000)])
        self.assertEqual((p.window_base, p.window_size, p.main_end, p.pram_base, p.usable),
                         (0x880000000, 0x57fe00000, 0xe00000000, 0xdffe00000, 0x5723fc000))
        self.assertEqual(round(p.usable / MiB, 1), 22308.0)
        self.assertEqual(p.usable - 2 * MiB, ram_profiles.fixture('24g')['expected']['usable_measured_under_4mib_rule'], 'the measured plan, 2 MiB lower')
        self.assert_pram_outside_window(p)
        self.assertEqual(sum(size for _, size in ranges(p, 'excluded')) / MiB, 218.015625)
        self.assertEqual(round((22 * GiB - 4 * MiB - sum(b - a for a, b in HIGH_HOLES)) / MiB), 22374, 'what the inferred row gave')
        self.assertEqual(p.low_count, 11, 'pad1\'s measured low rows: the low bank is the same on every unit')
        self.assertEqual([row for row in ranges(p, 'low')], ranges(self.build('16g'), 'low'))

    def test_no_fdt_is_l1(self):
        banks, _ = sku('16g')
        p = self.mp.build(None, 0, conventional(banks), 120 * MiB)
        self.assertEqual((p.level, p.reason), (1, 1))
        self.assertGreaterEqual(p.window_size, 13 * GiB - 8 * MiB)
        self.assertEqual(p.outside_count, 0)

    def test_l1_aligns_inside_an_unaligned_run(self):
        """Review P1-3: a legal conventional run [0x8c0001000, 0xbffe01000) at the normal KC block offset 0x4000. L1 sized the
        window from the run's length while aligning its base up and /pram down, crossed /pram by 16 KiB and refused the whole
        plan (NO WINDOW); the window is the whole blocks between the aligned base and /pram."""
        run = [(0x8c0001000, 0xbffe01000 - 0x8c0001000, 7)]
        p = self.mp.build(None, 0, run, 120 * MiB, kernel_offset=0x4000)
        self.assertEqual((p.level, p.reason), (1, 1))
        self.assertEqual(p.window_base, 0x8c0204000)
        self.assertEqual(p.window_size, 0x33f800000)                   # 13304 MiB: one block less than the run less 4 MiB
        self.assertEqual((p.main_end, p.pram_base), (0xbffe01000, 0xbffc00000))
        self.assertLessEqual(p.window_base + p.window_size, p.pram_base)
        self.assertEqual((p.dram_base, p.dram_size), (0x8c0204000, 0xbffe01000 - 0x8c0204000))

    def test_l1_picks_the_run_by_its_aligned_window(self):
        """Several candidates: each is measured between its aligned base and its /pram before one is chosen. A (4 GiB + 4 KiB, off
        its block) gives 4090 MiB: more than a run 4 MiB shorter (B), less than B at 4 GiB, which is 4 KiB shorter than A. By the
        runs' raw lengths A won both times, with a window that crossed its own /pram: refused."""
        a = (0x8c0001000, 0x100001000, 7)                                # [0x8c0001000, 0x9c0002000)
        b = 0x9c2000000                                                 # B starts on a block, 512 MiB above A
        for b_size, base, size in ((0xffc00000, 0x8c0204000, 0xffa00000), (0x100000000, 0x9c2004000, 0xffc00000)):
            with self.subTest(b_size=hex(b_size)):
                p = self.mp.build(None, 0, [a, (b, b_size, 7)], 120 * MiB, kernel_offset=0x4000)
                self.assertEqual((p.level, p.reason), (1, 1))
                self.assertEqual((p.window_base, p.window_size), (base, size))
                self.assertLessEqual(p.window_base + p.window_size, p.pram_base)
                self.assertLess(p.pram_base, p.main_end)

    def test_malformed_fdt_is_l1(self):
        banks, _ = sku('16g')
        p = self.mp.build(b'not an fdt', FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual((p.level, p.reason), (1, 2))

    def test_short_structure_and_unterminated_values_are_l1(self):
        banks, grants = sku('16g')
        builder = Fdt()
        fdt = builder.build(banks, grants, HELD)
        short = bytearray(fdt)
        struct.pack_into('>I', short, 36, 0)
        p = self.mp.build(short, FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual((p.level, p.reason), (1, 2))
        bad_value = bytearray(fdt)
        marker = struct.pack('>III', 3, 7, builder.names['device_type'])
        at = bad_value.index(marker)
        struct.pack_into('>I', bad_value, at + 4, 0)
        p = self.mp.build(bad_value, FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual((p.level, p.reason), (1, 2))

    def test_fdt_outside_banks_is_l1(self):
        banks, grants = sku('16g')
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, 0x200000000, conventional(banks), 120 * MiB)
        self.assertEqual((p.level, p.reason), (1, 3))

    def test_grant_outside_uefi_is_l1(self):
        banks, grants = sku('16g')
        fdt = Fdt().build(banks, grants, HELD)
        efi = conventional(banks)
        efi[-1] = (efi[-1][0], efi[-1][1] // 2, 7)
        p = self.mp.build(fdt, FDT_PA, efi, 120 * MiB)
        self.assertEqual((p.level, p.reason), (1, 6))

    def test_129_low_runs_refuses_l0(self):
        banks, grants = sku('16g')
        low = [(0x83000000 + i * 2 * PAGE, PAGE) for i in range(129)]
        grants = low + [row for row in grants if row[0] >= (1 << 32)]
        fdt = Fdt().build(banks, grants, ())
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual((p.level, p.reason), (1, 7))

    def test_first_run_too_small_is_stranded(self):
        banks, _ = sku('16g')
        grants = list(LOW_GRANTS)
        grants += [(0x880000000, 4 * MiB), (0x8c0000000, 0xc00000000 - 0x8c0000000)]
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual(p.level, 0, p.reason)
        self.assertEqual(p.window_base, 0x8c0000000)
        self.assertEqual(p.stranded_bytes, 4 * MiB)
        self.assertEqual(p.excluded_count, 0)

    def test_three_gib_window(self):
        banks = [LOW_BANK, (0x880000000, 3 * GiB + 4 * MiB)]
        grants = list(LOW_GRANTS) + [(0x880000000, 3 * GiB + 4 * MiB)]
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 32 * MiB)
        self.assertEqual(p.level, 0, p.reason)
        self.assertEqual(p.window_size, 3 * GiB + 2 * MiB)
        self.assert_pram_outside_window(p)

    def test_window_floor_edge(self):
        """The smallest span that gives L0 is 3 GiB + 2 MiB (the window is the span less the block /pram sits in); a
        span of 3 GiB never reaches it: no L0, and no L1 window of 3 GiB either, so the plan is refused (level 255)."""
        for span, level in ((3 * GiB + 2 * MiB, 0), (3 * GiB, 255)):
            with self.subTest(span=hex(span)):
                banks = [LOW_BANK, (0x880000000, span)]
                grants = list(LOW_GRANTS) + [(0x880000000, span)]
                p = self.mp.build(Fdt().build(banks, grants, HELD), FDT_PA, conventional(banks), 32 * MiB)
                self.assertEqual(p.level, level, p.reason)
                if level == 0:
                    self.assertEqual(p.window_size, 3 * GiB)
                    self.assert_pram_outside_window(p)

    def test_non_page_hole_rounds_safely(self):
        banks, _ = sku('16g')
        grants = list(LOW_GRANTS)
        grants += [(0x880000000, 0x8af6fd123 - 0x880000000),
                   (0x8b0000123, 0xc00000000 - 0x8b0000123)]
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual(p.level, 0, p.reason)
        self.assertGreaterEqual(p.excluded_count, 1)
        for base, size in ranges(p, 'excluded'):
            self.assertEqual(base % PAGE, 0)
            self.assertEqual(size % PAGE, 0)
        excluded = ranges(p, 'excluded')
        self.assertTrue(any(base <= 0x8af6fd000 and base + size >= 0x8af6fe000 for base, size in excluded))
        self.assertLess(p.usable, p.window_size)

    def test_missing_ddr_regions_uses_uefi_banks(self):
        banks, grants = sku('16g')
        fdt = Fdt().build(banks, grants, HELD, ddr=False)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual(p.level, 0, p.reason)
        self.assertEqual(p.window_base, 0x880000000)

    def test_post_ebs_runtime_dma_and_heap_unknown(self):
        p = self.build('16g')
        final = []
        for base, size in sku('16g')[0]:
            end = base + size
            if base == 0x80000000:
                # PIL and Kernel are reclaimable boot data in the new FD; one runtime page is not.
                final += [(0x89e00000, 0xa7600000 - 0x89e00000, 4),
                          (0xa7600000, PAGE, 6, RUNTIME), (0xa7601000, 0xb8000000 - 0xa7601000, 4),
                          (0xbd930000, 0xd8000000 - 0xbd930000, 7)]
                # Add the other granted low areas; reserved/held bytes are already absent from p.low.
                final += [(0x81960000, 0x89e00000 - 0x81960000, 7),
                          (0xe3720000, 0x100000000 - 0xe3720000, 7)]
            else:
                final.append((base, size, 7))
        dma = [(0xd32dd000, PAGE)]
        self.assertTrue(self.mp.finalize(p, final, dma))
        self.assertEqual(ranges(p, 'kept'), dma)
        self.assertGreater(p.outside_count, 0)
        for base, size in ranges(p, 'outside'):
            self.assertFalse(base < 0xa7601000 and base + size > 0xa7600000, 'runtime page adopted')
            self.assertFalse(base < 0xd32de000 and base + size > 0xd32dd000, 'inherited DMA adopted')
        self.assertTrue(any(base < 0xb8000000 and base + size > 0xa8000000 for base, size in ranges(p, 'outside')),
                        'BsData Kernel row was not adopted')
        q = self.build('16g')
        self.assertTrue(self.mp.finalize(q, final, None))
        for base, size in ranges(q, 'outside'):
            self.assertFalse(base < 0xd8000000 and base + size > 0xbd930000, 'unknown-DMA heap adopted')

    def test_129_final_outside_runs_fails_closed(self):
        p = self.build('16g')
        final = [(0x89e00000 + i * 2 * PAGE, PAGE, 7) for i in range(129)]
        self.assertFalse(self.mp.finalize(p, final, []))
        self.assertEqual((p.outside_count, p.kept_count, p.outside_bytes), (0, 0, 0))


MPSS = (0x8ba00000, 0xf600000)                 # the DT's mpss node: reg 0x8ba00000 + 0xf600000, status "disabled", no-map
PIL_MODEM = (0x89e00000, 0x9b000000)           # the two spans the adoption may add (the FD row's modem span and pil-tail)
PIL_TAIL = (0x9ee00000, 0xa3400000)
PIL_PAGES = (PIL_MODEM[1] - PIL_MODEM[0] + PIL_TAIL[1] - PIL_TAIL[0]) // PAGE


class PilAdoptionFixtures(unittest.TestCase):
    """The REA-mem-pil-344 change: the FD's PIL_Reserved row is non-runtime EfiReservedMemoryType, so the modem span and the
    pil-tail were refused. MemoryPlanFinalizePil adopts them (88064 pages = 344 MiB) only when all of (a) the HOB FDT's mpss node
    says status = "disabled", (b) the bounded ADSP read says stopped, (c) the inherited-DMA list is known hold; every other
    state is today's result, field for field. The node zone, the 1 MiB at the row's end and ramoops/Demura are never adopted."""

    @classmethod
    def setUpClass(cls):
        cls.mp = MemoryPlan()

    def plan(self, status='disabled', name='mpss@8ba00000', reg=MPSS):
        return self.plan_nodes([(name, reg[0], reg[1], status)])

    def plan_nodes(self, nodes):
        banks, grants = sku('16g')
        fdt = Fdt().build(banks, grants, HELD, nodes=nodes)
        return self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB)

    def final_map(self):
        banks, _ = sku('16g')
        final = [(0x80000000, PIL_MODEM[0] - 0x80000000, 7),
                 (PIL_MODEM[0], 0xa3500000 - PIL_MODEM[0], 0, 0x400),         # the FD row, whole: node zone and remainder inside it
                 (0xa3500000, 0xc0000000 - 0xa3500000, 7)]
        return final + [(base, size, 7) for base, size in banks if base != 0x80000000]

    def outside(self, p):
        return ranges(p, 'outside')

    def test_status_disabled_mpss_is_released_by_the_build_only_when_disabled(self):
        held = self.plan(status='okay')
        none = self.plan(status=None)
        other = self.plan(name='modem@8ba00000')
        released = self.plan()
        for p in (held, none, other):
            self.assertEqual((p.level, p.pil_mpss_count), (0, 0))
            self.assertFalse(any(b < MPSS[0] + MPSS[1] and b + s > MPSS[0] for b, s in ranges(p, 'low')), 'mpss stays held')
        self.assertEqual(ranges(held, 'low'), ranges(none, 'low'))
        self.assertEqual(ranges(held, 'low'), ranges(other, 'low'))
        self.assertEqual((released.level, released.pil_mpss_count), (0, 1))
        self.assertIn((0x89d80000, PIL_MODEM[1] - 0x89d80000), ranges(released, 'low'))   # the modem span, whole
        self.assertEqual(released.outside_bytes - held.outside_bytes, MPSS[1])

    def test_stock_tree_mpss_rows_need_the_two_surveys(self):
        """Header-v4 installed boot: the real stock name with no status is one unproven row. Only stopped + stopped adopts;
        running or either unknown refuses and re-holds exactly as today. Stock + disabled and the UniXNU name need no survey."""
        for status in (None, 'okay'):
            with self.subTest(status=status):
                p = self.plan(status=status, name='mpss_region@8ba00000')
                self.assertEqual((p.level, p.pil_mpss_count, p.pil_mpss_unproven), (0, 1, 1))
                self.assertEqual(p.pil_mpss_node, b'mpss_region@8ba00000')
                self.assertTrue(self.mp.finalize(p, self.final_map(), [], ADSP_STOPPED, ADSP_STOPPED))
                self.assertEqual((p.pil_pages, p.pil_gate), (PIL_PAGES, PIL_MPSS | PIL_ADSP | PIL_DMA | PIL_ADOPTED))
        for verdict in (ADSP_RUNNING, ADSP_UNKNOWN):
            with self.subTest(verdict=verdict):
                p = self.plan(status=None, name='mpss_region@8ba00000')
                today = self.plan(status='okay')
                self.assertTrue(self.mp.finalize(today, self.final_map(), []))
                self.assertTrue(self.mp.finalize(p, self.final_map(), [], ADSP_STOPPED, verdict))
                self.assertEqual((p.pil_pages, p.pil_gate & (PIL_MPSS | PIL_ADOPTED)), (0, 0))
                self.assertEqual(ranges(p, 'outside'), ranges(today, 'outside'))
        p = self.plan(status='disabled', name='mpss_region@8ba00000')
        self.assertEqual((p.pil_mpss_count, p.pil_mpss_unproven), (1, 0))
        self.assertTrue(self.mp.finalize(p, self.final_map(), [], ADSP_STOPPED, ADSP_RUNNING))
        self.assertEqual(p.pil_pages, PIL_PAGES, 'stock + disabled is the established route and ignores the MPSS verdict')
        p = self.plan(status='okay')
        self.assertEqual((p.pil_mpss_count, p.pil_mpss_unproven), (0, 0), 'plain mpss@ + okay never takes the survey route')

    def test_stock_tree_rows_through_the_legacy_wrapper_fail_closed(self):
        """MemoryPlanFinalizePil (no MPSS verdict) must never adopt unproven stock-name rows, even with the ADSP stopped and the
        DMA list known; the disabled route through the same wrapper is unchanged (a56c review 12-10: it passed STOPPED)."""
        p = self.plan(status=None, name='mpss_region@8ba00000')
        today = self.plan(status='okay')
        self.assertTrue(self.mp.finalize(today, self.final_map(), []))
        self.assertTrue(self.mp.finalize(p, self.final_map(), [], ADSP_STOPPED))
        self.assertEqual((p.pil_pages, p.pil_gate & (PIL_MPSS | PIL_ADOPTED)), (0, 0))
        self.assertEqual(ranges(p, 'outside'), ranges(today, 'outside'))
        d = self.plan()
        self.assertTrue(self.mp.finalize(d, self.final_map(), [], ADSP_STOPPED))
        self.assertEqual(d.pil_pages, PIL_PAGES, 'the disabled route through the wrapper still adopts')

    def test_stock_tree_bad_rows_and_two_candidates_stay_held(self):
        for reg in ((PIL_MODEM[1], 0x80000), (MPSS[0], 0x20000000), (0x8000000, 0x1000)):
            with self.subTest(reg=hex(reg[0])):
                p = self.plan(status=None, name='mpss_region@8ba00000', reg=reg)
                self.assertEqual(p.pil_mpss_count, 0)
        stock = ('mpss_region@8ba00000', MPSS[0], MPSS[1], None)
        disabled = ('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')
        for nodes in ((stock, stock), (disabled, stock)):
            with self.subTest(nodes=len(nodes)):
                p = self.plan_nodes(nodes)
                self.assertEqual((p.level, p.pil_mpss_count, p.pil_mpss_unproven), (0, 0, 0))
                self.assertTrue(self.mp.finalize(p, self.final_map(), [], ADSP_STOPPED, ADSP_STOPPED))
                self.assertEqual((p.pil_pages, p.pil_gate & PIL_MPSS), (0, 0))

    def test_a_disabled_mpss_outside_the_modem_span_stays_held(self):
        for reg in ((0x9b000000, 0x80000), (0x8ba00000, 0x20000000), (0x8000000, 0x1000)):
            with self.subTest(reg=hex(reg[0])):
                p = self.plan(reg=reg)
                self.assertEqual(p.pil_mpss_count, 0)

    def test_three_gates_adopt_88064_pages(self):
        base = self.plan()
        today = self.plan(status='okay')
        self.assertTrue(self.mp.finalize(today, self.final_map(), []))
        self.assertTrue(self.mp.finalize(base, self.final_map(), [], ADSP_STOPPED))
        self.assertEqual((base.pil_pages, base.pil_gate), (PIL_PAGES, PIL_MPSS | PIL_ADSP | PIL_DMA | PIL_ADOPTED))
        self.assertEqual(PIL_PAGES, 88064)
        self.assertEqual(base.outside_bytes - today.outside_bytes, 88064 * PAGE)
        self.assertEqual(base.outside_bytes - today.outside_bytes, 344 * MiB)
        spans = [(a, b) for a, b in ((PIL_MODEM[0], PIL_MODEM[1]), (PIL_TAIL[0], PIL_TAIL[1]))]
        for a, b in spans:
            self.assertTrue(any(base_ <= a and b <= base_ + size for base_, size in self.outside(base)), f'{a:#x}..{b:#x} adopted whole')
        for a, b in ((0x9b000000, 0x9ee00000), (0xa3400000, 0xa7000000)):     # the node zone; the remainder, ramoops and Demura
            self.assertFalse(any(base_ < b and base_ + size > a for base_, size in self.outside(base)), f'{a:#x}..{b:#x} stays out')
        # The two spans are runs of their own (the console's per-run lines read 70144 and 17920 pages), never merged into a neighbour.
        self.assertIn((PIL_MODEM[0], 70144 * PAGE), self.outside(base))
        self.assertIn((PIL_TAIL[0], 17920 * PAGE), self.outside(base))
        self.assertEqual(self.outside(base), sorted(self.outside(base)))
        # Today's outside runs are inside the adopted ones: nothing was lost.
        for a, size in self.outside(today):
            self.assertTrue(any(b <= a and a + size <= b + s for b, s in self.outside(base)))

    def test_known_positive_refusals_are_todays_result(self):
        today = self.plan(status='okay')
        self.assertTrue(self.mp.finalize(today, self.final_map(), []))
        for name, adsp, dma in (('ADSP running', ADSP_RUNNING, []), ('ADSP unknown or timed out', ADSP_UNKNOWN, []),
                                ('DMA list unknown', ADSP_STOPPED, None), ('no ADSP read', None, [])):
            with self.subTest(name):
                p = self.plan()
                self.assertTrue(self.mp.finalize(p, self.final_map(), dma, adsp))
                self.assertEqual(ranges(p, 'outside'), ranges(today, 'outside') if dma is not None else ranges(p, 'outside'))
                self.assertEqual(p.pil_pages, 0)
                self.assertFalse(p.pil_gate & PIL_ADOPTED)
                if dma is not None:
                    self.assertEqual((p.outside_bytes, p.kept_count), (today.outside_bytes, today.kept_count))
        # mpss okay: unchanged whatever the ADSP says.
        for adsp in (ADSP_STOPPED, ADSP_RUNNING, ADSP_UNKNOWN):
            p = self.plan(status='okay')
            self.assertTrue(self.mp.finalize(p, self.final_map(), [], adsp))
            self.assertEqual((ranges(p, 'outside'), p.pil_pages, p.pil_gate & (PIL_MPSS | PIL_ADOPTED)),
                             (ranges(today, 'outside'), 0, 0))
        # The unknown-DMA fail-closed heap hole is today's too: no heap run, and no PIL page either.
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, self.final_map(), None, ADSP_STOPPED))
        self.assertEqual(p.pil_pages, 0)
        for base, size in ranges(p, 'outside'):
            self.assertFalse(base < 0xd8000000 and base + size > 0xbd930000, 'unknown-DMA heap adopted')
            self.assertFalse(base < PIL_MODEM[1] and base + size > PIL_MODEM[0] + 0x1000000 and base >= PIL_MODEM[0], 'PIL page adopted')

    def test_a_runtime_reserved_pil_page_is_never_adopted(self):
        final = self.final_map()
        final[1:2] = [(PIL_MODEM[0], 0x1000, 0, 0x400 | RUNTIME), (PIL_MODEM[0] + 0x1000, 0xa3500000 - PIL_MODEM[0] - 0x1000, 0, 0x400)]
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, final, [], ADSP_STOPPED))
        self.assertEqual(p.pil_pages, PIL_PAGES - 1)
        self.assertFalse(any(b < PIL_MODEM[0] + 0x1000 and b + s > PIL_MODEM[0] for b, s in ranges(p, 'outside')))

    def test_a_dma_page_inside_a_span_is_kept_and_not_counted(self):
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, self.final_map(), [(0xa0000800, 0x1000)], ADSP_STOPPED))
        self.assertEqual(p.pil_pages, PIL_PAGES - 2)
        self.assertEqual(ranges(p, 'kept'), [(0xa0000000, 0x2000)])

    def test_the_placeholders_carry_only_what_the_outside_runs_say(self):
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, self.final_map(), [], ADSP_STOPPED))
        banks, excluded, outside, kept, summary = self.mp.encode(p)
        self.assertEqual(struct.unpack_from('<I', summary, 16)[0], p.outside_count)
        self.assertEqual(struct.unpack_from('<Q', summary, 56)[0], p.outside_bytes)
        for i, (base, size) in enumerate(ranges(p, 'outside')):
            self.assertEqual(struct.unpack_from('<QQ', outside, 16 * i), (base, size))


L0_RUNS = [(0x880000000, 0x8af6fd000 - 0x880000000), (0x8b0000000, 0x8b5500000 - 0x8b0000000),
           (0x8b5700000, 0x8b7500000 - 0x8b5700000), (0x8c0000000, 0xbffe00000 - 0x8c0000000)]
L1_RUN = (0x8c0004000, 0x33fc00000)                                     # today's window: 13308 MiB at the KC's block offset


class MemoryPlanTakeFixtures(unittest.TestCase):
    """Phase A, the allocation. The first MEM RAM image (2026-12-08 03:41) brought no gadget up and never returned to fastboot;
    the one path that does exactly that without reaching XNU is an L0 run the firmware refuses at its address (DarwinBoot's
    `boot refused`). A refused run now completes the boot as L1 from the same map, with the placeholders holding that L1 plan."""

    @classmethod
    def setUpClass(cls):
        cls.mp = MemoryPlan()

    def l0(self, offset=0x4000):
        banks, grants = sku('16g')
        return self.mp.build(Fdt().build(banks, grants, HELD), FDT_PA, conventional(banks), 120 * MiB, kernel_offset=offset)

    def test_l0_is_taken_as_built(self):
        p = self.l0()
        self.assertEqual((p.level, ranges(p, 'high')), (0, L0_RUNS))
        before = bytes(p)
        outcome, held, refused, refused_status, status, calls = self.mp.take(p, conventional(sku('16g')[0]), kernel_offset=0x4000)
        self.assertEqual((outcome, held, refused, refused_status, status), (TAKEN_AS_BUILT, 4, 0, 0, 0))
        self.assertEqual(calls, [('take', base, size) for base, size in L0_RUNS])   # at the address, nothing given back
        self.assertEqual(bytes(p), before, 'the normal L0 path leaves the plan as built')

    def test_refused_run_2_is_l1(self):
        p = self.l0()
        outcome, held, refused, refused_status, status, calls = self.mp.take(
            p, conventional(sku('16g')[0]), refuse={0x8b5700000}, kernel_offset=0x4000)
        self.assertEqual((outcome, held, refused, refused_status, status), (TAKEN_AS_L1, 1, 2, OUT_OF_RESOURCES, OUT_OF_RESOURCES))
        self.assertEqual(calls, [('take', *L0_RUNS[0]), ('take', *L0_RUNS[1]), ('take', *L0_RUNS[2]),
                                 ('give', *L0_RUNS[0]), ('give', *L0_RUNS[1]),
                                 ('replan', 2, OUT_OF_RESOURCES), ('take', *L1_RUN)])
        self.assertEqual((p.level, p.reason), (1, 8))                    # L1 for PLACEMENT: the run could not be placed
        self.assertEqual((p.window_base, p.window_size, p.main_end, p.pram_base, p.usable),
                         (0x8c0004000, 0x33fc00000, 0xc00000000, 0xbffe00000, 0x33fc00000))
        self.assertEqual((p.high_count, ranges(p, 'high')), (1, [L1_RUN]))
        self.assertEqual((p.bank_count, ranges(p, 'banks')), (1, [(0x8c0004000, 0x33fffc000)]))
        self.assertEqual((p.excluded_count, p.low_count, p.outside_count, p.kept_count, p.outside_bytes), (0, 0, 0, 0, 0))
        # The fallback L1 is today's geometry: the plan MemoryPlanBuild gives without an FDT, bar the reason.
        direct = self.mp.build(None, 0, conventional(sku('16g')[0]), 120 * MiB, kernel_offset=0x4000)
        self.assertEqual((direct.level, direct.reason), (1, 1))
        for field in ('window_base', 'window_size', 'main_end', 'pram_base', 'dram_base', 'dram_size', 'usable', 'bank_count',
                      'excluded_count', 'low_count', 'high_count'):
            self.assertEqual(getattr(p, field), getattr(direct, field), field)
        for name in ('banks', 'high', 'excluded', 'low', 'outside', 'kept'):
            self.assertEqual(ranges(p, name), ranges(direct, name), name)
        # The placeholders hold the L1 plan: one bank, no hole, no outside run, a level-1 summary.
        banks, excluded, outside, kept, summary = self.mp.encode(p)
        self.assertEqual((banks[:16], banks[16:]), (struct.pack('<QQ', 0x8c0004000, 0x33fffc000), bytes(16 * 15)))
        self.assertEqual((excluded, outside, kept), (bytes(16 * 16), bytes(128 * 16), bytes(16 * 16)))
        self.assertEqual(struct.unpack_from('<4I', summary), (1, 1, 1, 0))
        self.assertEqual(struct.unpack_from('<Q', summary, 24)[0], 0x8c0004000)
        self.assertEqual(struct.unpack_from('<Q', summary, 32)[0], 0x33fc00000)

    def test_refused_last_run_is_l1(self):
        p = self.l0()
        outcome, held, refused, _, status, calls = self.mp.take(
            p, conventional(sku('16g')[0]), refuse={0x8c0000000}, kernel_offset=0x4000)
        self.assertEqual((outcome, held, refused, status), (TAKEN_AS_L1, 1, 3, OUT_OF_RESOURCES))
        self.assertEqual(calls, [('take', *run) for run in L0_RUNS] + [('give', *run) for run in L0_RUNS[:3]] +
                         [('replan', 3, OUT_OF_RESOURCES), ('take', *L1_RUN)])
        self.assertEqual((p.level, ranges(p, 'high')), (1, [L1_RUN]))

    def test_refused_l1_run_holds_nothing(self):
        p = self.l0()
        outcome, held, refused, _, status, calls = self.mp.take(
            p, conventional(sku('16g')[0]), refuse={0x880000000, 0x8c0004000}, kernel_offset=0x4000)
        self.assertEqual((outcome, held, refused, status), (TAKEN_NOT, 0, 0, OUT_OF_RESOURCES))
        self.assertEqual(calls, [('take', *L0_RUNS[0]), ('replan', 0, OUT_OF_RESOURCES), ('take', *L1_RUN)])
        self.assertEqual((p.level, p.reason, p.high_count), (1, 8, 1))  # the plan is L1, but its one run is not held

    def test_l1_plan_refused_is_a_refusal(self):
        banks, _ = sku('16g')
        p = self.mp.build(None, 0, conventional(banks), 120 * MiB, kernel_offset=0x4000)
        self.assertEqual((p.level, p.high_count), (1, 1))
        outcome, held, refused, refused_status, status, calls = self.mp.take(
            p, conventional(banks), refuse={L1_RUN[0]}, kernel_offset=0x4000)
        self.assertEqual((outcome, held, refused, refused_status, status), (TAKEN_NOT, 0, 0, OUT_OF_RESOURCES, OUT_OF_RESOURCES))
        self.assertEqual(calls, [('take', *L1_RUN)])                      # one run: no fallback to announce

    def test_map_without_an_l1_window_is_a_refusal(self):
        banks = [LOW_BANK, (0x880000000, 4 * GiB)]
        grants = list(LOW_GRANTS) + [(0x880000000, 4 * GiB)]
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB, kernel_offset=0x4000)
        self.assertEqual((p.level, p.window_size), (0, 4 * GiB - 2 * MiB))
        outcome, held, refused, _, status, calls = self.mp.take(p, conventional(banks), refuse={0x880000000}, kernel_offset=0x4000)
        # L1 needs 3 GiB at or above 0x8c0000000; the run above it is 0x8c0000000..0x980000000 less its alignment: 3054 MiB.
        self.assertEqual((outcome, held, refused, status), (TAKEN_NOT, 0, 0, OUT_OF_RESOURCES))
        self.assertEqual(calls, [('take', 0x880000000, 4 * GiB - 2 * MiB)])           # the run, clipped to its window
        self.assertEqual((p.level, p.reason, p.high_count, p.window_size), (255, 8, 0, 0))


HELD_NONE, HELD_MIXED, HELD_RUNTIME = 0xff, 0xfe, 0x80
BANK0 = (0x80000000, 2 * GiB)
PIL_ROW = (PIL_MODEM[0], 0xa3500000 - PIL_MODEM[0], 0)            # the FD's reserved PIL row as the final map shows it


class HeldListFixtures(unittest.TestCase):
    """The held list DarwinBoot 0006 publishes in /chosen/darwinboot-memory-held (STATUS-20261210 E4): the DRAM below
    4 GiB less the adopted outside runs, as maximal runs, each with the type the FINAL EFI map showed over it. A boot
    printed its adopted runs and its kept DMA pairs only; the rest of the low bank had to be derived on a host. The type
    is the map's answer, never an inference: one EFI type, the runtime bit, MIXED where the map says more than one thing
    or describes a run only partly, NONE where it has no descriptor over the run."""

    @classmethod
    def setUpClass(cls):
        cls.mp = MemoryPlan()

    def plan(self):
        """The 16g fixture's DT with its disabled mpss node: the modem span and the pil-tail are low candidates."""
        banks, grants = sku('16g')
        return self.mp.build(Fdt().build(banks, grants, HELD, nodes=[('mpss@8ba00000', MPSS[0], MPSS[1], 'disabled')]),
                             FDT_PA, conventional(banks), 120 * MiB)

    @staticmethod
    def final(low):
        """A final map: the high banks conventional, `low` in the low bank; nothing else there is described."""
        return [(base, size, 7) for base, size in sku('16g')[0] if base >= (1 << 32)] + list(low)

    @staticmethod
    def adopted_plan(banks, outside):
        """An L0 plan with these banks and adopted runs, as a finalize leaves it (level, banks, outside; nothing else)."""
        plan = Plan()
        plan.level = 0
        plan.bank_count = len(banks)
        for index, (base, size) in enumerate(banks):
            plan.banks[index] = Range(base, size)
        plan.outside_count = len(outside)
        for index, (base, size) in enumerate(outside):
            plan.outside[index] = Range(base, size)
        return plan

    def test_adopted_and_held_are_the_low_bank(self):
        low = [(0x89d80000, 0x80000, 7), PIL_ROW]
        efi = self.final(low)
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, efi, [], ADSP_STOPPED))
        self.assertEqual(ranges(p, 'outside'), [(0x89d80000, 0x80000), (PIL_MODEM[0], PIL_MODEM[1] - PIL_MODEM[0]),
                                                (PIL_TAIL[0], PIL_TAIL[1] - PIL_TAIL[0])])
        held, total = self.mp.held(p, efi)
        # Below the first run the map says nothing (none); the node zone between the two spans is under the map's one
        # reserved descriptor (type 0); the rest of the bank that descriptor covers for 1 MiB only (mixed).
        self.assertEqual((total, held), (3, [
            (0x80000000, 0x89d80000 - 0x80000000, HELD_NONE),
            (PIL_MODEM[1], 0x9ee00000 - PIL_MODEM[1], 0),
            (PIL_TAIL[1], BANK0[0] + BANK0[1] - PIL_TAIL[1], HELD_MIXED)]))
        self.assertEqual(sum(size for _, size, _ in held) + p.outside_bytes, BANK0[1])

    def test_a_refused_gate_holds_the_spans(self):
        efi = self.final([(0x89d80000, 0x80000, 7), PIL_ROW])
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, efi, [], ADSP_RUNNING))
        self.assertEqual(ranges(p, 'outside'), [(0x89d80000, 0x80000)])
        held, total = self.mp.held(p, efi)
        self.assertEqual(total, 2)
        self.assertEqual(held[0], (0x80000000, 0x89d80000 - 0x80000000, HELD_NONE))
        self.assertEqual(held[1], (PIL_MODEM[0], BANK0[0] + BANK0[1] - PIL_MODEM[0], HELD_MIXED))
        self.assertEqual(sum(size for _, size, _ in held) + p.outside_bytes, BANK0[1])

    def test_the_types_are_the_maps(self):
        def held_over(low):
            efi = self.final(low)
            p = self.plan()
            self.assertTrue(self.mp.finalize(p, efi, [], ADSP_STOPPED))
            return self.mp.held(p, efi)[0]

        zone = (0x9b000000, 0x9ee00000 - 0x9b000000, 0)
        # Every byte of the node zone under one reserved descriptor: type 0.
        self.assertIn(zone, held_over([(0x89d80000, 0x80000, 7), (PIL_MODEM[0], PIL_MODEM[1] - PIL_MODEM[0], 0), zone,
                                       (PIL_TAIL[0], PIL_TAIL[1] - PIL_TAIL[0], 0)]))
        # Two descriptors of different types over it: mixed.
        self.assertIn((zone[0], zone[1], HELD_MIXED),
                      held_over([(0x89d80000, 0x80000, 7), (PIL_MODEM[0], PIL_MODEM[1] - PIL_MODEM[0], 0),
                                 (0x9b000000, 0x1000000, 0), (0x9c000000, 0x9ee00000 - 0x9c000000, 11),
                                 (PIL_TAIL[0], PIL_TAIL[1] - PIL_TAIL[0], 0)]))
        # One type over it, the same two descriptors: that type again (the split alone makes nothing mixed).
        self.assertIn((zone[0], zone[1], 3),
                      held_over([(0x89d80000, 0x80000, 7), (PIL_MODEM[0], PIL_MODEM[1] - PIL_MODEM[0], 0),
                                 (0x9b000000, 0x1000000, 3), (0x9c000000, 0x9ee00000 - 0x9c000000, 3),
                                 (PIL_TAIL[0], PIL_TAIL[1] - PIL_TAIL[0], 0)]))
        # A runtime page inside the adopted modem span is a held run of its own: the map's type with the runtime bit on.
        self.assertIn((0x90000000, PAGE, 7 | HELD_RUNTIME),
                      held_over([(0x89d80000, 0x80000, 7), (PIL_MODEM[0], 0x90000000 - PIL_MODEM[0], 0),
                                 (0x90000000, PAGE, 7, RUNTIME), (0x90001000, 0xa3500000 - 0x90001000, 0)]))
        # A page of a type the byte cannot carry, inside the span: mixed, never a wrong number.
        self.assertIn((0x90000000, PAGE, HELD_MIXED),
                      held_over([(0x89d80000, 0x80000, 7), (PIL_MODEM[0], 0x90000000 - PIL_MODEM[0], 0),
                                 (0x90000000, PAGE, 0x1234), (0x90001000, PIL_MODEM[1] - 0x90001000, 0), zone,
                                 (PIL_TAIL[0], PIL_TAIL[1] - PIL_TAIL[0], 0)]))

    def test_a_list_over_the_capacity_is_never_truncated(self):
        """31 adopted odd pages of the bank's start leave exactly 32 held runs, and the 32 records hold them; one more
        adopted page leaves 33, and the property is then the single row (0, N, none): N runs are held, none is listed."""
        banks = [BANK0]
        outside = [(BANK0[0] + (2 * i + 1) * PAGE, PAGE) for i in range(31)]
        held, total = self.mp.held(self.adopted_plan(banks, outside), conventional(banks))
        self.assertEqual((total, len(held)), (32, 32))
        self.assertEqual((held[0][:2], held[-1][:2]), ((BANK0[0], PAGE), (BANK0[0] + 62 * PAGE, 2 * GiB - 62 * PAGE)))
        self.assertEqual(sum(size for _, size, _ in held) + 31 * PAGE, BANK0[1])
        held, total = self.mp.held(self.adopted_plan(banks, outside + [(BANK0[0] + 63 * PAGE, PAGE)]), conventional(banks))
        self.assertEqual((total, held), (33, [(0, 33, HELD_NONE)]))

    def test_two_low_banks_and_the_edges_of_the_low_region(self):
        banks = [(0x80000000, 0x10000000), (0xc0000000, 0x40000000)]
        held, total = self.mp.held(self.adopted_plan(banks, [(0xc0001000, PAGE)]), conventional(banks))
        self.assertEqual((total, [(b, s, t) for b, s, t in held]), (3, [
            (0x80000000, 0x10000000, 7), (0xc0000000, PAGE, 7), (0xc0002000, 0x100000000 - 0xc0002000, 7)]))
        # A bank that crosses 4 GiB is listed up to 4 GiB; one off a page boundary rounds inward.
        held, total = self.mp.held(self.adopted_plan([(0x80000800, 0x100001000 - 0x80000800)], []), [(0x80000000, 4 * GiB, 7)])
        self.assertEqual((total, held), (1, [(0x80001000, 0x100000000 - 0x80001000, 7)]))

    def test_no_list_without_an_l0_plan_and_a_valid_map(self):
        banks, _ = sku('16g')
        self.assertIsNone(self.mp.held(self.mp.build(None, 0, conventional(banks), 120 * MiB), conventional(banks)))   # L1
        whole = self.adopted_plan([BANK0], [])
        self.assertEqual(self.mp.held(whole, conventional([BANK0])), ([(BANK0[0], BANK0[1], 7)], 1))   # a finalize that adopted nothing
        overlap = [(0x80000000, 2 * GiB, 7), (0x80000000, 2 * GiB, 7)]
        self.assertIsNone(self.mp.held(whole, overlap))                       # a malformed map
        self.assertIsNone(self.mp.held(whole, [(0x80000000, 2 * GiB + 1, 7)]))
        unsorted = self.adopted_plan([BANK0], [(0x90000000, PAGE), (0x88000000, PAGE)])
        self.assertIsNone(self.mp.held(unsorted, conventional([BANK0])))       # an outside list out of order
        twice = self.adopted_plan([BANK0], [(0x90000000, PAGE), (0x90000000, PAGE)])
        self.assertIsNone(self.mp.held(twice, conventional([BANK0])))          # an adopted run twice
        efi = self.final([(0x89d80000, 0x80000, 7), PIL_ROW])
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, efi, [], ADSP_STOPPED))
        before = bytes(p)
        self.assertEqual(len(self.mp.held(p, efi)[0]), 3)
        self.assertEqual(bytes(p), before, 'the plan is read, never written')

    def test_the_measured_units_console_against_its_plan(self):
        """The 24 GB unit (24g-pad2-measured): the 22 outside runs of its step-3 RAM console each lie inside a low candidate
        of its own DT, and with those runs as the final map the held list is their complement in the low bank: 22 runs of
        0x2f6d3000 bytes (758.8 MiB), the number STATUS-20261210 derived on the host. With the PIL gate closed (the unit's
        installed boot) 20 runs of 945.2 MiB are adopted - the captured outside_bytes - and 21 runs of 1,102.8 MiB are held.
        The model carries a type for the adopted pages only: every held run reads NONE here, none is invented."""
        fixture = ram_profiles.fixture('24g')
        want = fixture['expected']
        banks, grants = sku('24g')
        stock = ('mpss_region@8ba00000', MPSS[0], MPSS[1], None)     # ABL's stock tree: unproven, the stopped survey adopts
        adopted = fixture['adopted']
        spans = (PIL_MODEM[0], PIL_TAIL[0])
        efi = ([(base, size, 7) for base, size in banks if base >= (1 << 32)] +
               [(base, size, 0, 0x400) if base in spans else (base, size, 7) for base, size in adopted])
        dma = [(0xd2e1f000, PAGE), (0xd64d2000, 2 * PAGE)]           # the unit's kept pairs (darwinboot-memory-outside-kept)
        self.assertEqual((len(adopted), sum(size for _, size in adopted)), (22, want['adopted_bytes']))

        def plan():
            return self.mp.build(Fdt().build(banks, grants, list(fixture['reserved_memory']), nodes=[stock]),
                                 FDT_PA, conventional(banks), 120 * MiB)

        def closes(pil):
            """label = hw.memsize + holes + headroom + held, with hw.memsize = (usable + adopted) in pages: the tablet gate."""
            held, total = self.mp.held(pil, efi)
            memsize = (pil.usable // PAGE) * PAGE + pil.outside_bytes
            holes = sum(size for _, size in ranges(pil, 'excluded'))
            self.assertEqual(memsize + holes + (pil.main_end - pil.window_base - pil.window_size) + sum(size for _, size, _ in held),
                             24 * GiB)
            return held, total

        ram = plan()
        self.assertTrue(self.mp.finalize(ram, efi, dma, ADSP_STOPPED, ADSP_STOPPED))
        self.assertEqual((ram.pil_gate, ram.pil_pages), (PIL_MPSS | PIL_ADSP | PIL_DMA | PIL_ADOPTED, PIL_PAGES))
        self.assertEqual(ranges(ram, 'outside'), list(adopted))     # every run of the console is what its DT admits
        self.assertEqual(ranges(ram, 'kept'), dma)
        held, total = closes(ram)
        self.assertEqual((total, len(held), sum(size for _, size, _ in held)), (22, 22, 0x2f6d3000))
        self.assertEqual((held[0][:2], held[7][:2], held[-1][:2]),
                         ((0x80000000, 0x81a40000 - 0x80000000), (0xa7601000, PAGE), (0xf3800000, 0x100000000 - 0xf3800000)))
        self.assertEqual({kind for _, _, kind in held}, {HELD_NONE})
        self.assertEqual(sum(size for _, size, _ in held) / MiB, 758.82421875)
        # Held and adopted tile the low bank: sorted together they start at its base, end at its end and never overlap.
        both = sorted([(base, size) for base, size, _ in held] + list(adopted))
        self.assertEqual((both[0][0], both[-1][0] + both[-1][1]), (BANK0[0], BANK0[0] + BANK0[1]))
        self.assertTrue(all(a[0] + a[1] <= b[0] for a, b in zip(both, both[1:])))
        installed = plan()
        # The installed boot's gate word, 0x6 (mpss n, adsp y, dma y, adopted n): the span stays out.
        self.assertTrue(self.mp.finalize(installed, efi, [], ADSP_STOPPED, ADSP_RUNNING))
        self.assertEqual((installed.pil_gate, installed.pil_pages), (PIL_ADSP | PIL_DMA, 0))
        self.assertEqual((len(ranges(installed, 'outside')), installed.outside_bytes), (want['outside_count'], want['outside_bytes']))
        self.assertEqual(ranges(installed, 'outside'), [row for row in adopted if row[0] not in spans])
        self.assertEqual(installed.outside_bytes / MiB, 945.17578125)
        held, total = closes(installed)
        self.assertEqual((total, sum(size for _, size, _ in held)), (21, 0x44ed3000))
        self.assertEqual(sum(size for _, size, _ in held) / MiB, 1102.82421875)

    def test_the_driver_host_tests_copy_of_the_console_is_the_fixtures(self):
        """package/include/tests/piano_ram_host.cpp names the held list's complement from its own copy of the unit's 22 adopted
        runs (kPad2Adopted): that copy is the fixture's `adopted`, row for row."""
        text = (Path(__file__).resolve().parents[2] / 'package/include/tests/piano_ram_host.cpp').read_text()
        start = text.index('static const Range kPad2Adopted[] = {')
        rows = [(int(base, 16), int(size, 16)) for base, size in
                re.findall(r'\{(0x[0-9a-f]+)ull, (0x[0-9a-f]+)ull\}', text[start:text.index('};', start)])]
        self.assertEqual(rows, list(ram_profiles.fixture('24g')['adopted']))

    def test_the_property_round_trips_through_the_adt(self):
        """The placeholder adt_memory_plan adds (544 zeroed bytes) takes the encoded list unchanged; the six-name set does
        not change with it, and an ADT without it is still what it was."""
        import adt_memory_plan
        efi = self.final([(0x89d80000, 0x80000, 7), PIL_ROW])
        p = self.plan()
        self.assertTrue(self.mp.finalize(p, efi, [], ADSP_STOPPED))
        held, _ = self.mp.held(p, efi)
        raw = self.mp.encode_held(held)
        self.assertEqual(len(raw), 544)
        rows = [struct.unpack_from('<QQB', raw, 17 * i) for i in range(32)]
        self.assertEqual([row for row in rows if row[1]], held)             # a zeroed record ends the list
        self.assertEqual(rows[len(held):], [(0, 0, 0)] * (32 - len(held)))
        self.assertEqual((raw[16], raw[17 + 16]), (HELD_NONE, 0))
        six = adt_memory_plan.add_memory_plan_placeholders(adt_fixtures_old_tree())
        self.assertEqual(adt_memory_plan.optional_properties(six), {})
        seven = adt_memory_plan.add_optional_placeholders(six, ['darwinboot-memory-held'])
        self.assertEqual(adt_memory_plan.optional_properties(seven), {'darwinboot-memory-held': bytes(544)})
        self.assertTrue(adt_memory_plan.has_memory_plan(seven))
        self.assertEqual(adt_memory_plan.memory_plan_properties(seven), adt_memory_plan.memory_plan_properties(six))
        tree = bytearray(seven)
        at = tree.index(b'darwinboot-memory-held\0') + 36
        tree[at:at + 544] = raw
        self.assertEqual(adt_memory_plan.optional_properties(bytes(tree))['darwinboot-memory-held'], raw)


def adt_fixtures_old_tree():
    """/chosen of test-adt-memory-plan.py's old tree (an ADT before the placeholders), by that file's own builder."""
    spec = importlib.util.spec_from_file_location('adt_fixtures', Path(__file__).resolve().parent / 'test-adt-memory-plan.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.old_tree()


if __name__ == '__main__':
    unittest.main(verbosity=2)
