# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A Mach-O object that holds data and nothing else, written without a compiler: the vendor images a prebuilt release leaves out,
for the kext they are linked into (firmware.py). The installation environment on the tablet has no clang; the bytes and symbols are
those of the assembly `.incbin` of the same images."""
import struct

MH_OBJECT, SUBSECTIONS = 1, 0x2000
CPU_ARM64, SUBTYPE_ARM64E = 0x0100000c, 0x80000002   # arm64e, the pointer authentication ABI's version 0
SEGMENT, SYMTAB, DYSYMTAB, BUILD_VERSION = 0x19, 0x2, 0xb, 0x32
N_SECT_EXT = 0xf
PLATFORM_IOS, IOS_26 = 2, 26 << 16


def write(path, symbols):
    """SYMBOLS: [(name, alignment as a power of two, bytes)], in the order they are laid out in __DATA,__const."""
    data, table, most = bytearray(), [], 0
    for name, align, value in symbols:
        data += bytes(-len(data) % (1 << align))
        table.append((name, len(data)))
        data += value
        most = max(most, align)
    strings, entries = bytearray(b'\0'), b''
    for name, at in sorted(table):   # the external symbols of an object are in name order
        entries += struct.pack('<IBBHQ', len(strings), N_SECT_EXT, 1, 0, at)
        strings += name.encode() + b'\0'
    strings += bytes(-len(strings) % 8)
    commands = 72 + 80 + 24 + 24 + 80
    start = 32 + commands
    start += -start % (1 << most)
    symoff = start + len(data) + -len(data) % 8
    out = struct.pack('<8I', 0xfeedfacf, CPU_ARM64, SUBTYPE_ARM64E, MH_OBJECT, 4, commands, SUBSECTIONS, 0)
    out += struct.pack('<II16sQQQQIIII', SEGMENT, 152, b'', 0, len(data), start, len(data), 7, 7, 1, 0)
    out += struct.pack('<16s16sQQ8I', b'__const', b'__DATA', 0, len(data), start, most, 0, 0, 0, 0, 0, 0)
    out += struct.pack('<6I', BUILD_VERSION, 24, PLATFORM_IOS, IOS_26, 0, 0)
    out += struct.pack('<6I', SYMTAB, 24, symoff, len(table), symoff + len(entries), len(strings))
    out += struct.pack('<20I', DYSYMTAB, 80, 0, 0, 0, len(table), len(table), *[0] * 13)
    out = out.ljust(start, b'\0') + data
    with open(path, 'wb') as stream:
        stream.write(out.ljust(symoff, b'\0') + entries + strings)


def images(rows):
    """The symbols of [(board row, bytes, digest)] ([[group.NAME.firmware]] in the board's modules.toml): each image, its size, and its
    digest where the driver reads one."""
    for row, data, digest in rows:
        name = '_' + row['symbol']
        yield name, row.get('align', 3), data
        yield name + '_size', 3, struct.pack('<Q', len(data))
        if row.get('digest'):
            yield name + '_sha', 0, digest.encode() + b'\0'
