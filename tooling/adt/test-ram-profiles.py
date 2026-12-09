#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The capacity fixtures (tooling/adt/fixtures/*.json), tooling/adt/ram_profiles.py over them, and the tools that read them.

Hermetic (always): the fixtures are the one source of the numbers: the 16g fixture reproduces the 16 GB literals of the config
files (board.toml, both identity tables, the installer's window); each legacy line's derived values satisfy the invariants the
panic-region audit and DarwinBoot's own window functions state (WindowSize.h transcribed); every fixture is a plan MemoryPlan
builds into its own `expected` (the probed geometry: WP2's host tests read these files); detection maps a unit's DDR top to a
fixture and refuses what none describes; the command line; the builders take no RAM profile (IMPL-WP8: build-esp.py has no --ram,
no ESP line names the retired arguments, build-native-image.sh refuses PIANO_RAM_PROFILE) and a mixed-geometry ADT is still
refused. With dtc and the research tree (tooling/adt/make-piano-adt.py's needs; skipped otherwise): the ADTs of the three
legacy lines for both identity tables: the default ADT is the universal one (the old-FD fallback's static line; no environment
variable selects a line), the --ram 16g ADT equals main's static bytes plus the universal memory-plan placeholders (where `main`
resolves), a 12g / 8g ADT differs from the 16g one in exactly /pram reg, and check-ram-window.py follows the fixtures.
"""
import hashlib
import importlib.util
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:
    sys.modules['tomllib'] = __import__('tomli')

TOOLS = Path(__file__).resolve().parent
DEVICE = TOOLS.parents[1]
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))
MIB, GIB = 1 << 20, 1 << 30
WINDOW_MIN, WINDOW_MAX, WINDOW_FLOOR = 0x10000000, 0x340000000, 0x200000000   # WindowSize.h
BLOCK = 0x200000


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ram = load('ram_profiles', TOOLS / 'ram_profiles.py')
common = load('persist_common', DEVICE / 'tooling/persist/common.py')
memory_adt = load('adt_memory_plan', TOOLS / 'adt_memory_plan.py')
CHIP = ('--unique-chip-id', '47554e5941480001', '--data', '--trust', '--hw-serial', '00112233', '--clock-floor', '1765056000')
IDENTITIES = {'k27': (), 'k273': ('--identity', 'configs/k273-adt.toml', '--serial-number', 'DVMPIANO001')}
RETIRED_ARGS = {'piano-extra-ram', 'piano-extra-ram-any', 'piano-extra-ram-stage', 'piano-extra-ram-test',
                'piano-video-extra-ram', 'piano-video-extra-ram-hevc', 'piano-gpu-tier', 'piano-video-4k',
                'piano-gpu-mem-cap-mib', 'piano-gpu-user-vm'}


def darwin_window_fit(request, avail):
    """firmware/patches/darwinboot/0001 WindowSize.h DarwinWindowFit, as it is written."""
    fit = avail & ~0x1fffff
    if avail >= request:
        return request
    if request <= WINDOW_FLOOR or fit < WINDOW_FLOOR:
        return 0
    return fit


def toml_value(path, dotted):
    """A dotted value of a TOML file (load_toml is all the tools need of it)."""
    value = tomllib.loads(path.read_text())
    for key in dotted.split('.'):
        value = value[key]
    return int(str(value), 0) if isinstance(value, str) else value


def reg_bytes(*pairs, cells=(2, 2)):
    """/sys/firmware/devicetree/base/<node>/reg as the kernel shows it: big-endian (address, size) cell pairs."""
    return b''.join(address.to_bytes(4 * cells[0], 'big') + size.to_bytes(4 * cells[1], 'big') for address, size in pairs)


def adt_node(props, children=()):
    out = struct.pack('<II', len(props), len(children))
    for name, value in props:
        out += name.encode().ljust(32, b'\0') + struct.pack('<I', len(value)) + value + bytes(-len(value) % 4)
    return out + b''.join(children)


def sku_adt(run, window, pram_base, *, dram=True, pram=True):
    """A minimal ADT carrying one geometry: /chosen dram-base + dram-size (unless dram is off), darwinboot-memory-size, and
    /pram's reg (unless pram is off) — the nodes and properties make-piano-adt.py writes for a RAM profile."""
    chosen = [('name', b'chosen\0')]
    if dram:
        chosen += [('dram-base', struct.pack('<Q', ram.RUN_BASE)), ('dram-size', struct.pack('<Q', run))]
    chosen += [('darwinboot-memory-size', struct.pack('<Q', window))]
    return adt_node([('name', b'\0')], [adt_node(chosen)] + (
        [adt_node([('name', b'pram\0'), ('reg', struct.pack('<QQ', pram_base, ram.PRAM_SIZE))])] if pram else []))


# The 16 GB unit's ABL /memory (docs/hyp-evidence/memory-map-running-dt.txt: RAM rows "0xSTART 0xEND ... RAM"): the run
# that holds the hole-free base, and the lower ranges around the firmware holes.
RUNNING_DT = DEVICE / 'docs/hyp-evidence/memory-map-running-dt.txt'
MEMORY_12G = [(0x80000000, 0x20000000), (0x880000000, 0x2f6fd000), (0x8b0000000, 0x5500000),
              (0x8b5700000, 0x1e00000), (0x8c0000000, 0x240000000)]
MEMORY_8G = [(0x80000000, 0x20000000), (0x880000000, 0x2f6fd000), (0x8b0000000, 0x5500000),
             (0x8b5700000, 0x1e00000), (0x8c0000000, 0x140000000)]


class Table(unittest.TestCase):
    """The fixtures, their invariants and what today's files say: no build, no device."""

    def test_16g_is_todays_literals(self):
        row = ram.get('16g')
        self.assertEqual((row.run_top, row.run, row.owned, row.window_mib, row.pram_base),
                         (0xc00000000, 0x340000000, 0x33fc00000, 13308, 0xbffe00000))
        self.assertTrue(row.measured)
        self.assertEqual(row.evidence, 'measured')
        fixture = ram.fixture('16g')
        self.assertEqual(Path(row.path).name, '16g-measured.json')
        self.assertEqual((fixture['expected']['main_end'], fixture['expected']['main_span'], fixture['expected']['pram_base']),
                         (row.run_top, 0x380000000, row.pram_base), 'the probed plan of the 16g fixture: MAIN to the DDR top')
        self.assertEqual([base + size for base, size in fixture['ddr_regions']][-1], row.run_top, 'the DDR banks end at the top')
        self.assertEqual(toml_value(DEVICE / 'board.toml', 'payload.dram_size'), row.run)
        self.assertEqual(toml_value(DEVICE / 'board.toml', 'payload.adt.owned_memory_size'),
                         0x33fe00000, 'board.toml still carries its shadowed 13310 MiB request (configs override it)')
        for name in ('k27-adt.toml', 'k273-adt.toml'):
            table = DEVICE / 'configs' / name
            self.assertEqual(toml_value(table, 'payload.adt.owned_memory_size'), row.owned, name)
            self.assertLessEqual(toml_value(table, 'adt.chosen.u32.embedded-panic-log-size'), ram.PRAM_SIZE, name)
        text = (DEVICE / 'dts/piano.dts').read_text()
        self.assertRegex(text, r'memory@8c0000000\s*\{[^}]*reg = <0x8 0xc0000000 0x3 0x40000000>', 'the DTS is the 16 GB unit\'s')
        # The builder's own constants are the 16g line (read as text: importing it needs the research tree).
        builder = (TOOLS / 'make-piano-adt.py').read_text()
        pram = re.search(r'^PRAM_BASE, PRAM_SIZE = (0x[0-9a-f]+), (0x[0-9a-f]+)', builder, re.M)
        dts = re.search(r'^DTS_REG = \((.*)\)', builder, re.M)
        self.assertEqual((int(pram[1], 16), int(pram[2], 16)), (row.pram_base, ram.PRAM_SIZE))
        self.assertEqual([int(x, 0) for x in dts[1].split(',')][2:], [row.run >> 32, row.run & 0xffffffff])
        installer = (DEVICE / 'tooling/w49-ultimate-installer/pad_install.py').read_text()
        self.assertEqual(int(re.search(r'^RAM_WINDOW = (\d+) \* MIB', installer, re.M)[1]) * MIB, row.owned)

    def test_12g_8g_and_24g_fixtures(self):
        """12g and 8g are inferred and carry a legacy static line (the values of the old table); 24g carries none (its own
        request would exceed DarwinBoot's 13 GiB bound, so an FD before 0006 boots a 24 GB unit with the 16g line) and is
        MEASURED since 2026-12-10: pad2's probed plan, 2 + 6 + 16 GiB banks and its own three holes."""
        twelve, eight, twentyfour = ram.get('12g'), ram.get('8g'), ram.get('24g')
        self.assertEqual((twelve.gib, twelve.run_top, twelve.run, twelve.owned, twelve.window_mib, twelve.pram_base),
                         (12, 0xb00000000, 0x240000000, 0x23fc00000, 9212, 0xaffe00000))
        self.assertEqual((eight.gib, eight.run_top, eight.run, eight.owned, eight.window_mib, eight.pram_base),
                         (8, 0xa00000000, 0x140000000, 0x13fc00000, 5116, 0x9ffe00000))
        self.assertEqual((twentyfour.gib, twentyfour.run_top, twentyfour.main_span, twentyfour.pram_base),
                         (24, 0xe00000000, 0x580000000, 0xdffe00000))
        self.assertEqual((twentyfour.legacy, twentyfour.boots, twentyfour.owned, twentyfour.window_mib), (None, '16g', None, None))
        for row in (twelve, eight, twentyfour):
            self.assertEqual(row.run_top, ram.HIGH_DRAM_BASE + row.gib * GIB, 'DDR top = 0x800000000 + the nominal class')
            self.assertEqual(row.run_top - ram.MAIN_BASE, row.main_span, 'MAIN is MAIN_BASE to the DDR top')
        for row in (twelve, eight):
            self.assertFalse(row.measured, f'{row.name}: inferred, no unit gave its map')
            self.assertEqual(row.evidence, 'inferred')
            self.assertIn(Path(row.path).name, ('12g-inferred.json', '8g-inferred.json'))
        self.assertTrue(twentyfour.measured, '24g: the 24 GB unit gave its own plan')
        self.assertEqual(twentyfour.evidence, 'measured')
        self.assertEqual(Path(twentyfour.path).name, '24g-pad2-measured.json')
        self.assertEqual(ram.status(twentyfour), 'measured on a unit')
        self.assertNotIn('24g-inferred.json', [Path(row.path).name for row in ram.PROFILES],
                         'the inferred 24 GB map (2 + 6 + 8 + 8 GiB, pad1\'s holes) is gone: the unit contradicted it')
        fixture = ram.fixture('24g')
        self.assertEqual([size for _, size in fixture['ddr_regions']], [2 * GIB, 6 * GIB, 16 * GIB])
        self.assertEqual([(size + MIB - 1) // MIB for _, size in fixture['holes']], [14, 2, 203])   # 13.02, 2 and 203 MiB
        self.assertEqual(sum(size for _, size in fixture['holes']), 218 * MIB + 0x4000)
        self.assertEqual((len(fixture['adopted']), ram.fixture('16g').get('adopted', ())), (22, ()))
        self.assertEqual(ram.names(), ('8g', '12g', '16g', '24g'))
        self.assertEqual(ram.legacy_names(), ('8g', '12g', '16g'), 'no --ram 24g: no static line of its own')
        self.assertEqual(ram.DEFAULT, '16g')
        self.assertIn('NOT verified on a real unit', ram.status(twelve))

    def test_every_fixture_is_a_plan_memoryplan_builds(self):
        """The fixtures drive WP2's tests (IMPL-WP8): what test-memory-plan.py builds from a fixture is the fixture's
        `expected`; its low rows and held rows are the measured 16g ones on every capacity, and its holes its own where a
        unit gave them (the inferred ones take the measured 16g holes)."""
        plans = load('memory_plan_tests', TOOLS / 'test-memory-plan.py')
        mp = plans.MemoryPlan()
        measured = ram.fixture('16g')
        for name in ram.names():
            fixture = ram.fixture(name)
            with self.subTest(fixture=name):
                want = fixture['expected']
                plan = mp.build(plans.Fdt().build(fixture['ddr_regions'], fixture['memory'], fixture['reserved_memory']),
                                plans.FDT_PA, plans.conventional(fixture['ddr_regions']), 120 * MIB)
                self.assertEqual((plan.level, plan.reason), (want['level'], 0))
                self.assertEqual((plan.window_base, plan.main_end, plan.window_size, plan.pram_base),
                                 (want['window_base'], want['main_end'], want['window_bytes'], want['pram_base']))
                self.assertEqual((plan.dram_base, plan.dram_size), (want['dram_base'], want['dram_size']))
                self.assertEqual(plans.ranges(plan, 'excluded'), [(base, size) for base, size in want['excluded']])
                holes = list(fixture['holes'])            # (base, size), as the probed plan excludes them
                self.assertEqual([(base, size) for base, size in want['excluded']], holes, 'the probed plan excludes its holes')
                self.assertEqual(plan.usable, (want['main_span'] - 2 * MIB) - sum(size for _, size in holes))
                if name == '24g':
                    self.assertNotEqual(holes, [(a, b - a) for a, b in plans.HIGH_HOLES], 'the 24 GB unit\'s own holes')
                    self.assertEqual(plan.usable, want['usable'], 'the usable size of the unit\'s /chosen piano-memory-plan')
                else:
                    self.assertEqual(holes, [(a, b - a) for a, b in plans.HIGH_HOLES], f'{name}: the measured 16g holes')
                for key in ('memory', 'reserved_memory'):
                    low = [row for row in fixture[key] if row[0] < (1 << 32)] if key == 'memory' else list(fixture[key])
                    self.assertEqual(low, [row for row in measured[key] if row[0] < (1 << 32)] if key == 'memory'
                                     else list(measured[key]), f'{key}: pad1\'s measured rows on every capacity')
                self.assertEqual(fixture['expected']['main_end'] - fixture['expected']['window_base'],
                                 fixture['expected']['main_span'])

    def test_row_invariants(self):
        for row in ram.LEGACY_ROWS:
            with self.subTest(sku=row.name):
                self.assertEqual(row.run, row.run_top - ram.RUN_BASE)
                self.assertEqual(row.owned, row.run - ram.HEADROOM, 'the request leaves /pram and the collection offset')
                self.assertEqual(row.owned % BLOCK, 0, 'DarwinBoot takes 2 MiB steps')
                self.assertTrue(WINDOW_MIN <= row.owned <= WINDOW_MAX, 'inside DarwinWindowSizeValid')
                self.assertEqual(row.pram_base, row.run_top - ram.PRAM_BELOW_TOP)
                self.assertLess(ram.RUN_BASE + (BLOCK - 1) + row.owned, row.pram_base,
                                'the window ends below /pram at any collection offset')
                self.assertEqual(row.pram_base % BLOCK, 0, 'the region stays 2 MiB-aligned inside the run')
                self.assertGreaterEqual(row.pram_base, 1 << 32, 'above every 32-bit DSP address')
                self.assertLessEqual(row.bootstrap_pages, ram.BOOTSTRAP_PAGES, 'k27 0051: 2 + 2 x regions pages')
                self.assertEqual(row.legacy['window_mib'], row.window_mib, 'the fixture states its own request in MiB')
        for row in ram.PROFILES:
            with self.subTest(capacity=row.name):
                self.assertEqual(row.fits(row.run_top), True)
                self.assertEqual(row.fits(None), False, 'nothing known: nothing fits')
                self.assertEqual(row.as_dict()['ram_profile'], row.name)
                self.assertGreaterEqual(row.pram_base, 1 << 32)

    def test_darwinboot_takes_each_row_whole(self):
        """WindowSize.h as DarwinBoot runs it: a row's request fits its own run whole at the collection's block offset; a
        request at or below 8 GiB is never shrunk; the 16 GB request on a smaller unit shrinks to the run when that still
        reaches the floor, and draws no window below it."""
        self.assertEqual(darwin_window_fit(0x33fe00000, 0x33fffc000), 0x33fe00000, 'the patch\'s own assertion')
        self.assertEqual(darwin_window_fit(0x340000000, 0x1ffffc000), 0, 'the patch\'s own assertion')
        for row in ram.LEGACY_ROWS:
            for offset in (0x4000, 0x1fffff, 0):
                avail = row.run_top - (ram.RUN_BASE + BLOCK + offset)
                self.assertEqual(darwin_window_fit(row.owned, avail), row.owned, f'{row.name}: taken whole at offset {offset:#x}')
        self.assertEqual(darwin_window_fit(ram.get('16g').owned, ram.get('12g').run_top - (ram.RUN_BASE + 0x4000)),
                         0x23fe00000, 'today\'s 16 GB image on a 12 GB unit: 9214 MiB, the largest run')
        self.assertEqual(darwin_window_fit(ram.get('16g').owned, ram.get('8g').run_top - (ram.RUN_BASE + 0x4000)), 0,
                         'the 16 GB image on an 8 GB unit: no window (the run is below the shrink floor)')
        self.assertEqual(darwin_window_fit(ram.get('12g').owned, ram.get('8g').run_top - (ram.RUN_BASE + 0x4000)), 0,
                         'a 12g request on an 8 GB unit is never shrunk: no window, a refusal')

    def test_fits_and_lookup(self):
        sixteen, twelve, eight, twentyfour = (ram.get(n) for n in ('16g', '12g', '8g', '24g'))
        self.assertEqual((sixteen.fits(0xb00000000), twelve.fits(0xb00000000), twelve.fits(0xc00000000),
                          eight.fits(0xa00000000), sixteen.fits(0xe00000000), twentyfour.fits(0xe00000000)),
                         (False, True, True, True, True, True))
        self.assertEqual(ram.of_window(0x33fc00000).name, '16g')
        self.assertEqual(ram.of_window(0x23fc00000).name, '12g')
        self.assertEqual(ram.of_window(0x13fc00000).name, '8g')
        for window in (0x33fe00000, 0x200000000, None, 0, 0x53fc00000):
            self.assertIsNone(ram.of_window(window), f'{window}: no legacy line asks for it')
        self.assertEqual(ram.of_dram(ram.RUN_BASE, 0x240000000).name, '12g')
        self.assertIsNone(ram.of_dram(0x80000000, 0x340000000), 'the run does not start at the base')
        self.assertEqual(ram.get('24g').legacy, None, '24g is a fixture without a static line')
        with self.assertRaises(ram.Unknown):
            ram.require('32g')
        with self.assertRaises(ram.Unknown):
            ram.fixture('32g')
        self.assertEqual(common.ram_profile_of_window(0x23fc00000), '12g')
        self.assertEqual(common.ram_record(0x33fc00000), {}, 'the 16g record gains no key')
        self.assertEqual(common.ram_record(0x23fc00000), {'ram_profile': '12g'})
        self.assertEqual(common.ram_record(None), {})
        self.assertEqual(common.ram_record(0x13fa00000), {}, 'the universal ADT\'s request is no line\'s')

    def test_detect_from_the_ddr_run_top(self):
        twelve, sixteen, eight, twentyfour = (ram.get(n) for n in ('12g', '16g', '8g', '24g'))
        self.assertEqual(ram.detect(0xc00000000)[0], sixteen)
        self.assertEqual(ram.detect(0xb00000000)[0], twelve)
        self.assertEqual(ram.detect(0xa00000000)[0], eight)
        # The 24 GB reference unit (MemTotal 23852148 kB): its own fixture now, not the largest row standing in.
        profile, how, problems = ram.detect(0xe00000000, memtotal_kib=23852148)
        self.assertEqual((profile, problems), (twentyfour, []))
        self.assertIn('the unit\'s DDR run ends at 0xe00000000', how)
        profile, how, problems = ram.detect(0xe40000000, memtotal_kib=23852148)
        self.assertEqual((profile, problems), (twentyfour, []), 'above every fixture: the largest capacity is taken')
        self.assertIn('above every fixture', how)
        for top in (0xa80000000, 0xb40000000, 0x90000000, 0x800000000, ram.RUN_BASE, ram.RUN_BASE - 1):
            profile, how, problems = ram.detect(top)
            self.assertIsNone(profile, hex(top))
            self.assertIn(hex(top), problems[-1])
            self.assertIn('known tops', problems[-1])
        self.assertEqual(ram.detect(None)[:2], (None, 'no DDR run top was read'))
        # The cross-checks: the two views of a unit must agree, they are never averaged.
        self.assertEqual(ram.detect(0xb00000000, memtotal_kib=11384616)[2], [])          # the 12 GB Ace 6's MemTotal
        self.assertEqual(ram.detect(0xb00000000, ddr_bytes=12 << 30)[2], [])
        self.assertEqual(ram.detect(0xa00000000, ddr_bytes=8 << 30, class_gib=8)[2], [])
        self.assertEqual(ram.detect(0xe00000000, ddr_bytes=24 << 30, class_gib=24)[2], [])
        self.assertIn('disagree', ram.detect(0xb00000000, memtotal_kib=15705116)[2][0])   # the 16 GB unit's MemTotal
        self.assertIn('disagree', ram.detect(0xc00000000, ddr_bytes=12 << 30)[2][0])
        self.assertIn('disagree', ram.detect(0xa00000000, class_gib=12)[2][0])
        self.assertIn('not in 2 MiB steps', ram.detect(0xa0001000)[2][0])

    def test_run_top_of_the_units_own_memory_ranges(self):
        rows = [(int(m.group(1), 16), int(m.group(2), 16)) for m in re.finditer(
            r'^(0x[0-9a-f]+) (0x[0-9a-f]+)\s+\S+\s+RAM\s', RUNNING_DT.read_text(), re.M)]
        self.assertEqual(ram.run_top_of(rows), 0xc00000000, 'the reference unit\'s running DT')
        self.assertEqual(ram.run_top_of(ram.merge([[a, a + size] for a, size in MEMORY_12G])), 0xb00000000)
        self.assertEqual(ram.run_top_of(ram.merge([[a, a + size] for a, size in MEMORY_8G])), 0xa00000000)
        self.assertIsNone(ram.run_top_of([(0x80000000, 0x100000000)]), 'no range holds the run base')
        self.assertIsNone(ram.run_top_of([]))
        self.assertEqual(ram.dt_reg_pairs(reg_bytes((0x880000000, 0x2f6fd000), (0x8c0000000, 0x240000000))),
                         [[0x880000000, 0x8af6fd000], [0x8c0000000, 0xb00000000]])
        self.assertEqual(ram.dt_reg_pairs(reg_bytes((0x880000000, 0x2f6fd000), (0x8c0000000, 0x10000000), cells=(2, 1)), 2, 1),
                         [[0x880000000, 0x8af6fd000], [0x8c0000000, 0x8d0000000]], 'other cell sizes')
        with self.assertRaises(ValueError):
            ram.dt_reg_pairs(b'\0' * 15)
        self.assertEqual(ram.iomem_banks('00000000-3fffffff : System RAM\n  00000000-0000ffff : reserved\n'
                                         '8c0000000-bffffffff : System RAM\n90000000-90000fff : cdsp'), [[0, 0x40000000], [0x8c0000000, 0xc00000000]])

    def test_command_line(self):
        def run(*args):
            return subprocess.run([sys.executable, str(TOOLS / 'ram_profiles.py'), *map(str, args)],
                                  capture_output=True, text=True, cwd=DEVICE)
        with tempfile.TemporaryDirectory(prefix='ram-profiles-') as temp:
            tmp = Path(temp)
            (tmp / 'memory-reg.bin').write_bytes(reg_bytes(*MEMORY_12G))
            (tmp / 'region0.reg').write_bytes(reg_bytes((0x80000000, 0x80000000)))
            (tmp / 'region1.reg').write_bytes(reg_bytes((0x880000000, 0x100000000)))
            (tmp / 'region2.reg').write_bytes(reg_bytes((0x980000000, 0x180000000)))
            (tmp / 'meminfo-12').write_text('MemTotal:  11384616 kB\nMemFree:    1234 kB\n')
            (tmp / 'meminfo-16').write_text('MemTotal:  15705116 kB\n')
            result = run('--dt-reg', tmp / 'memory-reg.bin', '--ddr-reg', tmp / 'region0.reg', tmp / 'region1.reg',
                         tmp / 'region2.reg', '--meminfo', tmp / 'meminfo-12', '--out', tmp / 'unit.json')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('DDR run top 0xb00000000 (from /memory/reg): 12g: MAIN 10 GiB, /pram 0xaffe00000, '
                          'legacy L2 window 9212 MiB; NOT verified on a real unit', result.stdout)
            self.assertNotIn('GPU cap', result.stdout, 'the GPU memory cap is gone (IMPL-WP5, IMPL-WP8)')
            fact = json.loads((tmp / 'unit.json').read_text())
            self.assertEqual((fact['ram_profile'], fact['ram_run_top']), ('12g', 0xb00000000))
            self.assertEqual(ram.detect(fact['ram_run_top'])[0].name, fact['ram_profile'], 'the two fields a consumer reads')
            result = run('--dt-reg', tmp / 'memory-reg.bin', '--meminfo', tmp / 'meminfo-16', '--out', tmp / 'unit.json')
            self.assertEqual(result.returncode, 2, 'MemTotal disagrees with the run top: refused')
            self.assertIn('disagree', result.stdout)
            self.assertIn('REFUSED', result.stderr)
            self.assertIsNone(json.loads((tmp / 'unit.json').read_text())['ram_profile'], 'a refusal leaves no profile behind')
            (tmp / 'memory-reg.bin').write_bytes(reg_bytes((0x8c0000000, 0x1c0000000)))   # ends at 0xa80000000: no fixture
            result = run('--dt-reg', tmp / 'memory-reg.bin')
            self.assertEqual(result.returncode, 2)
            self.assertIn('REFUSED: DDR run top 0xa80000000', result.stderr)
            self.assertEqual(run('--unit-top', '0xc00000000').returncode, 0)
            self.assertEqual(run('--unit-top', '0xa00000000').stdout.count(': 8g: '), 1)
            self.assertIn('no legacy L2 line (an old FD boots 16g)', run('--unit-top', '0xe00000000').stdout)
            self.assertEqual(run('--dt-reg', tmp / 'memory-reg.bin', '--unit-top', '0xc00000000').returncode, 2, 'one source only')
            table = run('--show')
            self.assertEqual(table.returncode, 0)
            for name in ('8g', '12g', '16g', '24g'):
                self.assertRegex(table.stdout, rf'(?m)^{name}\s+0x[0-9a-f]+\s+\d+ GiB')
            self.assertNotIn('GPU cap', table.stdout)
            self.assertEqual(run('--show', '12g').stdout.count('\n'), 2, 'the header and one row')
            self.assertNotEqual(run('--show', '32g').returncode, 0)

    def test_the_windows_row_needs_the_whole_geometry(self):
        """window_profile: the builders and the installer take the window's row only when the ADT's DRAM run and /pram are
        that row's too (review P1-3)."""
        sixteen, twelve, eight = (ram.get(n) for n in ('16g', '12g', '8g'))
        self.assertIs(ram.get('24g').owned, None, 'no static line: no window of its own to check')
        for row in ram.LEGACY_ROWS:
            self.assertIs(ram.window_profile(row.owned, sku_adt(row.run, row.owned, row.pram_base)), row, row.name)
        # the review's ADT: `--ram 16g --ram-window 0x23fc00000` — 16g DRAM and /pram under 12g's window; by its window
        # alone it passed a 12 GB unit-profile fit check, with its /pram above that unit's DDR top
        cases = (
            (twelve.owned, sku_adt(sixteen.run, twelve.owned, sixteen.pram_base),
             f"a 12g window over another SKU's geometry: window {twelve.owned} is not 16g's 13308 MiB ({sixteen.owned:#x}); "
             "the window is 12g's but the DRAM run is 16g's"),
            (twelve.owned, sku_adt(twelve.run, twelve.owned, sixteen.pram_base),
             f"a 12g window over another SKU's geometry: /pram at {sixteen.pram_base} is not 12g's {twelve.pram_base:#x}"),
            (sixteen.owned, sku_adt(twelve.run, sixteen.owned, sixteen.pram_base),
             f"a 16g window over another SKU's geometry: window {sixteen.owned} is not 12g's 9212 MiB ({twelve.owned:#x}); "
             f"/pram at {sixteen.pram_base} is not 12g's {twelve.pram_base:#x}; the window is 16g's but the DRAM run is 12g's"),
            (twelve.owned, sku_adt(twelve.run, twelve.owned, twelve.pram_base, pram=False),
             "a 12g window over another SKU's geometry: /pram at None is not 12g's 0xaffe00000"),
            (twelve.owned, sku_adt(twelve.run, twelve.owned, twelve.pram_base, dram=False),
             "the ADT's /chosen dram-base is missing or not 8 bytes"),
            (sixteen.owned, sku_adt(0x1c0000000, sixteen.owned, sixteen.pram_base),
             "the window 0x33fc00000 is 16g's, but the ADT's DRAM is no RAM profile's run: DRAM 0x8c0000000 + "
             '0x1c0000000 is no RAM profile\'s run'),
        )
        for window, adt, text in cases:
            with self.subTest(text=text), self.assertRaises(ValueError) as cm:
                ram.window_profile(window, adt)
            self.assertIn(text, str(cm.exception))
        # a window of no row is not profile-driven: nothing is held against it, not even a missing DRAM
        for window in (0x33fe00000, 0x200000000, 256 * MIB, None, 0):
            self.assertIsNone(ram.window_profile(window, sku_adt(sixteen.run, window or 0, sixteen.pram_base, dram=False)), window)

    def test_the_builders_refuse_a_mismatched_adt(self):
        """P1-3, the consumers: build-esp.py (build-k273-esp.py checks through it) and build-ram-images.py take an ADT's
        static line from its whole geometry. The review's ADT (`--ram 16g --ram-window 0x23fc00000`) is refused where `--ram
        12g` and a 12 GB unit-profile fit check once took its window alone; the 12g ADT is the 12g line, a shrunk window of no
        line is none's. Since IMPL-WP8 that is all it is: a fact checked and recorded, never a builder's input."""
        build_esp = load('build_esp_geometry', DEVICE / 'tooling/persist/build-esp.py')
        images = load('build_ram_images_geometry', DEVICE / 'tooling/bootimg/build-ram-images.py')
        twelve, sixteen = ram.get('12g'), ram.get('16g')
        self.assertFalse(hasattr(build_esp, 'ram_profile_of'), 'the SKU reader of the builder is gone')
        self.assertTrue(hasattr(build_esp, 'check_static_line'), 'the whole-geometry check stays')
        with tempfile.TemporaryDirectory(prefix='ram-profiles-adt-') as temp:
            tmp = Path(temp)
            for name, data in (('mixed.adt', sku_adt(sixteen.run, twelve.owned, sixteen.pram_base)),
                               ('12g.adt', sku_adt(twelve.run, twelve.owned, twelve.pram_base)),
                               ('shrunk.adt', sku_adt(sixteen.run, 0x200000000, sixteen.pram_base))):
                (tmp / name).write_bytes(data)
            for reader in (build_esp.check_static_line, lambda adt: images.ram_profile_of(common, adt)):
                self.assertEqual(reader(tmp / '12g.adt'), '12g')
                self.assertIsNone(reader(tmp / 'shrunk.adt'))
                with self.assertRaises(SystemExit) as cm:
                    reader(tmp / 'mixed.adt')
                self.assertIn(f'{tmp}/mixed.adt: a 12g window over another SKU\'s geometry: window {twelve.owned} is not 16g\'s '
                              f'13308 MiB ({sixteen.owned:#x}); the window is 12g\'s but the DRAM run is 16g\'s', str(cm.exception))

    def test_no_builder_takes_a_ram_profile_or_names_a_retired_argument(self):
        """IMPL-WP8, the builders and the installer: build-esp.py has no --ram and no --unit-profile and adds no GPU memory-cap
        argument; its entries never carry the retired pools' arguments or the compressor pool's pin (out of K27_ARGS as well
        since IMPL-WP8b); build-native-image.sh refuses PIANO_RAM_PROFILE and no longer offers PIANO_EXTRA_RAM; no tool in tooling/
        names piano-gpu-user-vm as a proven driver argument."""
        build_esp = load('build_esp_lines', DEVICE / 'tooling/persist/build-esp.py')
        self.assertNotIn('vm_compression_limit', [x.split('=', 1)[0] for x in common.ram_images().K27_ARGS],
                         'build-ram-images.py K27_ARGS pins the compressor pool no more')
        self.assertNotIn("'--ram'", Path(build_esp.__file__).read_text().replace('--ram-window', ''))
        self.assertNotIn('--unit-profile', Path(build_esp.__file__).read_text())
        self.assertNotIn('ram_gpu_cap_args(', Path(build_esp.__file__).read_text())
        self.assertIn('vm_compression_limit', build_esp.DROPPED)
        for profile in build_esp.PROFILES.values():
            for entry, line in build_esp.args_of(types.SimpleNamespace(
                    arg=[], drop_arg=[], rtc_offset=None, replace_data=None, flatten_data=None, diag_reset_after=240,
                    boot_guard=None, fast_boot=None, deny_exec=[], cat_a=None, layer=None, source=Path('/nonexistent'),
                    kc=None, adt=None, trust=None, seed=None), profile, 0).items():
                names = {x.split('=', 1)[0] for x in line.split()}
                self.assertNotIn('vm_compression_limit', names, f'{profile["about"][:20]} {entry}: the pool pin is dropped')
                self.assertFalse(names & RETIRED_ARGS, f'{entry}: {sorted(names & RETIRED_ARGS)}')
        script = (DEVICE / 'tooling/k27/build-native-image.sh').read_text()
        self.assertIn('PIANO_RAM_PROFILE is refused, not ignored', script)
        self.assertIn('if [ -n "${PIANO_RAM_PROFILE:-}" ]; then', script)
        self.assertNotIn('--ram "$PIANO_RAM_PROFILE"', script)
        self.assertNotIn('PIANO_EXTRA_RAM', script)
        self.assertNotIn('13 GiB less 2 MiB', script)
        self.assertEqual(subprocess.run(['bash', '-n', str(DEVICE / 'tooling/k27/build-native-image.sh')]).returncode, 0)
        identity = (DEVICE / 'tooling/persist/installed_boot_identity.py').read_text()
        self.assertNotIn('"piano-gpu-user-vm":', identity, 'the kext line that proved it is gone')
        for path in ('tooling/persist/common.py', 'tooling/persist/build-esp.py', 'tooling/k273/build-k273-esp.py',
                     'tooling/w49-ultimate-installer/pad_install.py', 'tooling/k273/m2-sleep-args.py'):
            text = (DEVICE / path).read_text()
            self.assertNotIn('piano-extra-ram', text, f'{path}: the pools are gone')
            self.assertNotIn('piano-video-4k', text, path)
            self.assertNotIn('piano-gpu-tier', text, path)
        self.assertNotIn('--unverified-ram', (DEVICE / 'tooling/w49-ultimate-installer/pad_install.py').read_text())


def research_ready():
    return bool(shutil.which('dtc')) and (RESEARCH / 'UniXNU/scripts/unixnu/config.py').exists() and \
        (RESEARCH / 'UniXNU-sm8750-common/dts').exists()


def flatten(tree, at=''):
    """{node path: {property: bytes}} of a parsed ADT tree (tooling/adt/adt-dump.py parse_tree)."""
    props, children = tree
    at = at + '/' + dict(props).get('name', b'').rstrip(b'\0').decode()
    out = {at: dict(props)}
    for child in children:
        out.update(flatten(child, at))
    return out


def adt_dump():
    return load('adt_dump', TOOLS / 'adt-dump.py')


class Adts(unittest.TestCase):
    """The generated ADTs of the three SKUs for both identity tables (dtc and the research tree)."""

    @classmethod
    def setUpClass(cls):
        if not research_ready():
            raise unittest.SkipTest(f'no dtc or research tree at {RESEARCH}: the generated-ADT checks need them')
        sandbox = tempfile.TemporaryDirectory(prefix='ram-profiles-adt-')
        cls.addClassCleanup(sandbox.cleanup)
        cls.tmp = Path(sandbox.name)
        # The generator seeds /chosen random-seed from os.urandom: fixed here, so two builds compare byte for byte.
        (cls.tmp / 'site').mkdir()
        (cls.tmp / 'site/sitecustomize.py').write_text(
            'import os, random\n_stream = random.Random(0x5049414e4f)\nos.urandom = lambda n: _stream.randbytes(n)\n')
        cls.env = {**os.environ, 'UNIXNU_RESEARCH': str(RESEARCH), 'PYTHONPATH': str(cls.tmp / 'site')}

    def build(self, tag, *extra, script=None, env=None):
        out = self.tmp / f'{tag}.adt'
        result = subprocess.run([sys.executable, str(script or TOOLS / 'make-piano-adt.py'), str(out), *CHIP, *extra],
                                capture_output=True, text=True, env=env or self.env, cwd=DEVICE)
        return out, result

    def mains_script(self):
        """main's make-piano-adt.py in a tree of its own (dts, configs and board.toml symlinked), or None where `main` does
        not resolve (a checkout without that ref): the bytes main's script builds are the reference the 16g ones must equal."""
        try:
            shown = subprocess.run(['git', '-C', str(DEVICE), 'show', 'main:tooling/adt/make-piano-adt.py'],
                                   capture_output=True, check=True)
        except (subprocess.CalledProcessError, OSError):
            return None
        tree = self.tmp / 'main'
        (tree / 'tooling/adt').mkdir(parents=True)
        for name in ('dts', 'configs'):
            (tree / name).symlink_to(DEVICE / name)
        (tree / 'board.toml').symlink_to(DEVICE / 'board.toml')
        script = tree / 'tooling/adt/make-piano-adt.py'
        script.write_bytes(shown.stdout)
        dependency = subprocess.run(['git', '-C', str(DEVICE), 'show', 'main:tooling/adt/ram_profiles.py'],
                                    capture_output=True, check=True)
        (tree / 'tooling/adt/ram_profiles.py').write_bytes(dependency.stdout)
        return script

    def test_16g_bytes_do_not_change(self):
        """--ram 16g and main's script build the same bytes (pad1's k27 line and the 27.3 line's k273 identity, with the
        per-unit options both reference units get). The default ADT is the universal one: the old-FD fallback's static line
        (ram_profiles.OldFdFallback, review P1-4). No environment variable selects a line (IMPL-WP8): PIANO_RAM_PROFILE left in
        a shell builds that default, and the image builder refuses the variable outright."""
        script = self.mains_script()
        for identity, extra in IDENTITIES.items():
            with self.subTest(identity=identity):
                plain, result = self.build(f'{identity}-16g-flag', '--ram', '16g', *extra)
                self.assertEqual(result.returncode, 0, result.stderr)
                reference = plain.read_bytes()
                if script is not None:
                    out, result = self.build(f'{identity}-16g-main', '--ram', '16g', *extra, script=script)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(reference, memory_adt.add_memory_plan_placeholders(out.read_bytes()),
                                     "main's static bytes plus exactly the universal placeholders")
                default, result = self.build(f'{identity}-default', *extra)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn('ram old-fd: DDR run 0x8c0000000..0xa00000000 in ', result.stderr)
                self.assertIn('/pram 0x9ffe00000 (the universal ADT\'s old-FD fallback); NOT verified on a real unit', result.stderr)
                facts = ram.adt_facts(default.read_bytes())
                self.assertEqual((facts['dram_base'], facts['dram_size'], facts['window'], facts['pram_base']),
                                 (ram.RUN_BASE, 0x140000000, ram.OLD_FD_FALLBACK.owned, 0x9ffe00000))
                self.assertEqual(ram.OLD_FD_FALLBACK.owned, 0x13fa00000)
                out, result = self.build(f'{identity}-16g-env', *extra, env={**self.env, 'PIANO_RAM_PROFILE': '16g'})
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(ram.adt_facts(out.read_bytes()), facts, 'the env names nothing: the universal ADT')

    def test_sku_adts_carry_their_row_and_nothing_else(self):
        dump = adt_dump()
        for identity, extra in IDENTITIES.items():
            plain, _ = self.build(f'{identity}-16g-plain', '--ram', '16g', *extra)
            before = flatten(dump.parse_tree(plain.read_bytes()))
            for name in ('12g', '8g'):
                row = ram.get(name)
                with self.subTest(identity=identity, sku=name):
                    out, result = self.build(f'{identity}-{name}', *extra, '--ram', name)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(f'ram {name}: DDR run 0x8c0000000..{row.run_top:#x} in {out.stem}.hw.dtb, window request '
                                  f'{row.window_mib} MiB of {row.window_mib}, /pram {row.pram_base:#x}; NOT verified on a real unit',
                                  result.stderr)
                    facts = ram.adt_facts(out.read_bytes())
                    self.assertEqual((facts['dram_base'], facts['dram_size'], facts['window'], facts['pram_base'], facts['pram_size']),
                                     (ram.RUN_BASE, row.run, row.owned, row.pram_base, ram.PRAM_SIZE))
                    profile, problems = ram.profile_of_adt(out.read_bytes())
                    self.assertEqual((profile.name, problems), (name, []))
                    after = flatten(dump.parse_tree(out.read_bytes()))
                    self.assertEqual(set(after), set(before), 'the same nodes')
                    changed = {path for path in after if after[path] != before[path]}
                    self.assertEqual(changed, {'/device-tree/chosen', '/device-tree/pram'}, 'nothing but those two nodes')
                    self.assertEqual({k for k in after['/device-tree/chosen'] if after['/device-tree/chosen'][k] != before['/device-tree/chosen'][k]},
                                     {'dram-size', 'darwinboot-memory-size'})
                    self.assertEqual(struct.unpack('<QQ', after['/device-tree/pram']['reg']), (row.pram_base, ram.PRAM_SIZE))
                    self.assertEqual(common.adt_ram_window(out.read_bytes()), row.owned)
                    got = subprocess.run(['fdtget', '-t', 'x', str(out.with_suffix('.hw.dtb')), '/memory@8c0000000', 'reg'],
                                         capture_output=True, text=True)
                    self.assertEqual([int(x, 16) for x in got.stdout.split()], [0x8, 0xc0000000, row.run >> 32, row.run & 0xffffffff],
                                     'the compiled dtb carries the SKU run')

    def test_ram_window_still_wins_over_the_row(self):
        out, result = self.build('k27-12g-window', '--ram', '12g', '--ram-window', '0x200000000')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('window request 8192 MiB (--ram-window, not the table\'s) of 9212', result.stderr)
        facts = ram.adt_facts(out.read_bytes())
        self.assertEqual((facts['dram_size'], facts['window'], facts['pram_base']), (0x240000000, 0x200000000, 0xaffe00000))
        profile, problems = ram.profile_of_adt(out.read_bytes())
        self.assertEqual(profile.name, '12g')
        self.assertEqual(len(problems), 1, 'the line is not a profile\'s: the readers say so')
        self.assertIn('window 8589934592 is not 12g\'s 9212 MiB', problems[0])

    def test_unknown_sku_is_refused(self):
        """--ram 24g is no choice: 24g is a fixture without a static line (an old FD boots a 24 GB unit with the 16g one).
        An unknown value in the environment names nothing and builds nothing special: the universal ADT."""
        for tag, extra, env, message in (('choice', ('--ram', '24g'), None, "invalid choice: '24g'"),
                                         ('env', (), {**self.env, 'PIANO_RAM_PROFILE': '24g'}, None)):
            with self.subTest(where=tag):
                out, result = self.build(f'k27-{tag}', *extra, env=env)
                if message:
                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertIn(message, result.stderr)
                    self.assertFalse(out.exists(), 'nothing is written for an unknown SKU')
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(ram.adt_facts(out.read_bytes())['dram_size'], 0x140000000, 'the env names nothing')

    def test_check_ram_window_follows_the_adt_and_the_unit(self):
        kc, fd = self.tmp / 'min.kc', self.tmp / 'piano.fd'
        kc.write_bytes(struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 12, 1, 72, 0, 0) +
                       struct.pack('<II16sQQQQiiii', 0x19, 72, b'__TEXT', 0x100004000, 0x4000, 0, 0, 5, 5, 0, 0))
        fd.write_bytes(b'fixture')
        Path(str(fd) + '.ram-window').write_text(f'{hashlib.sha256(b"fixture").hexdigest()} 0x340000000\n')

        def check(adt, *extra):
            return subprocess.run([sys.executable, str(TOOLS / 'check-ram-window.py'), '--adt', str(adt), '--kc', str(kc),
                                   '--fd', str(fd), *extra], capture_output=True, text=True)

        def problem(adt, top, *texts):
            result = check(adt, '--unit-run-top', hex(top))
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            for text in texts:
                self.assertIn(text, result.stdout)
            return result

        for name in ('12g', '8g'):
            row = ram.get(name)
            adt, built = self.build(f'k27-{name}-check', '--ram', name)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = check(adt)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(f'DRAM 0x8c0000000..{row.run_top:#x}; FD bound 0x340000000', result.stdout)
            self.assertIn(f'RAM window 0x8c0004000..{0x8c0004000 + row.owned:#x} ({row.window_mib} MiB)', result.stdout)
            self.assertIn(f'{row.bootstrap_pages} of 48 bootstrap table pages', result.stdout)
        twelve, eight = (self.tmp / f'k27-{name}-check.adt' for name in ('12g', '8g'))
        sixteen, built = self.build('k27-16g-check', '--ram', '16g')
        self.assertEqual(built.returncode, 0, built.stderr)
        result = check(sixteen)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('window with the run whole: 0x8c0004000..0xbffc04000 (13308 MiB), 28 of 48 bootstrap table pages', result.stdout)
        # The unit's own DT (a 12 GB unit: DDR top 0xb00000000) against each SKU's ADT.
        result = problem(sixteen, 0xb00000000, 'window 0x8c0004000..0xaffe04000 (9214 MiB)',   # today's image, shrunk to the run
                         "/pram 0xbffe00000..0xbfff00000 is outside the unit's DDR run",
                         'is above the unit\'s DDR top 0xb00000000: a 12g unit: make its ADT with make-piano-adt.py --ram 12g')
        self.assertEqual(check(twelve, '--unit-run-top', '0xb00000000').returncode, 0, 'the 12g ADT fits its unit')
        self.assertEqual(check(twelve, '--unit-run-top', '0xc00000000').returncode, 0, 'and a larger one')
        problem(twelve, 0xa00000000, 'no window: DarwinBoot would draw NO WINDOW', "0xaffe00000..0xafff00000 is outside",
                'a 8g unit: make its ADT with make-piano-adt.py --ram 8g')
        self.assertEqual(check(sixteen, '--unit-run-top', '0xe00000000').returncode, 0, 'the 24 GB unit runs the 16g row')
        problem(sixteen, 0xa80000000, 'no RAM profile has that top')
        # An 8g ADT on a unit whose top no row describes is sound (its DRAM is below it): the tool checks the image, not the unit.
        self.assertEqual(check(eight, '--unit-run-top', '0xa80000000').returncode, 0)

    def test_the_universal_adt_boots_on_every_capacity_with_an_old_fd(self):
        """Review P1-4: the ONE universal ADT on an FD before 0006 (its DarwinWindowFit: a request at or below 8 GiB is never
        shrunk and must fit the run whole; /pram is the ADT's). Its static values are the smallest class's geometry, the
        request one block below that row's: on 8, 12, 16 and 24 GB the window is taken whole and /pram lies inside the DRAM.
        With the 16g values of before, an 8 GB unit drew NO WINDOW and a 12 GB unit got /pram above its DRAM."""
        kc, fd = self.tmp / 'universal.kc', self.tmp / 'old.fd'
        kc.write_bytes(struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 12, 1, 72, 0, 0) +
                       struct.pack('<II16sQQQQiiii', 0x19, 72, b'__TEXT', 0x100004000, 0x4000, 0, 0, 5, 5, 0, 0))
        fd.write_bytes(b'old')
        adt, built = self.build('k27-universal')                        # the default ADT: no --ram
        self.assertEqual(built.returncode, 0, built.stderr)
        self.assertTrue(memory_adt.has_memory_plan(adt.read_bytes()))
        facts = ram.adt_facts(adt.read_bytes())
        for bound in (0x200000000, 0x340000000):                         # an FD without 0001 (8 GiB bound) and one with it
            Path(str(fd) + '.ram-window').write_text(f'{hashlib.sha256(b"old").hexdigest()} {bound:#x}\n')
            for name, top in (('8g', 0xa00000000), ('12g', 0xb00000000), ('16g', 0xc00000000), ('24g', 0xe00000000)):
                with self.subTest(fd_bound=hex(bound), unit=name):
                    result = subprocess.run([sys.executable, str(TOOLS / 'check-ram-window.py'), '--adt', str(adt), '--kc', str(kc),
                                             '--fd', str(fd), '--unit-run-top', hex(top)], capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn('window with the run whole: 0x8c0004000..0x9ffa04000 (5114 MiB)', result.stdout)
                    self.assertIn('static simulation only: the universal ADT selects this L2 path only with an old FD', result.stdout)
        self.assertEqual((facts['dram_base'], facts['dram_size'], facts['window'], facts['pram_base']),
                         (ram.RUN_BASE, 0x140000000, 0x13fa00000, 0x9ffe00000))
        # The static values name no capacity: no tool takes the universal ADT for the 8g line.
        self.assertIsNone(common.ram_profile_of_window(facts['window']))
        self.assertEqual(common.ram_record(facts['window']), {})
        self.assertIsNone(load('build_esp', DEVICE / 'tooling/persist/build-esp.py').check_static_line(adt))
        self.assertIsNone(ram.window_profile(facts['window'], adt.read_bytes()))

    def test_readers_and_the_post_boot_cross_check(self):
        """IMPL-WP8 / IMPL-WP8b: no tool names the GPU memory-cap argument any more (the shims common.GPU_CAP_ARG,
        common.ram_gpu_cap_args and Profile.gpu_cap_mib are deleted with build-ram-images.py's use of them); build-esp.py
        has no unit-profile check; the post-boot cross-check (installed_boot_identity.py) reads the plan a boot probed and
        logs it against the unit's own DDR top, as a log line and never a gate."""
        self.assertFalse(hasattr(common, 'GPU_CAP_ARG'), 'the cap argument\'s name is gone from common.py')
        self.assertFalse(hasattr(common, 'ram_gpu_cap_args'), 'no builder asks for a GPU memory-cap argument')
        self.assertFalse(hasattr(ram.Profile, 'gpu_cap_mib'), 'a capacity has no GPU cap')
        self.assertNotIn('GPU_FREE_MIB', vars(ram), 'the retired cap\'s margin is gone')
        images = load('build_ram_images_cap', DEVICE / 'tooling/bootimg/build-ram-images.py')
        text = Path(images.__file__).read_text()
        for gone in ('GPU_CAP_ARG', 'ram_gpu_cap_args', 'gpu_cap_mib', 'piano-gpu-mem-cap-mib'):
            self.assertNotIn(gone, text, f'build-ram-images.py names {gone}')
        self.assertEqual(text.count('ram_profile_of('), 2, 'its definition and main(): the refusal of a mixed geometry stays')
        build_esp = load('build_esp_readers', DEVICE / 'tooling/persist/build-esp.py')
        self.assertFalse(hasattr(build_esp, 'check_unit_profile'), 'the unit-profile fit check is gone with the SKU input')
        identity = load('boot_identity', DEVICE / 'tooling/persist/installed_boot_identity.py')
        sixteen = ram.fixture('16g')
        want, top = sixteen['expected'], sixteen['expected']['main_end']
        plan = struct.pack('<6I5Q', 1, 0, 3, 3, 11, 1, want['window_base'], want['window_bytes'], top, 0x37f22d000,
                           300 * MIB) + bytes(24)
        chosen = {'dram-base': struct.pack('<Q', want['dram_base']), 'dram-size': struct.pack('<Q', want['dram_size']),
                  'darwinboot-memory-size': struct.pack('<Q', 0x33fc00000), 'piano-memory-plan': plan}
        fact = identity.probed_dram(chosen)
        self.assertEqual((fact['level'], fact['window_base'], fact['window'], fact['main_end']),
                         (0, want['window_base'], want['window_bytes'], top))
        line = identity.dram_cross_check(fact, top)
        self.assertIn('DRAM 0x80000000 + 16384 MiB (DDR top 0xc00000000), L0 plan 1: window 0x880000000..0xbffe00000 '
                      '(14334 MiB), 3 bank(s), 3 excluded and 11 outside runs (300 MiB adopted)', line)
        self.assertTrue(line.endswith('unit DDR top 0xc00000000: matches'), line)
        self.assertIn('LESS than the unit\'s own: re-probe', identity.dram_cross_check(fact, 0xe00000000))
        self.assertIn('MORE (the unit\'s is a lower bound)', identity.dram_cross_check(fact, 0xb00000000))
        self.assertIn('never read', identity.dram_cross_check(fact, None))
        # an FD before 0006: the placeholders stay zero and the values are the ADT's static line
        legacy = dict(chosen, **{'piano-memory-plan': bytes(80)})
        self.assertIn('static line (no probed plan in /chosen: an FD before 0006), request 13308 MiB',
                      identity.dram_cross_check(identity.probed_dram(legacy), 0xc00000000))
        self.assertIsNone(identity.probed_dram({'name': b'chosen\0'}))
        self.assertIn('no dram-base/dram-size', identity.dram_cross_check(None))
        # the cross-check survives a capture that is not a /chosen plist ...
        self.assertIsNone(identity.probed_dram_report('junk'))
        self.assertIsNone(identity.chosen_of('not a plist'))
        # ... and a needed line naming a retired token is proven by nothing: the argument line alone is checked
        identity.check_driver_args('PianoVideo: start: piano-video=6 \n', 'piano-gpu-user-vm=1 piano-video=6',
                                   {'piano-gpu-user-vm', 'piano-video'})
        with self.assertRaises(identity.MissingBootEvidence):
            identity.check_driver_args('PianoVideo: start: piano-video=6 \n', 'piano-usb=2', {'piano-usb'})
        # the installer logs the cross-check of every boot it confirms, and takes no SKU flag any more
        installer = (DEVICE / 'tooling/w49-ultimate-installer/pad_install.py').read_text()
        self.assertIn('self.log_probed_memory(ssh_log)', installer)
        self.assertIn('def log_probed_memory(self, log):', installer)
        self.assertNotIn('require_verified_ram', installer)
        images = load('build_ram_images_record', DEVICE / 'tooling/bootimg/build-ram-images.py')
        self.assertIn("**common.ram_record(window)}", Path(images.__file__).read_text())

    def test_the_held_list_of_a_chosen(self):
        """/chosen/darwinboot-memory-held as installed_boot_identity.py reads it (DarwinBoot 0006's held list, k27 0143's
        lines): the measured 24 GB unit's /chosen, with the property encoded by the firmware's own encoder, lists its 22
        held runs, names them from PianoRam.h (685.3 MiB named, 73.5 MiB unnamed), and closes both sums - the low bank
        against the adopted runs, and label - hw.memsize against holes and headroom - to the byte. The command line of the
        tablet gate reads a capture; a tampered capture fails."""
        identity = load('boot_identity', DEVICE / 'tooling/persist/installed_boot_identity.py')
        plans = load('memory_plan_tests_held', TOOLS / 'test-memory-plan.py')
        mp = plans.MemoryPlan()
        fixture = ram.fixture('24g')
        want = fixture['expected']
        binding = sys.modules[type(mp).__module__]       # tooling/adt/memory_plan.py: MemoryPlan.h's constants, compiled
        self.assertEqual((identity.HELD_BYTES, identity.HELD_RECORD, identity.HELD_SLOTS),
                         (binding.HELD_BYTES, binding.HELD_RECORD, binding.MAX_HELD))
        self.assertEqual((identity.HELD_NONE, identity.HELD_MIXED, identity.HELD_RUNTIME),
                         (binding.HELD_NONE, binding.HELD_MIXED, binding.HELD_RUNTIME))

        def pairs(rows, slots):
            return b''.join(struct.pack('<QQ', base, size) for base, size in rows) + bytes(16 * (slots - len(rows)))

        def chosen(adopted, held, memsize_unused=None):
            """The unit's /chosen: its plan (the captured summary's words), and the held list as DarwinBoot encodes it."""
            held_bytes = sum(size for _, size, _ in held)
            adopted_bytes = sum(size for _, size in adopted)
            return {'dram-base': struct.pack('<Q', 0x80000000), 'dram-size': struct.pack('<Q', want['dram_size']),
                    'darwinboot-dram-banks': pairs(fixture['ddr_regions'], 16),
                    'darwinboot-memory-excluded': pairs(fixture['holes'], 16),
                    'darwinboot-memory-outside': pairs(adopted, 128),
                    'piano-memory-plan': struct.pack('<6I5Q2Q', 1, 0, 3, 3, len(adopted), 2, want['window_base'],
                                                     want['window_bytes'], want['main_end'], want['usable'], adopted_bytes,
                                                     0x5d17aa80, 0x1d9238),
                    'darwinboot-memory-held': mp.encode_held(held)}

        def held_of(adopted):
            held, cursor = [], 0x80000000
            for base, size in sorted(adopted):
                if base > cursor:
                    held.append((cursor, base - cursor, 0xff))
                cursor = max(cursor, base + size)
            held.append((cursor, 0x100000000 - cursor, 0xff))
            return held

        ram_boot = chosen(fixture['adopted'], held_of(fixture['adopted']))
        self.assertEqual(identity.held_runs(ram_boot)[0], 'written')
        fact = identity.probed_dram(ram_boot)
        self.assertEqual((fact['held_state'], len(fact['held_runs']), fact['held_bytes']), ('written', 22, 0x2f6d3000))
        self.assertTrue(identity.dram_cross_check(fact, 0xe00000000).endswith(
            '(1289 MiB adopted); held: 22 run(s), 0x2f6d3000 bytes (758.8 MiB); unit DDR top 0xe00000000: matches'), identity.dram_cross_check(fact, 0xe00000000))
        report = identity.held_report(ram_boot, 24741318656)
        self.assertEqual(report[-1], 'RESULT PASS', '\n'.join(report))
        self.assertEqual(report[0], 'held list: 22 run(s), 0x2f6d3000 bytes (758.8 MiB)')
        self.assertIn('  [0x80000000,0x81a40000)     26.25 MiB  EFI type none          partly unnamed (4 row(s), 640 KiB no row names)', report)
        self.assertIn('  [0x9b000000,0x9ee00000)        62 MiB  EFI type none          firmware rows', report)
        self.assertIn('  [0xa7601000,0xa7602000)         4 KiB  EFI type none          unnamed', report)
        self.assertIn('named by the table 685.32 MiB (49 piece(s)); unnamed 73.504 MiB (11 run(s) with no row)', report)
        self.assertIn('  [0xd7e00000,0xe3720000)   185.125 MiB  EFI type none          partly unnamed (2 row(s), 2 MiB no row names)', report)
        self.assertIn('low bank 0x80000000 + 0x80000000 = held 0x2f6d3000 + adopted 0x5092d000 (22 run(s)): equal', report)
        self.assertIn('label 0x600000000 - hw.memsize 0x5c2b29000 - excluded 0xda04000 - headroom 0x400000 = 0x2f6d3000; '
                      'held 0x2f6d3000: equal to the byte', report)
        # the installed boot: the PIL gate closed, 20 adopted runs (the captured outside_bytes) and 21 held runs
        installed_adopted = [row for row in fixture['adopted'] if row[0] not in (0x89e00000, 0x9ee00000)]
        report = identity.held_report(chosen(installed_adopted, held_of(installed_adopted)), 24380608512)
        self.assertEqual(report[0], 'held list: 21 run(s), 0x44ed3000 bytes (1102.8 MiB)')
        self.assertEqual(report[-1], 'RESULT PASS', '\n'.join(report))
        # a tampered capture fails and says by how much
        report = identity.held_report(ram_boot, 24741318656 + 4096)
        self.assertEqual(report[-1], 'RESULT FAIL')
        self.assertTrue(report[-2].endswith('DIFFER by -4096 B (-1 page(s))'), report[-2])
        report = identity.held_report(chosen(fixture['adopted'], held_of(fixture['adopted'])[:-1]), 24741318656)
        self.assertTrue(report[-3].endswith('DIFFER by 0xc800000'), report[-3])             # the 200 MiB run f3800000..
        self.assertTrue(report[-2].endswith('DIFFER by 209715200 B (51200 page(s))'), report[-2])
        self.assertEqual(report[-1], 'RESULT FAIL')
        # no hw.memsize given: the second sum is not checked, the first still is
        report = identity.held_report(ram_boot)
        self.assertIn('label - hw.memsize: hw.memsize or the plan was not given, the sum is not checked', report)
        self.assertEqual(report[-1], 'RESULT PASS')
        report = identity.held_report(ram_boot, names=False)
        self.assertIn('names unavailable (PianoRam.h did not compile here): the runs are listed unnamed, none is guessed', report)
        # the states that are no list
        for raw, state in ((None, 'absent'), (bytes(544), 'not written'), (bytes(16), 'malformed'),
                           (mp.encode_held([(0, 33, 0xff)]), 'overflow')):
            report = identity.held_report(dict(ram_boot, **{'darwinboot-memory-held': raw} if raw is not None else {}) if raw is not None
                                          else {key: value for key, value in ram_boot.items() if key != 'darwinboot-memory-held'})
            self.assertEqual((report[0], report[-1]), (f'held list: {state}' + (' (not listed)' if state == 'overflow' else ''), 'RESULT FAIL'), state)
        self.assertEqual(identity.held_runs({}), ('absent', []))
        self.assertEqual(identity.held_runs(None), ('absent', []))
        # the types: the firmware's byte for byte
        typed = [(0x80000000, 0x1000, 7 | identity.HELD_RUNTIME), (0x80001000, 0x1000, 0), (0x80002000, 0x1000, identity.HELD_MIXED)]
        self.assertEqual(identity.held_runs({'darwinboot-memory-held': mp.encode_held(typed)}), ('written', typed))
        # ... and the command line of the tablet gate: an ioreg plist or a BOOT_PROBE capture; junk is refused.
        plist = plistlib.dumps([{'IORegistryEntryName': 'chosen', **ram_boot}]).decode()
        with tempfile.TemporaryDirectory() as tmp:
            for text, code in ((plist, 0), (f'{identity.BOOT_UUID.search("00000000-0000-0000-0000-000000000000").group()}\n'
                                            f'piano-reset-after=240\n{plist}00000000-0000-0000-0000-000000000000\n', 0), ('junk', 1)):
                capture = Path(tmp) / 'capture.txt'
                capture.write_text(text)
                result = subprocess.run([sys.executable, '-I', str(DEVICE / 'tooling/persist/installed_boot_identity.py'),
                                         str(capture), '--memsize', str(24741318656)], capture_output=True, text=True)
                self.assertEqual(result.returncode, code, result.stdout + result.stderr)
                if code == 0:
                    self.assertEqual(result.stdout.strip().splitlines()[-1], 'RESULT PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
