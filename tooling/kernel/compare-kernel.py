#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Compare two linked kernels: defined symbols, sysctl paths and segment sizes.

usage: compare-kernel.py [--json FILE] REFERENCE CANDIDATE

The symbol comparison takes the names of every defined nlist_64 entry of the
symbol table (external and local, stabs excluded). The sysctl comparison takes
the static sysctl OIDs (their sysctl__<parents>_<name> symbols) and resolves
each one to its path (machdep.piano_sleep). Both only depend on the sources
and the compile recipes, not on the link layout, the build time or object
paths. Exit status 0 when the symbol sets and the sysctl paths are equal and
__TEXT_EXEC,__text is within the tolerance.
"""

import argparse
import json
import struct
import sys
from pathlib import Path

N_TYPE, N_EXT, N_STAB = 0x0e, 0x01, 0xe0
N_UNDF, N_PBUD = 0x00, 0x0c
SIZED = ('__TEXT_EXEC,__text', '__TEXT_EXEC,__cstring', '__TEXT,__const', '__DATA_CONST,__const', '__DATA,__data',
         '__DATA,__common', '__DATA,__bss')


def load_commands(data):
    if struct.unpack_from('<I', data)[0] != 0xfeedfacf:
        raise ValueError('not a 64-bit little-endian Mach-O')
    offset = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        cmd, size = struct.unpack_from('<II', data, offset)
        yield cmd, offset
        offset += size


def sections(data):
    """section name -> (address, size, file offset); segment name -> (address, virtual size)."""
    found, segments = {}, {}
    for cmd, offset in load_commands(data):
        if cmd != 0x19:
            continue
        name = data[offset + 8:offset + 24].rstrip(b'\0').decode()
        vmaddr, vmsize = struct.unpack_from('<QQ', data, offset + 24)
        segments[name] = (vmaddr, vmsize)
        for index in range(struct.unpack_from('<I', data, offset + 64)[0]):
            sec = offset + 72 + 80 * index
            sect = data[sec:sec + 16].rstrip(b'\0').decode()
            addr, size = struct.unpack_from('<QQ', data, sec + 32)
            found[f'{name},{sect}'] = (addr, size, struct.unpack_from('<I', data, sec + 48)[0])
    return found, segments


def symbol_table(data):
    """(name, nlist type, value) of every defined entry: external and local, stabs excluded."""
    for cmd, offset in load_commands(data):
        if cmd != 0x2:  # LC_SYMTAB
            continue
        symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', data, offset + 8)
        for index in range(nsyms):
            strx, ntype, _, _, value = struct.unpack_from('<IBBHQ', data, symoff + 16 * index)
            if ntype & N_STAB or ntype & N_TYPE in (N_UNDF, N_PBUD):
                continue
            yield data[stroff + strx:data.index(b'\0', stroff + strx)].decode('utf-8', 'replace'), ntype, value


def defined_symbols(data):
    """name -> sorted list of nlist type bytes."""
    symbols = {}
    for name, ntype, _ in symbol_table(data):
        symbols.setdefault(name, []).append(ntype)
    return {name: sorted(values) for name, values in symbols.items()}


def file_offset(sections_of, address):
    for _, (addr, size, offset) in sections_of.items():
        if offset and addr <= address < addr + size:
            return offset + address - addr
    return None


def cstring(data, sections_of, address):
    for name, (addr, size, offset) in sections_of.items():
        if addr <= address < addr + size and name.split(',')[1] == '__cstring':
            start = offset + address - addr
            return data[start:data.index(b'\0', start)].decode('ascii', 'replace')
    return None


def address_of(stored):
    """A data pointer of the arm64e kernel: bits 0..47 are the address, bits 48.. a tag the boot signs."""
    low = stored & 0xffff_ffff_ffff
    return low | (0xffff_0000_0000_0000 if low & 1 << 47 else 0)


# struct sysctl_oid (bsd/sys/sysctl.h), LP64: oid_name at 40, oid_version at 72
NAME_POINTER, VERSION = struct.Struct('<Q'), struct.Struct('<i')
SYSCTL_OID_VERSION = 1


def sysctls(data, sections_of, symbols):
    """Paths of the static sysctl OIDs. SYSCTL_* names each one sysctl__<parents>_<name>; the path is the symbol's
    parent chain and the struct's own name string."""
    paths = set()
    for name, _, value in symbols:
        if not name.startswith('_sysctl__') or name.endswith(('_children', '_siblings')):
            continue
        offset = file_offset(sections_of, value)
        if offset is None or VERSION.unpack_from(data, offset + 72)[0] != SYSCTL_OID_VERSION:
            continue
        leaf = cstring(data, sections_of, address_of(NAME_POINTER.unpack_from(data, offset + 40)[0]))
        if leaf and name.endswith('_' + leaf):
            paths.add(f"{name[len('_sysctl__'):-len(leaf)].replace('_', '.')}{leaf}")
    return paths


