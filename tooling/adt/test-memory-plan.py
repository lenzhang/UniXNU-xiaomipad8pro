#!/usr/bin/env python3
"""MemoryPlan host fixtures: measured 16g, inferred 24/12/8g and adversarial FDT/EFI maps."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from memory_plan import MemoryPlan, ranges, TAKEN_AS_BUILT, TAKEN_AS_L1, TAKEN_NOT, OUT_OF_RESOURCES

MiB = 1 << 20
GiB = 1 << 30
PAGE = 4096
RUNTIME = 1 << 63
FDT_PA = 0x81a00000
LOW_BANK = (0x80000000, 2 * GiB)
LOW_GRANTS = [
    (0x81960000, 0x81a00000), (0x81a40000, 0x81c00000), (0x81cf4800, 0x81d00000),
    (0x82460000, 0x824a0000), (0x84800000, 0x84a00000), (0x89d80000, 0x9b000000),
    (0x9ee00000, 0xb8000000), (0xbd980000, 0xd4e23000), (0xd5100000, 0xd8000000),
    (0xe3720000, 0xf3800000), (0xfc400000, 0xfc800000), (0xff300000, 0xff800000),
]
HELD = [(0xa3500000, 0x400000), (0xd4e23000, 0x2e0000), (0xfc800000, 0x2b00000)]
HIGH_HOLES = [(0x8af6fd000, 0x8b0000000), (0x8b5500000, 0x8b5700000), (0x8b7500000, 0x8c0000000)]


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

    def build(self, banks, grants, held=(), memreserve=(), ddr=True):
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
    # The low map and the three high holes are pad1's measured 2026-11-10 map. Other capacities are inferred fixtures.
    high = [(0x880000000, 0x8af6fd000), (0x8b0000000, 0x8b5500000), (0x8b5700000, 0x8b7500000)]
    if name == '16g':
        banks = [LOW_BANK, (0x880000000, 6 * GiB), (0xa00000000, 8 * GiB)]
        high.append((0x8c0000000, 0xc00000000))
    elif name == '24g':
        banks = [LOW_BANK, (0x880000000, 6 * GiB), (0xa00000000, 8 * GiB), (0xc00000000, 8 * GiB)]
        high.append((0x8c0000000, 0xe00000000))
    elif name == '12g':
        banks = [LOW_BANK, (0x880000000, 4 * GiB), (0x980000000, 6 * GiB)]
        high.append((0x8c0000000, 0xb00000000))
    elif name == '8g':
        banks = [LOW_BANK, (0x880000000, 2 * GiB), (0x900000000, 4 * GiB)]
        high.append((0x8c0000000, 0xa00000000))
    else:
        raise ValueError(name)
    grants = [(a, b - a) for a, b in LOW_GRANTS + high]
    return banks, grants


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

    def test_four_skus(self):
        expected = {'16g': (0xc00000000, 14 * GiB), '24g': (0xe00000000, 22 * GiB),
                    '12g': (0xb00000000, 10 * GiB), '8g': (0xa00000000, 6 * GiB)}
        for name, (top, span) in expected.items():
            with self.subTest(sku=name):
                p = self.build(name)
                self.assertEqual(p.level, 0, p.reason)
                self.assertEqual(p.window_base, 0x880000000)
                self.assertEqual(p.main_end, top)
                self.assertEqual(p.window_size, span - 4 * MiB)
                self.assertEqual(p.pram_base, top - 2 * MiB)
                self.assertEqual(p.dram_base, 0x80000000)
                self.assertEqual(p.dram_size, int(name[:-1]) * GiB)
                self.assertEqual(ranges(p, 'excluded'), [(a, b - a) for a, b in HIGH_HOLES])
                self.assertEqual(p.usable, p.window_size - sum(b - a for a, b in HIGH_HOLES))
                self.assertGreater(p.low_count, 0)
                self.assertEqual(p.outside_bytes, sum(size for _, size in ranges(p, 'low')))
        self.assertGreaterEqual(self.build('16g').usable, 13 * GiB - 4 * MiB,
                                '16g never regresses below today\'s 13308 MiB window')
        self.assertEqual(self.build('16g').pram_base, 0xbffe00000)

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
        grants = LOW_GRANTS and [(a, b - a) for a, b in LOW_GRANTS]
        grants += [(0x880000000, 4 * MiB), (0x8c0000000, 0xc00000000 - 0x8c0000000)]
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB)
        self.assertEqual(p.level, 0, p.reason)
        self.assertEqual(p.window_base, 0x8c0000000)
        self.assertEqual(p.stranded_bytes, 4 * MiB)
        self.assertEqual(p.excluded_count, 0)

    def test_three_gib_window(self):
        banks = [LOW_BANK, (0x880000000, 3 * GiB + 4 * MiB)]
        grants = [(a, b - a) for a, b in LOW_GRANTS] + [(0x880000000, 3 * GiB + 4 * MiB)]
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 32 * MiB)
        self.assertEqual(p.level, 0, p.reason)
        self.assertEqual(p.window_size, 3 * GiB)

    def test_non_page_hole_rounds_safely(self):
        banks, _ = sku('16g')
        grants = [(a, b - a) for a, b in LOW_GRANTS]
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


L0_RUNS = [(0x880000000, 0x8af6fd000 - 0x880000000), (0x8b0000000, 0x8b5500000 - 0x8b0000000),
           (0x8b5700000, 0x8b7500000 - 0x8b5700000), (0x8c0000000, 0xbffc00000 - 0x8c0000000)]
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
        grants = [(a, b - a) for a, b in LOW_GRANTS] + [(0x880000000, 4 * GiB)]
        fdt = Fdt().build(banks, grants, HELD)
        p = self.mp.build(fdt, FDT_PA, conventional(banks), 120 * MiB, kernel_offset=0x4000)
        self.assertEqual((p.level, p.window_size), (0, 4 * GiB - 4 * MiB))
        outcome, held, refused, _, status, calls = self.mp.take(p, conventional(banks), refuse={0x880000000}, kernel_offset=0x4000)
        # L1 needs 3 GiB at or above 0x8c0000000; the run above it is 0x8c0000000..0x980000000 less its alignment: 3054 MiB.
        self.assertEqual((outcome, held, refused, status), (TAKEN_NOT, 0, 0, OUT_OF_RESOURCES))
        self.assertEqual(calls, [('take', 0x880000000, 4 * GiB - 4 * MiB)])           # the run, clipped to its window
        self.assertEqual((p.level, p.reason, p.high_count, p.window_size), (255, 8, 0, 0))


if __name__ == '__main__':
    unittest.main(verbosity=2)
