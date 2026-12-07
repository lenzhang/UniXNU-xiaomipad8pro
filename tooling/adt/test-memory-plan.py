#!/usr/bin/env python3
"""MemoryPlan host fixtures: measured 16g, inferred 24/12/8g and adversarial FDT/EFI maps."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from memory_plan import MemoryPlan, ranges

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


if __name__ == '__main__':
    unittest.main(verbosity=2)