def describe(path):
    data = Path(path).read_bytes()
    found, segments = sections(data)
    symbols = list(symbol_table(data))
    return {'path': str(path), 'bytes': len(data), 'symbols': {name for name, _, _ in symbols},
            'sysctls': sysctls(data, found, symbols),
            'sizes': {name: found[name][1] for name in SIZED if name in found},
            'segments': {name: segments[name][1] for name in ('__TEXT_EXEC', '__TEXT', '__DATA_CONST', '__DATA')}}


def difference(reference, candidate, key):
    return {'only_reference': sorted(reference[key] - candidate[key]),
            'only_candidate': sorted(candidate[key] - reference[key])}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--json', type=Path, help='write the full comparison to this file')
    parser.add_argument('--tolerance', type=float, default=0.0,
                        help='allowed relative difference of __TEXT_EXEC,__text (0: report only)')
    parser.add_argument('reference', type=Path)
    parser.add_argument('candidate', type=Path)
    args = parser.parse_args()
    try:
        reference, candidate = describe(args.reference), describe(args.candidate)
    except (OSError, ValueError, struct.error) as error:
        parser.exit(2, f'compare-kernel: {error}\n')
    result = {'reference': {key: reference[key] for key in ('path', 'bytes', 'sizes', 'segments')},
              'candidate': {key: candidate[key] for key in ('path', 'bytes', 'sizes', 'segments')}}
    for key in ('symbols', 'sysctls'):
        result[key] = {'reference': len(reference[key]), 'candidate': len(candidate[key]), **difference(reference, candidate, key)}
    for name, size in reference['sizes'].items():
        other = candidate['sizes'].get(name)
        print(f'{name:24} reference {size:9}  candidate {other:9}  difference {other - size:+8}')
    for key in ('symbols', 'sysctls'):
        entry = result[key]
        print(f'{key:24} reference {entry["reference"]:9}  candidate {entry["candidate"]:9}  '
              f'only reference {len(entry["only_reference"]):5}  only candidate {len(entry["only_candidate"]):5}')
        for name in entry['only_reference'][:40]:
            print(f'   - {name}')
        for name in entry['only_candidate'][:40]:
            print(f'   + {name}')
    if args.json:
        args.json.write_text(json.dumps(result, indent=2, sort_keys=True) + '\n')
    text = reference['sizes']['__TEXT_EXEC,__text']
    change = abs(candidate['sizes']['__TEXT_EXEC,__text'] - text) / text
    equal = all(not result[key]['only_reference'] and not result[key]['only_candidate'] for key in ('symbols', 'sysctls'))
    print('MATCH' if equal else 'DIFFER', f'__TEXT_EXEC,__text change {change:.4%} (tolerance {args.tolerance:.4%})')
    return 0 if equal and change <= args.tolerance else 1


if __name__ == '__main__':
    sys.exit(main())
