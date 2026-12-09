#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The RAM capacities as fixtures (tooling/adt/fixtures/*.json), and the reader of a unit's DDR top.

On the on-demand memory line (DESIGN-unified-memory.md, IMPL-WP2 and IMPL-WP8) no builder takes a RAM SKU as an input: a 0006
DarwinBoot probes the live unit (FDT /memory, /reserved-memory, /ddr-regions) and draws its own window, and the kexts are clients of
the kernel's VM (PianoRam.h over k27 0136). So the numbers that were a per-SKU table are now evidence: one fixture per capacity,
each the input the probe reads and the plan it must give (MemoryPlan's host tests, test-memory-plan.py and
test-check-memory-plan.py, build from these files).

  fixture            DDR top       MAIN (probed)  /pram        legacy L2 line (an FD before 0006)  evidence
  16g-measured       0xc00000000   14 GiB         0xbffe00000  13308 MiB                          measured (pad1's running DT)
  24g-pad2-measured  0xe00000000   22 GiB         0xdffe00000  none: it boots the 16g line        measured (pad2's probed plan)
  12g-inferred       0xb00000000   10 GiB         0xaffe00000  9212 MiB                           inferred (the 12 GB maps on disk)
  8g-inferred        0xa00000000   6 GiB          0x9ffe00000  5116 MiB                           inferred (arithmetic only)

Schema `memory-plan-fixture/1`: ddr_regions and memory are (base, size) pairs in hex, as /ddr-regions and /memory reg carry them
(the inferred fixtures take pad1's measured low rows and holes and change MAIN only; 24g-pad2-measured is the 24 GB unit's own
plan: banks 2 + 6 + 16 GiB, holes 13.02 + 2 + 203 MiB, and `adopted`, the outside runs of its step-3 RAM console);
reserved_memory is /reserved-memory; holes are the holes inside MAIN (the probed plan's excluded list); expected is the L0 plan
MemoryPlan must build; legacy is the static line a `make-piano-adt.py --ram NAME` ADT carries for an FD before 0006, which ignores the
memory-plan placeholders and uses the ADT's own values. A 24 GB unit has no such line (its request would exceed DarwinBoot's 13 GiB
bound): with an old FD it boots the 16g line. `legacy.owned` is the run less 4 MiB (/pram and the kernel collection's block offset): the
static line of an FD before 0006 only. The probed plan (0006) has no such headroom: its window ends where /pram starts, so
`window_top` is `pram_base` (the probed top less 2 MiB: /pram's 1 MiB, then 1 MiB unmanaged above it) for every unit, derived
from the top and never a per-unit constant; `expected.window_bytes` of a fixture is MAIN less that 2 MiB.

The old-FD fallback (OldFdFallback) stays what the universal ADT carries by default: the smallest class's run, its request one
2 MiB block lower, the one static geometry an FD before 0006 serves on 8, 12, 16 and 24 GB alike (review P1-4).

What is gone with the fixed profiles (IMPL-WP3 to IMPL-WP6): the GPU memory cap (`piano-gpu-mem-cap-mib`: no kext reads it, and no
builder emits it), the extra-RAM pools (`piano-extra-ram*`), the GPU tier (`piano-gpu-tier`), the 4K video reservation
(`piano-video-4k`) and the compressor pool pin (`vm_compression_limit=1572864`: k27 0137 sizes the pool from the memory the kernel
manages when the argument is absent).

Detection ("the DDR size the boot chain reports"): XBL trains the DDR and writes the SMEM RAM-partition table; ABL builds /memory and
/ddr-regions from it in the device tree it boots. On Android without root:
  adb shell cat /sys/firmware/devicetree/base/memory/reg > memory-reg.bin
  python3 tooling/adt/ram_profiles.py --dt-reg memory-reg.bin --out out/ram-<serial>.json
The DDR top is the end of the /memory range that holds RUN_BASE (0x8c0000000). The capacity is the fixture with that top; a top above
every fixture's takes the largest (nothing larger is known); anything else is REFUSED (exit 2) with the measured top printed.
--meminfo and --ddr-reg are cross-checks (the nominal class): a disagreement refuses too, it is never averaged.
The unit fact is two fields, `ram_profile` and `ram_run_top`, in the JSON --out writes and in tooling/persist/unit_probe.py's profile:
a unit fact for the run log and the post-boot cross-check, never a builder's input.

    ram_profiles.py --dt-reg FILE [--cells A S] [--ddr-reg FILE ...] [--meminfo FILE] [--out UNIT.json]
    ram_profiles.py --iomem FILE | --unit-top HEX      (the same from /proc/iomem or a known top)
    ram_profiles.py --adt ADT                          the legacy line an ADT carries, and whether it is consistent (exit 1 if not)
    ram_profiles.py --show [NAME]                      the fixtures
"""
import argparse
import importlib.util
import json
import re
import struct
import sys
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
FIXTURES = Path(__file__).resolve().parent / 'fixtures'
SCHEMA = 'memory-plan-fixture/1'
PAIR_KEYS = ('ddr_regions', 'memory', 'reserved_memory', 'holes')   # (base, size) rows, as /ddr-regions and /memory carry them

RUN_BASE = 0x8c0000000            # the hole-free run's base on every map seen: the legacy L2 lines, and where a unit's DDR top is read
MAIN_BASE = 0x880000000           # the probed plan's MAIN base (MemoryPlan L0 on every fixture)
HEADROOM = 4 << 20                # the LEGACY L2 line only (an FD before 0006): /pram (1 MiB) + the kernel collection's 2 MiB block offset
PRAM_SIZE = 1 << 20
PRAM_BELOW_TOP = 2 << 20          # /pram starts here under the probed top; the probed plan's window ends at /pram's start
BLOCK = 2 << 20                   # DarwinBoot's window block
WINDOW_MIN, WINDOW_MAX = 0x10000000, 0x340000000   # WindowSize.h DarwinWindowSizeValid
BOOTSTRAP_PAGES = 48              # k27 0051: 2 + 2 x (1 GiB regions) used
MIB, GIB = 1 << 20, 1 << 30
DEFAULT = '16g'
RAM_CLASSES_GIB = (8, 12, 16, 24)
RAM_TOLERANCE_GIB = 2.0           # MemTotal is below the nominal class (16 GB unit: 14.98 GiB)
HIGH_DRAM_BASE = 0x800000000      # DDR top = this + the nominal class, on every SM8750 map on disk


class Unknown(ValueError):
    """A RAM size no fixture describes (the tools exit 2 with the message and the measured top)."""


def _pairs(rows):
    return tuple((int(base, 16), int(size, 16)) for base, size in rows)


def _number(value):
    return int(value, 16) if isinstance(value, str) else value


def fixture_files():
    """{fixture name: (path, parsed JSON)} of fixtures/*.json, by capacity."""
    rows = {}
    for path in sorted(FIXTURES.glob('*.json')):
        data = json.loads(path.read_text())
        if data.get('schema') != SCHEMA:
            raise ValueError(f'{path.name}: schema {data.get("schema")!r}, not {SCHEMA}')
        if data['name'] in rows:
            raise ValueError(f'{path.name} and {rows[data["name"]][0].name} are both fixture {data["name"]!r}: one capacity, one file')
        rows[data['name']] = (path, data)
    return dict(sorted(rows.items(), key=lambda item: item[1][1]['gib']))


FIXTURE_FILES = fixture_files()


def fixture(name):
    """Fixture NAME as numbers: ddr_regions, memory, reserved_memory and holes as ((base, size) ints); expected as the L0 plan
    MemoryPlan must build (excluded as pairs, the rest as ints); `adopted`, the outside runs a measured unit's console listed
    (() where none was captured). What the MemoryPlan host tests build an FDT from."""
    try:
        _, data = FIXTURE_FILES[name]
    except KeyError:
        raise Unknown(f'fixture {name!r}: unknown (known: {", ".join(FIXTURE_FILES)})') from None
    out = {key: _pairs(data[key]) for key in PAIR_KEYS}
    out.update(name=data['name'], gib=data['gib'], evidence=data['evidence'], source=data['source'],
               adopted=_pairs(data.get('adopted') or ()),
               expected={key: _pairs(value) if key == 'excluded' else _number(value) for key, value in data['expected'].items()})
    return out


class Profile:
    """One capacity, read from its fixture. run_top is the DDR top (the probed plan's MAIN end) and pram_base the /pram 2 MiB
    below it, on every capacity. The legacy L2 line (run, owned: the static values an FD before 0006 uses as they are) is
    there only for a capacity that has one; `boots` names the line an old FD boots a capacity without its own."""

    def __init__(self, name, gib, run_top, evidence, source, *, legacy=None, boots=None, path=None):
        self.name = name                # '8g' | '12g' | '16g' | '24g'
        self.gib = gib                  # the nominal class
        self.run_top = run_top          # the DDR top: the end of the hole-free run RUN_BASE..run_top
        self.evidence = evidence        # 'measured' | 'inferred'
        self.measured = evidence == 'measured'   # a unit's own DT gave this top
        self.source = source
        self.path = path                # the fixture file
        self.legacy = legacy            # {'run_base','run','owned','window_mib'} or None
        self.boots = boots              # the legacy line an old FD boots for a capacity without its own
        self.run = legacy['run'] if legacy else None             # bytes of the hole-free run RUN_BASE..run_top
        self.owned = legacy['owned'] if legacy else None         # XNU's window request (darwinboot-memory-size)
        self.pram_base = run_top - PRAM_BELOW_TOP

    @classmethod
    def from_fixture(cls, path, data):
        legacy = data.get('legacy') or {}
        line = None
        if 'run' in legacy:
            line = {'run_base': _number(legacy['run_base']), 'run': _number(legacy['run']), 'owned': _number(legacy['owned']),
                    'window_mib': legacy['window_mib']}
        return cls(data['name'], data['gib'], _number(data['expected']['main_end']), data['evidence'], data['source'],
                   legacy=line, boots=legacy.get('boots'), path=path)

    @property
    def window_mib(self):
        """The legacy L2 window request in MiB (None for a capacity without a static line)."""
        return self.owned >> 20 if self.owned is not None else None

    @property
    def window_top(self):
        """Where the probed plan's window ends (0006 MemoryPlan): /pram's start. The 2 MiB block-offset guard is not kept."""
        return self.pram_base

    @property
    def window_bytes(self):
        """The probed plan's L0 window with no hole: MAIN less the 2 MiB /pram sits in (hw.memsize adds the adopted runs, takes
        the excluded holes)."""
        return self.window_top - MAIN_BASE

    @property
    def main_span(self):
        """The probed plan's MAIN span: MAIN_BASE to the DDR top."""
        return self.run_top - MAIN_BASE

    @property
    def bootstrap_pages(self):
        """k27 0051's table at the worst kernel collection offset (just under 2 MiB into its block): a legacy L2 line's."""
        start = RUN_BASE + BLOCK - 1
        return 2 + 2 * ((start + self.owned - 1) // GIB - start // GIB + 1)

    def fits(self, unit_run_top):
        """The unit's DDR run reaches this capacity's top (None: nothing is known, so nothing fits)."""
        return unit_run_top is not None and self.run_top <= unit_run_top

    def as_dict(self):
        line = ({key: hex(value) for key, value in self.legacy.items() if key != 'window_mib'} |
                {'window_mib': self.legacy['window_mib']}) if self.legacy else self.boots
        return {'ram_profile': self.name, 'ram_gib': self.gib, 'ram_measured': self.measured, 'evidence': self.evidence,
                'dram_top': hex(self.run_top), 'main_base': hex(MAIN_BASE), 'main_span': hex(self.main_span),
                'pram_base': hex(self.pram_base), 'legacy_l2': line, 'source': self.source}

    def __repr__(self):
        return f'Profile({self.name})'


PROFILES = tuple(Profile.from_fixture(path, data) for path, data in FIXTURE_FILES.values())
BY_NAME = {p.name: p for p in PROFILES}
LARGEST = max(PROFILES, key=lambda p: p.run_top)
LEGACY_ROWS = tuple(p for p in PROFILES if p.legacy)     # the capacities an FD before 0006 serves with their own static line
TABLE_JSON = 'ram_profile'


class OldFdFallback(Profile):
    """The static geometry of the ONE universal ADT (tooling/adt/make-piano-adt.py's default) for an FD before
    firmware/patches/darwinboot/0006: that DarwinBoot's DarwinWindowFit takes a request at or below its 8 GiB floor only whole,
    never shrunk, and /pram is the ADT's. One geometry is safe on 8, 12, 16 and 24 GB alike only as the smallest class's: its run
    exists on every unit seen, its /pram (run top less 2 MiB) is inside every unit's DRAM, and its request fits whole on all of
    them. The request is one 2 MiB block below that row's, so it is no row's window: no tool takes a capacity from a universal ADT.
    A 0006 FD overwrites all of it from the live probe (L0/L1); only this compatibility path uses the common floor."""
    name = 'old-fd'

    def __init__(self):
        row = min(LEGACY_ROWS, key=lambda p: p.run)
        super().__init__(self.name, row.gib, row.run_top, row.evidence,
                         'the universal ADT\'s static geometry for an FD before 0006: the smallest class\'s run',
                         legacy={**row.legacy, 'owned': row.owned - BLOCK}, path=row.path)


OLD_FD_FALLBACK = OldFdFallback()


def names():
    """Every capacity a fixture describes (8g, 12g, 16g, 24g)."""
    return tuple(p.name for p in PROFILES)


def legacy_names():
    """The capacities with a static L2 line: the `--ram` values make-piano-adt.py takes for a legacy ADT (24g has none)."""
    return tuple(p.name for p in LEGACY_ROWS)


def old_fd_fallback():
    """The line the universal ADT carries for an FD before 0006 (OldFdFallback): not a capacity of the fixtures, never a --ram value."""
    return OLD_FD_FALLBACK


def get(name):
    """The fixture NAME ('8g', '12g', '16g', '24g'), else None."""
    return BY_NAME.get(name)


def require(name):
    """The fixture NAME, or Unknown naming them (an argparse choices list would hide the reason)."""
    profile = get(name)
    if profile is None:
        raise Unknown(f'RAM profile {name!r}: unknown (known: {", ".join(names())})')
    return profile


def of_window(window):
    """The legacy line whose XNU window is WINDOW bytes, else None (no line: a --ram-window test ADT, or no request)."""
    return next((p for p in LEGACY_ROWS if p.owned == window), None)


def of_dram(base, size):
    """The legacy line whose DRAM range is BASE + SIZE, else None."""
    return next((p for p in LEGACY_ROWS if (base, size) == (RUN_BASE, p.run)), None)


def run_top_of(banks):
    """The DDR top the unit's own memory ranges give: the end of the merged range [start, end) that holds RUN_BASE, else None
    (no range holds the run base: a map this table does not know, or the ranges are not DRAM). ABL's /memory splits the run
    where the DDR regions meet (the 16 GB unit's: 0x8c0000000..0xa00000000 and 0xa00000000..0xc00000000), so the ranges are
    merged first: both describe one hole-free run."""
    ends = [end for start, end in merge(banks) if start <= RUN_BASE < end]
    return max(ends) if ends else None


def ram_class_of(memtotal_kib):
    """The nominal class MemTotal comes closest to (detect-unit.py's rule: within RAM_TOLERANCE_GIB), else None."""
    if not memtotal_kib:
        return None
    gib = memtotal_kib / 2 ** 20
    nominal = min(RAM_CLASSES_GIB, key=lambda r: abs(r - gib))
    return nominal if abs(nominal - gib) <= RAM_TOLERANCE_GIB else None


def detect(run_top, memtotal_kib=None, ddr_bytes=None, class_gib=None):
    """The capacity of a unit whose DDR run ends at RUN_TOP: (profile or None, how it was found, problems).
    An exact top is that fixture; a top above every fixture's takes the largest (nothing larger is known); anything else is no
    capacity. MemTotal's class, the ddr-regions' sum and a RAM class already read (unit_probe.py) are cross-checks: a
    disagreement is a problem (the two views disagree)."""
    problems = []
    if run_top is None:
        return None, 'no DDR run top was read', ['no RAM fact: read the unit\'s /memory/reg (ram_profiles.py --dt-reg)']
    if run_top % BLOCK:
        problems.append(f'DDR run top {run_top:#x} is not in 2 MiB steps: not a DRAM boundary these fixtures know')
    profile = next((p for p in PROFILES if p.run_top == run_top), None)
    if profile is not None:
        how = f'the unit\'s DDR run ends at {run_top:#x}'
    elif run_top > LARGEST.run_top:
        profile, how = LARGEST, f'DDR top {run_top:#x} is above every fixture\'s (the largest, {LARGEST.name}, ends at ' \
                                  f'{LARGEST.run_top:#x}): that capacity is taken'
    else:
        low = max((p for p in PROFILES if p.run_top < run_top), key=lambda p: p.run_top, default=None)
        return None, f'DDR run top {run_top:#x}', problems + [
            f'DDR run top {run_top:#x} is no fixture\'s DDR top: it is {f"between {low.name}\'s {low.run_top:#x} and " if low else "below "}'
            f'{next(p for p in PROFILES if p.run_top > run_top).run_top:#x} (known tops: '
            + ', '.join(f'{p.name} {p.run_top:#x}' for p in PROFILES) + ')']
    for label, gib in (('MemTotal', ram_class_of(memtotal_kib)), ('ddr-regions', ddr_bytes >> 30 if ddr_bytes else None),
                       ('the RAM class', class_gib)):
        if gib is None:
            continue
        if gib != profile.gib and not (profile is LARGEST and gib > profile.gib):
            problems.append(f'{label} says {gib} GiB but the DDR run top says {profile.gib} GiB ({profile.name}): the two views '
                            'disagree: re-probe, never average')
    return profile, how, problems


def dt_reg_pairs(data, address_cells=2, size_cells=2):
    """/sys/firmware/devicetree/base/memory/reg as raw bytes: big-endian cells, (address, size) pairs -> merged [start, end) ranges."""
    data = bytes(data)
    cell, stride = 4, 4 * (address_cells + size_cells)
    if not data or len(data) % stride:
        raise ValueError(f'reg is {len(data)} bytes: not a whole number of {address_cells}+{size_cells} cells')
    pairs = []
    for at in range(0, len(data), stride):
        address = int.from_bytes(data[at:at + 4 * address_cells], 'big')
        size = int.from_bytes(data[at + 4 * address_cells:at + stride], 'big')
        if size:
            pairs.append([address, address + size])
    return merge(pairs)


def merge(intervals):
    out = []
    for a, b in sorted(intervals):
        if a >= b:
            continue
        if out and a <= out[-1][1]:
            out[-1][1] = max(b, out[-1][1])
        else:
            out.append([a, b])
    return out


def iomem_banks(text):
    """/proc/iomem: the merged 'System RAM' ranges (the addresses are zeroes without root)."""
    rows = [(int(m.group(1), 16), int(m.group(2), 16) + 1) for m in
            re.finditer(r'^\s*([0-9a-f]+)-([0-9a-f]+) : System RAM$', text, re.M)]
    return merge(rows)


def adt_facts(adt):
    """(dram_base, dram_size, window or None, pram_base, pram_size or None) of an ADT file or bytes."""
    spec = importlib.util.spec_from_file_location('adt_dump', Path(__file__).resolve().parent / 'adt-dump.py')
    dump = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dump)
    data = Path(adt).read_bytes() if isinstance(adt, (str, Path)) else bytes(adt)
    _, children = dump.parse_tree(data)
    facts = {}
    for props, _ in children:
        named = dict(props)
        name = named.get('name', b'').rstrip(b'\0')
        if name == b'chosen':
            for key in ('dram-base', 'dram-size'):
                if len(named.get(key, b'')) != 8:
                    raise ValueError(f'the ADT\'s /chosen {key} is missing or not 8 bytes')
            facts['dram_base'], facts['dram_size'] = struct.unpack('<Q', named['dram-base'])[0], struct.unpack('<Q', named['dram-size'])[0]
            if 'darwinboot-memory-size' in named:
                facts['window'] = struct.unpack('<Q', named['darwinboot-memory-size'])[0]
        elif name == b'pram' and len(named.get('reg', b'')) == 16:
            facts['pram_base'], facts['pram_size'] = struct.unpack('<QQ', named['reg'])
    if 'dram_base' not in facts:
        raise ValueError('the ADT has no /chosen dram-base/dram-size')
    return facts


def profile_of_adt(adt):
    """(profile or None, problems): the legacy line an ADT's DRAM range names, and whether its window and /pram are that line's."""
    facts = adt_facts(adt)
    profile = of_dram(facts['dram_base'], facts['dram_size'])
    if profile is None:
        return None, [f'DRAM {facts["dram_base"]:#x} + {facts["dram_size"]:#x} is no RAM profile\'s run']
    problems = []
    if facts.get('window') != profile.owned:
        problems.append(f'window {facts.get("window")} is not {profile.name}\'s {profile.window_mib} MiB ({profile.owned:#x})')
    if facts.get('pram_base') != profile.pram_base:
        problems.append(f'/pram at {facts.get("pram_base")} is not {profile.name}\'s {profile.pram_base:#x}')
    return profile, problems


def window_profile(window, adt):
    """The legacy line an ADT asking for WINDOW bytes names: None when the window is no line's (a --ram-window test ADT, or no
    request: nothing is profile-driven), else that line — but only once profile_of_adt has confirmed the ADT's WHOLE geometry is
    that line's. /chosen dram-size and /pram must be the window's line's too: an ADT made with `--ram 16g --ram-window
    0x23fc00000` asks for 12g's window over the 16 GB run and /pram, and taken by its window alone it passes a 12 GB unit's fit
    check with its /pram above that unit's DDR top. ValueError names what is another line's — or missing: an ADT that carries no
    /chosen dram-base/dram-size cannot be checked, so it is not taken.
    A statement about the ADT, not a builder's input (IMPL-WP8: no builder takes a capacity from an ADT). The one caller left
    is tooling/bootimg/build-ram-images.py, for its refusal of a mixed geometry and its build record."""
    row = of_window(window)
    if row is None:
        return None
    by_dram, problems = profile_of_adt(adt)
    if by_dram is None:
        raise ValueError(f'the window {window:#x} is {row.name}\'s, but the ADT\'s DRAM is no RAM profile\'s run: '
                         + '; '.join(problems))
    if by_dram is not row:
        problems.append(f'the window is {row.name}\'s but the DRAM run is {by_dram.name}\'s')
    if problems:
        raise ValueError(f'a {row.name} window over another SKU\'s geometry: ' + '; '.join(problems))
    return row


def status(profile):
    return 'measured on a unit' if profile.measured else 'NOT verified on a real unit'


def show(name='all'):
    """The fixtures (one capacity with NAME), as text."""
    rows = [p for p in PROFILES if name in ('all', p.name)]
    if not rows:
        raise Unknown(f'RAM profile {name!r}: unknown (known: {", ".join(names())})')
    lines = ['name  DDR top       MAIN      /pram        legacy L2 line        status']
    for p in rows:
        line = f'{p.owned:#x} = {p.window_mib:>5} MiB' if p.legacy else f'none (boots {p.boots})'
        lines.append(f'{p.name:<5} {p.run_top:#011x}  {p.main_span >> 30:>2} GiB    {p.pram_base:#011x}  {line}  {status(p)}')
    return '\n'.join(lines)


def unit_fact(profile, run_top, how, problems=()):
    """The two fields every unit profile carries for RAM (`ram_profile`, `ram_run_top`) and how they were found."""
    fact = {'ram_profile': profile.name if profile else None, 'ram_run_top': run_top, 'ram_profile_source': how,
            'ram_measured': profile.measured if profile else None, 'ram_verified': 'no (not verified on a real unit)'}
    if profile is None:
        fact['ram_refused'] = list(problems)
    return fact


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--dt-reg', type=Path, help='raw /sys/firmware/devicetree/base/memory/reg of the unit (adb shell cat: no root needed)')
    p.add_argument('--cells', type=int, nargs=2, default=(2, 2), metavar=('ADDRESS', 'SIZE'), help='the reg cells (piano: 2 2)')
    p.add_argument('--ddr-reg', type=Path, nargs='*', default=[], help='raw ddr-regions/regionN/reg files: the class cross-check')
    p.add_argument('--iomem', type=Path, help='a saved /proc/iomem (its addresses are zeroes without root)')
    p.add_argument('--meminfo', type=Path, help='a saved /proc/meminfo: the class cross-check')
    p.add_argument('--unit-top', type=lambda v: int(v, 0), help='a DDR run top already read (bytes)')
    p.add_argument('--adt', type=Path, help='the profile an ADT carries, and whether its window and /pram are that row\'s')
    p.add_argument('--out', type=Path, help='write the unit\'s RAM fact JSON here (ram_profile, ram_run_top)')
    p.add_argument('--show', nargs='?', const='all', metavar='NAME', help='print the table (or one row) and exit')
    a = p.parse_args()
    if a.show:
        try:
            print(show(a.show))
        except Unknown as error:
            sys.exit(str(error))
        return 0
    if a.adt:
        try:
            profile, problems = profile_of_adt(a.adt)
        except (OSError, ValueError) as error:
            sys.exit(str(error))
        for problem in problems:
            print('PROBLEM: ' + problem)
        print(f'{a.adt.name}: ' + (f'RAM profile {profile.name} ({status(profile)})' if profile and not problems else
                                   f'no consistent RAM profile ({profile.name})' if profile else 'no RAM profile'))
        return 1 if problems or profile is None else 0
    given = [source for source, value in (('--dt-reg', a.dt_reg), ('--iomem', a.iomem), ('--unit-top', a.unit_top)) if value]
    if len(given) != 1:
        p.error('exactly one of --dt-reg / --iomem / --unit-top (else --adt or --show)')
    memtotal = ddr_bytes = None
    try:
        if given[0] == '--dt-reg':
            run_top, where = run_top_of(dt_reg_pairs(a.dt_reg.read_bytes(), *a.cells)), 'from /memory/reg'
        elif given[0] == '--iomem':
            run_top, where = run_top_of(iomem_banks(a.iomem.read_text())), 'from /proc/iomem'
        else:
            run_top, where = a.unit_top, 'a given top'
        if a.meminfo:
            m = re.search(r'^MemTotal:\s+(\d+)\s+kB$', a.meminfo.read_text(errors='replace'), re.M)
            memtotal = int(m.group(1)) if m else None
        for path in a.ddr_reg:
            ddr_bytes = (ddr_bytes or 0) + sum(end - start for start, end in dt_reg_pairs(path.read_bytes(), *a.cells))
    except (OSError, ValueError) as error:
        sys.exit(str(error))
    profile, how, problems = detect(run_top, memtotal, ddr_bytes)
    if profile is None or problems:
        # No row for this top, or a cross-check that disagrees: the JSON leaves ram_profile None and says why.
        for problem in problems:
            print('PROBLEM: ' + problem)
        why = problems[-1] if profile is None else f'{how}: ' + '; '.join(problems)
        print(f'REFUSED: {why}', file=sys.stderr)
        if a.out:
            a.out.parent.mkdir(parents=True, exist_ok=True)
            a.out.write_text(json.dumps(unit_fact(None, run_top, how, problems), indent=1, sort_keys=True) + '\n')
        return 2
    if a.out:
        a.out.parent.mkdir(parents=True, exist_ok=True)
        a.out.write_text(json.dumps(unit_fact(profile, run_top, how), indent=1, sort_keys=True) + '\n')
    print(f'DDR run top {run_top:#x} ({where}): {profile.name}: MAIN {profile.main_span >> 30} GiB, /pram {profile.pram_base:#x}, '
          + (f'legacy L2 window {profile.window_mib} MiB' if profile.legacy else f'no legacy L2 line (an old FD boots {profile.boots})')
          + f'; {status(profile)}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
