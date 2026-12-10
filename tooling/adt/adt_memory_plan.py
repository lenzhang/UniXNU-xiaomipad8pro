#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Add DarwinBoot's universal, zeroed memory-plan placeholders to /chosen.

The static dram-base/dram-size/darwinboot-memory-size and root /pram values are the old-FD fallback (tooling/adt/ram_profiles.py
OldFdFallback: the smallest class's run, its request one block lower): an FD before 0006 boots the universal ADT on 8, 12, 16 and
24 GB alike through the old path, with that window. A new FD requires the complete zeroed set below and replaces it from the live
FDT/EFI map (L0/L1). Without the complete set, a new FD selects L2.

The placeholders are zero for their readers too, not only for DarwinBoot: an FD without the probe leaves them as they are, and
the kernel reads an all-zero darwinboot-dram-banks as no list (patches/k27/0138), so dram-base/dram-size decide what is DRAM there.

piano-inherited-dma is one u32 the hand-off writes after ExitBootServices: the Final inherited-DMA count (0xffffffff = unknown, the
DXE heap stays out; n = the firmware's DMA ranges kept out of the VM). The FD takes it as optional (an ADT without it still boots);
this tool always adds it, and the memory-plan set is the six names.

piano-inherited-dma-why is OPTIONAL and never part of that set: 32 zeroed bytes (8 u32) the hand-off fills after ExitBootServices
with why the inherited-DMA reads answered as they did (DarwinBoot 0006 InheritedDma.h ExtraRamWhyEncode; k27 0144 prints it). The FD
writes it only when it is in /chosen with exactly that size; an ADT without it boots exactly as before. memory_plan_properties and
has_memory_plan see the six names only; optional_properties returns it; add_optional_placeholders adds it to a complete set.

darwinboot-memory-held is the second optional one: 544 zeroed bytes (32 records of 17: base, size, the EFI type byte) the
hand-off fills after ExitBootServices with the held list (DarwinBoot 0006 MemoryPlanHeld; k27 0143 prints it): the DRAM below
4 GiB the VM does not manage, run by run, each with the type the final EFI map showed for it. The same rules: written only into
a placeholder of exactly that size, an ADT without it boots exactly as before, never part of the six-name set. The pair rule
(tooling/persist/maint-session.py) reads the optional names too, so an ESP that carries it is installed only with a DarwinBoot
that writes it: the FD and its ESP move together.

piano-fastrpc-dma is an image opt-in. The patched FD removes the arena from the final outside runs and writes its base
and size here and in the kept list. Use --fastrpc-dma on the command line to add it to a qualification ADT.
"""
import struct
from pathlib import Path

PLACEHOLDERS = (
    ('darwinboot-dram-banks', 16 * 16),
    ('darwinboot-memory-excluded', 16 * 16),
    ('darwinboot-memory-outside', 128 * 16),
    ('darwinboot-memory-outside-kept', 16 * 16),
    ('piano-memory-plan', 80),
    ('piano-inherited-dma', 4),
)
NAMES = frozenset(name for name, _ in PLACEHOLDERS)
OPTIONAL_PLACEHOLDERS = (
    ('piano-inherited-dma-why', 32),
    ('darwinboot-memory-held', 32 * 17),
    ('piano-fastrpc-dma', 16),
)
OPTIONAL_NAMES = frozenset(name for name, _ in OPTIONAL_PLACEHOLDERS)


def _chosen(t):
    chosen = None

    def walk(off, depth):
        nonlocal chosen
        if depth > 64 or len(t) - off < 8:
            raise ValueError('invalid ADT node header or nesting depth')
        nprops, nchildren = struct.unpack_from('<II', t, off)
        o = off + 8
        name = None
        values = {}
        for _ in range(nprops):
            if len(t) - o < 36:
                raise ValueError('truncated ADT property header')
            pname, terminator, _ = t[o:o + 32].partition(b'\0')
            if not terminator:
                raise ValueError('unterminated ADT property name')
            word, = struct.unpack_from('<I', t, o + 32)
            length = word & 0x7fffffff
            start = o + 36
            o = start + ((length + 3) & ~3)
            if o > len(t):
                raise ValueError('truncated ADT property value or padding')
            key = pname.decode(errors='replace')
            if key == 'name':
                if name is not None:
                    raise ValueError('duplicate ADT node name property')
                name = t[start:start + length]
            if key in NAMES or key in OPTIONAL_NAMES:
                if key in values:
                    raise ValueError(f'duplicate {key} properties')
                if word & 0x80000000:
                    raise ValueError(f'{key} has a flagged length')
                values[key] = bytes(t[start:start + length])
        if depth == 1 and name == b'chosen\0':
            if chosen is not None:
                raise ValueError('duplicate /chosen nodes')
            chosen = off, o, values
        elif values:
            raise ValueError('memory-plan placeholder outside /chosen')
        for _ in range(nchildren):
            o = walk(o, depth + 1)
        return o

    if walk(0, 0) != len(t):
        raise ValueError('trailing bytes after the ADT root')
    if chosen is None:
        raise ValueError('no /chosen node')
    return chosen


def find_chosen(t):
    off, props_end, _ = _chosen(t)
    return off, props_end


def memory_plan_properties(t):
    return {k: v for k, v in _chosen(t)[2].items() if k in NAMES}


def optional_properties(t):
    return {k: v for k, v in _chosen(t)[2].items() if k in OPTIONAL_NAMES}


def has_memory_plan(t):
    values = memory_plan_properties(t)
    return set(values) == NAMES


def add_memory_plan_placeholders(tree):
    t = bytearray(tree)
    off, props_end, values = _chosen(t)
    if values:
        raise ValueError('/chosen already has a memory-plan placeholder')
    payload = b''.join(name.encode().ljust(32, b'\0') + struct.pack('<I', size) + bytes(size)
                       for name, size in PLACEHOLDERS)
    t[props_end:props_end] = payload
    struct.pack_into('<I', t, off, struct.unpack_from('<I', t, off)[0] + len(PLACEHOLDERS))
    return bytes(t)


def ensure_memory_plan_placeholders(tree):
    values = memory_plan_properties(tree)
    if not values:
        return add_memory_plan_placeholders(tree)
    if set(values) != NAMES:
        raise ValueError('/chosen memory-plan placeholder set is incomplete')
    for name, size in PLACEHOLDERS:
        if values[name] != bytes(size):
            raise ValueError(f'/chosen {name} must be a {size}-byte zeroed placeholder')
    _check_optional(tree)
    return tree


def _check_optional(tree):
    optional = optional_properties(tree)
    for name, size in OPTIONAL_PLACEHOLDERS:
        if name in optional and optional[name] != bytes(size):
            raise ValueError(f'/chosen {name} must be a {size}-byte zeroed placeholder')
    return optional


def add_optional_placeholders(tree, names=None):
    """Append the optional placeholders (all, or the given names) to a /chosen that has the complete zeroed set."""
    wanted = [(n, size) for n, size in OPTIONAL_PLACEHOLDERS if names is None or n in names]
    if names is not None and set(names) - OPTIONAL_NAMES:
        raise ValueError(f'not an optional placeholder: {sorted(set(names) - OPTIONAL_NAMES)}')
    ensure_memory_plan_placeholders(tree)
    if not has_memory_plan(tree):
        raise ValueError('/chosen has no memory-plan placeholder set')
    if any(n in optional_properties(tree) for n, _ in wanted):
        raise ValueError('/chosen already has the optional placeholder')
    t = bytearray(tree)
    off, props_end, _ = _chosen(t)
    t[props_end:props_end] = b''.join(n.encode().ljust(32, b'\0') + struct.pack('<I', size) + bytes(size) for n, size in wanted)
    struct.pack_into('<I', t, off, struct.unpack_from('<I', t, off)[0] + len(wanted))
    return bytes(t)


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--fastrpc-dma', action='store_true', help='opt into the FastRPC low-DMA reservation')
    args = parser.parse_args()
    try:
        data = args.input.read_bytes()
        if args.fastrpc_dma:
            data = ensure_memory_plan_placeholders(data)
            data = add_optional_placeholders(data, ['piano-fastrpc-dma'])
        else:
            data = add_memory_plan_placeholders(data)
        args.output.write_bytes(data)
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')
    print(f'{args.output}: memory-plan placeholders written')
