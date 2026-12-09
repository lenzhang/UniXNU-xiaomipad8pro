#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline check of XNU's RAM window. No device is touched.

Legacy/static mode (the default, including build-time old-ADT checks):
    check-ram-window.py --adt ADT --kc KC [--fd FD] [--unit-run-top HEX]
This is DarwinBoot's old L2 request/DarwinWindowFit path and the current 48-page bootstrap table.

Live-plan simulation (a universal ADT with the 0006 placeholders):
    check-ram-window.py --adt ADT --kc KC --fdt LIVE.dtb --efi-map MAP.json [--fd FD]
    check-ram-window.py --adt ADT --kc KC --efi-map MAP.json       # missing FDT -> L1
MAP.json is {"map":[{"base": HEX, "size": HEX, "type": 7, "attribute": HEX}, ...]}. The tool compiles and calls the
production MemoryPlan.h from patch 0006, never a Python SKU table. KC+ADT+optional payload sizes give the real Used input.
"""
import argparse
import importlib.util
import json
import struct
import sys
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
BLOCK = 0x200000
PRAM_SIZE = 0x100000                     # the panic region: XNU maps it at every boot (test-adt-panic-pram.py)
DARWIN_WINDOW_MAX, OLD_MAX = 0x340000000, 0x200000000
BOOTSTRAP_PAGES_L2 = 48                 # current k27 0051
BOOTSTRAP_PAGES_PLAN = 64               # WP1's excluded/outside-capable table


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def align(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def pram(adt_path):
    adt = load('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    _, children = adt.parse_tree(Path(adt_path).read_bytes())
    for props, _ in children:
        named = dict(props)
        if named.get('name', b'').rstrip(b'\0') == b'pram' and len(named.get('reg', b'')) == 16:
            return struct.unpack('<QQ', named['reg'])
    return None


def chosen(adt_path):
    adt = load('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    _, children = adt.parse_tree(Path(adt_path).read_bytes())
    keys = ('dram-base', 'dram-size', 'darwinboot-memory-size')
    for props, _ in children:
        named = dict(props)
        if named.get('name', b'').rstrip(b'\0') == b'chosen':
            values = {k: named[k] for k in keys if k in named}
            if not all(k in values for k in keys[:2]) or any(len(v) != 8 for v in values.values()):
                raise ValueError(f'{adt_path}: missing or invalid /chosen DRAM window properties')
            result = {k: struct.unpack('<Q', v)[0] for k, v in values.items()}
            memory = load('adt_memory_plan', DEVICE / 'tooling/adt/adt_memory_plan.py')
            placeholders = memory.memory_plan_properties(Path(adt_path).read_bytes())
            if placeholders and set(placeholders) != memory.NAMES:
                raise ValueError(f'{adt_path}: incomplete memory-plan placeholder set (not an old L2 ADT)')
            result['universal'] = bool(placeholders)
            return result
    raise ValueError(f'{adt_path}: no /chosen')


def kc_span(kc_path):
    segments = []
    with Path(kc_path).open('rb') as stream:
        header = stream.read(32)
        if len(header) != 32:
            raise ValueError(f'{kc_path}: truncated Mach-O header')
        magic, count, commands_size = struct.unpack('<I12xII8x', header)
        if magic != 0xfeedfacf:
            raise ValueError(f'{kc_path}: expected a 64-bit Mach-O')
        offset, end = 32, 32 + commands_size
        if end > stream.seek(0, 2) or count > commands_size // 8:
            raise ValueError(f'{kc_path}: truncated Mach-O load commands')
        for _ in range(count):
            stream.seek(offset)
            command = stream.read(8)
            if len(command) != 8 or end - offset < 8:
                raise ValueError(f'{kc_path}: truncated Mach-O load command header')
            cmd, size = struct.unpack('<II', command)
            if size < 8 or size % 8 or size > end - offset:
                raise ValueError(f'{kc_path}: invalid Mach-O load command size')
            if cmd == 0x19:
                segment = stream.read(64) if size >= 72 else b''
                if len(segment) != 64:
                    raise ValueError(f'{kc_path}: short LC_SEGMENT_64')
                vmaddr, vmsize = struct.unpack_from('<QQ', segment, 16)
                if vmaddr + vmsize >= 1 << 64:
                    raise ValueError(f'{kc_path}: LC_SEGMENT_64 address overflow')
                if vmsize:
                    segments.append((vmaddr, vmaddr + vmsize))
            offset += size
    if offset != end:
        raise ValueError(f'{kc_path}: Mach-O load commands do not fill the declared size')
    if not segments:
        raise ValueError(f'{kc_path}: no nonempty LC_SEGMENT_64')
    return min(s for s, _ in segments), max(e for _, e in segments)


def used_bytes(adt, kc_base, kc_end, args):
    virtual_base = kc_base - (kc_base & (BLOCK - 1))
    tree = align(kc_end - virtual_base, 0x4000) + 0x1000
    ramdisk = align(tree + Path(adt).stat().st_size, 0x1000)
    trust = ramdisk + align(args.ramdisk_bytes, 0x1000)
    addon = align(trust + args.trustcache_bytes, 0x4000)
    policy = align(addon + args.addon_bytes, 0x4000)
    return align(policy + args.policy_bytes, 0x4000)


def efi_map(path):
    record = json.loads(Path(path).read_text())
    rows = record['map'] if isinstance(record, dict) else record
    if not isinstance(rows, list) or not rows:
        raise ValueError(f'{path}: expected a nonempty map list')
    out = []
    for i, row in enumerate(rows):
        try:
            base, size, kind = int(row['base'], 0) if isinstance(row['base'], str) else row['base'], \
                               int(row['size'], 0) if isinstance(row['size'], str) else row['size'], int(row['type'])
            attribute = row.get('attribute', 0)
            attribute = int(attribute, 0) if isinstance(attribute, str) else attribute
        except (KeyError, TypeError, ValueError) as error:
            raise ValueError(f'{path}: invalid map row {i}: {error}') from error
        out.append((base, size, kind, attribute))
    return out


def fd_plan_version(fd):
    if not fd:
        return None
    stamp = Path(str(fd) + '.memory-plan')
    if not stamp.is_file():
        return None
    fields = stamp.read_text().split()
    common = load('persist_common', DEVICE / 'tooling/persist/common.py')
    return int(fields[1], 0) if len(fields) == 2 and fields[0] == common.sha(fd) else None


def run_plan(a, c, kc_base, kc_end):
    if not c['universal']:
        raise ValueError('--fdt/--efi-map needs a universal ADT; an old ADT selects L2 instead')
    memory = load('memory_plan', DEVICE / 'tooling/adt/memory_plan.py')
    mp = memory.MemoryPlan()
    fdt = a.fdt.read_bytes() if a.fdt else None
    descriptors = efi_map(a.efi_map)
    used = used_bytes(a.adt, kc_base, kc_end, a)
    plan = mp.build(fdt, a.fdt_address, descriptors, used, kc_base & (BLOCK - 1))
    problems = []
    if plan.level == 255:
        problems.append('no window: MemoryPlan refuses every L0/L1 run of at least 3 GiB')
    version = fd_plan_version(a.fd)
    if a.fd and version != 1:
        problems.append(f'{a.fd}: no matching memory-plan v1 stamp for the live plan')
    if a.unit_run_top and plan.main_end > a.unit_run_top:
        problems.append(f'MAIN ends at {plan.main_end:#x}, above the unit DDR top {a.unit_run_top:#x}')
    if plan.level != 255:
        reserve = max((plan.main_end - plan.window_base) // 64, 32 << 20)
        first_size = plan.high[0].size if plan.high_count else 0
        if plan.level == 0 and first_size < used + reserve:
            problems.append(f'Used {used:#x} + excluded reserve {reserve:#x} exceeds the first high run {first_size:#x}')
        regions = (plan.window_base + plan.window_size - 1) // (1 << 30) - plan.window_base // (1 << 30) + 1
        if 2 + 2 * regions > BOOTSTRAP_PAGES_PLAN:
            problems.append(f'{2 + 2 * regions} bootstrap pages needed, the memory-plan kernel has {BOOTSTRAP_PAGES_PLAN}')
        window_end = plan.window_base + plan.window_size
        if plan.pram_base < window_end:
            problems.append(f'/pram {plan.pram_base:#x} overlaps the window ending {window_end:#x}')
        if plan.pram_base % BLOCK or plan.pram_base + PRAM_SIZE > plan.main_end:
            problems.append(f'/pram {plan.pram_base:#x} is not 2 MiB-aligned inside MAIN ending {plan.main_end:#x}')
        if plan.level == 0 and window_end != plan.pram_base:
            # The rule (0006 MEMORY_PLAN_PRAM_BELOW_TOP): the window ends where /pram starts; the old 4 MiB headroom left a
            # further 2 MiB unmanaged below it.
            problems.append(f'the window ends {window_end:#x}, not at /pram {plan.pram_base:#x} (a MemoryPlan from before the '
                            f'window-at-/pram rule leaves {(plan.pram_base - window_end) >> 20} MiB unmanaged)')
    print(f'MemoryPlan L{plan.level} (reason {plan.reason}): Used {used:#x} ({(used + (1 << 20) - 1 >> 20)} MiB), '
          f'window {plan.window_base:#x}..{plan.window_base + plan.window_size:#x} ({plan.window_size >> 20} MiB), '
          f'MAIN end {plan.main_end:#x}, /pram {plan.pram_base:#x}')
    print(f'DRAM {plan.dram_base:#x} + {plan.dram_size:#x}; usable {plan.usable:#x}; banks {plan.bank_count}, '
          f'excluded {plan.excluded_count}, high runs {plan.high_count}, low candidates {plan.low_count}, '
          f'stranded {plan.stranded_bytes >> 20} MiB; bootstrap limit {BOOTSTRAP_PAGES_PLAN} pages')
    for i in range(plan.high_count):
        row = plan.high[i]
        print(f'high[{i}] {row.base:#x}..{row.base + row.size:#x}')
    for i in range(plan.excluded_count):
        row = plan.excluded[i]
        print(f'excluded[{i}] {row.base:#x}..{row.base + row.size:#x}')
    for problem in problems:
        print('PROBLEM: ' + problem)
    return 1 if problems else 0


def run_legacy(a, c, base, end, pram_reg):
    request = c.get('darwinboot-memory-size', 0x10000000)
    dram = (c['dram-base'], c['dram-base'] + c['dram-size'])
    top = min(dram[1], a.unit_run_top) if a.unit_run_top else dram[1]
    start = (dram[0] + BLOCK - 1) // BLOCK * BLOCK + (base & (BLOCK - 1))
    avail = top - start
    if avail >= request:
        window = request
    elif request > OLD_MAX and avail // BLOCK * BLOCK >= OLD_MAX:
        window = avail // BLOCK * BLOCK
    else:
        window = 0
    bound = OLD_MAX
    if a.fd:
        bound = load('persist_common', DEVICE / 'tooling/persist/common.py').fd_ram_window(a.fd)
    regions = (start + window - 1) // (1 << 30) - start // (1 << 30) + 1 if window else 0
    problems = []
    if request % BLOCK or not 0x10000000 <= request <= DARWIN_WINDOW_MAX:
        problems.append(f'request {request:#x} is outside DarwinBoot\'s bound or not in 2 MiB steps')
    if request > bound:
        problems.append(f'request {request:#x} is past the FD\'s DarwinBoot bound {bound:#x}: that DarwinBoot refuses the ADT')
    if not window:
        problems.append('no window: DarwinBoot would draw NO WINDOW')
    if window and not (dram[0] <= start and start + window <= dram[1]):
        problems.append(f'window {start:#x}..{start + window:#x} is outside the ADT\'s DRAM {dram[0]:#x}..{dram[1]:#x}')
    if window and end - base > window - BLOCK:
        problems.append('the kernel collection alone does not fit the window')
    if window and pram_reg and start + window > pram_reg[0]:
        problems.append(f'window {start:#x}..{start + window:#x} covers /pram at {pram_reg[0]:#x}: the panic region must stay above it')
    if 2 + 2 * regions > BOOTSTRAP_PAGES_L2:
        problems.append(f'{2 + 2 * regions} bootstrap table pages needed, the kernel has {BOOTSTRAP_PAGES_L2}')
    if pram_reg and not (dram[0] <= pram_reg[0] and pram_reg[0] + pram_reg[1] <= top):
        where = 'the unit\'s DDR run' if top != dram[1] else f'the ADT\'s DRAM {dram[0]:#x}..{dram[1]:#x}'
        problems.append(f'/pram {pram_reg[0]:#x}..{pram_reg[0] + pram_reg[1]:#x} is outside {where}')
    if a.unit_run_top and top < dram[1]:
        row = load('ram_profiles', DEVICE / 'tooling/adt/ram_profiles.py').detect(a.unit_run_top)[0]
        problems.append(f'the ADT\'s DRAM {dram[0]:#x}..{dram[1]:#x} is above the unit\'s DDR top {a.unit_run_top:#x}: '
                        + (f'a {row.name} unit: make its ADT with make-piano-adt.py --ram {row.name}' if row else
                           'no RAM profile has that top (tooling/adt/ram_profiles.py)'))
    print(f'ADT: request {request:#x} ({request >> 20} MiB), DRAM {dram[0]:#x}..{dram[1]:#x}; FD bound {bound:#x}; '
          f'KC {base:#x} (block offset {base & (BLOCK - 1):#x}), {(end - base) >> 20} MiB')
    print(f'window with the run whole: {start:#x}..{start + window:#x} ({window >> 20} MiB), {2 + 2 * regions} of '
          f'{BOOTSTRAP_PAGES_L2} bootstrap table pages; the console line to expect: NativeRamBlock: RAM window '
          f'{start:#x}..{start + window:#x} ({window >> 20} MiB)')
    if c['universal']:
        print('static simulation only: the universal ADT selects this L2 path only with an old FD; use --fdt/--efi-map for L0/L1')
    for problem in problems:
        print('PROBLEM: ' + problem)
    return 1 if problems else 0


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--adt', type=Path, required=True)
    p.add_argument('--kc', type=Path, required=True)
    p.add_argument('--fd', type=Path)
    p.add_argument('--unit-run-top', type=lambda v: int(v, 0))
    p.add_argument('--fdt', type=Path, help='live ABL FDT; with --efi-map, simulate L0 (missing -> L1)')
    p.add_argument('--fdt-address', type=lambda v: int(v, 0), default=0x81a00000)
    p.add_argument('--efi-map', type=Path, help='JSON phase-A UEFI descriptors, required for live-plan simulation')
    p.add_argument('--ramdisk-bytes', type=lambda v: int(v, 0), default=0)
    p.add_argument('--trustcache-bytes', type=lambda v: int(v, 0), default=0)
    p.add_argument('--addon-bytes', type=lambda v: int(v, 0), default=0)
    p.add_argument('--policy-bytes', type=lambda v: int(v, 0), default=0)
    a = p.parse_args()
    if a.fdt and not a.efi_map:
        p.error('--fdt needs --efi-map (the phase-A UEFI descriptors)')
    try:
        c = chosen(a.adt)
        base, end = kc_span(a.kc)
        pram_reg = pram(a.adt)
        if a.efi_map:
            return run_plan(a, c, base, end)
        return run_legacy(a, c, base, end, pram_reg)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as error:
        sys.exit(str(error))


if __name__ == '__main__':
    sys.exit(main())
