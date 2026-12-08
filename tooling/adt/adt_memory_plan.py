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
            if key in NAMES:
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
    return _chosen(t)[2]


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
    return tree


if __name__ == '__main__':
    import sys
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    try:
        data = add_memory_plan_placeholders(Path(sys.argv[1]).read_bytes())
    except (OSError, ValueError) as error:
        sys.exit(str(error))
    Path(sys.argv[2]).write_bytes(data)
    print(f'{sys.argv[2]}: universal memory-plan placeholders added')
