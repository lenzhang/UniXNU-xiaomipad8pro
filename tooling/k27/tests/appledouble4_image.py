# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""In-memory FS1 fixture for synthetic inputs only. No filesystem or device I/O.

Exercise directory entries and streams, not boot sectors, allocation or drivers.
FAT uses short entries and VFAT long names for ._ files. exFAT uses entry
sets with a stream and UTF-16 name. Each stream owns one contiguous cluster.
The APFS comparison serializes native attributes alongside the data in a
binary plist, without emulating APFS structures. None of these are mountable.
"""
import errno
from hashlib import sha256
import plistlib
from struct import pack, unpack_from

FINDER = 'com.apple.FinderInfo'
FORK = 'com.apple.ResourceFork'
TAG = 'com.apple.metadata:_kMDItemUserTags'
CUSTOM = 'org.example.fs1'
BLOCK = 4096


def samples():
    for i in range(10):
        data = bytes([i]) + bytes(range(256)) * i
        tags = plistlib.dumps([f'FS1-{i}\n6'], fmt=plistlib.FMT_BINARY)
        yield f'FS{i:02}.BIN', (data, {
            FORK: b'fork\0' + bytes([i, 255]) * (17 + i),
            FINDER: b'BIN ' + f'T{i:03}'.encode() + bytes(24),
            CUSTOM: bytes([0, 128, i, 255]), TAG: tags,
        })


def fingerprint(record):
    data, attrs = record
    return tuple(sha256(b).hexdigest() if b is not None else None
                 for b in (data, *(attrs.get(k) for k in (FORK, FINDER, CUSTOM, TAG))))


def sidecar(attrs):
    """AppleDouble v2. The FinderInfo entry also contains the aligned ATTR table."""
    entries = [(k.encode() + b'\0', v) for k, v in attrs.items() if k not in (FINDER, FORK)]
    # 26 byte header, two 12 byte descriptors, 32 byte FinderInfo, two pad bytes.
    table = bytearray()
    values = bytearray()
    start = 84 + 36 + sum((11 + len(k) + 3) & ~3 for k, _ in entries)
    for key, value in entries:
        table += pack('>IIHB', start + len(values), len(value), 0, len(key)) + key
        table += bytes(-len(table) % 4)
        values += value
    end = start + len(values)
    fork = attrs[FORK]
    return (pack('>II16sH', 0x51607, 0x20000, b'Mac OS X        ', 2) +
            pack('>6I', 9, 50, end - 50, 2, end, len(fork)) + attrs[FINDER] + bytes(2) +
            pack('>5I12xHH', 0x41545452, 0, end, start, len(values), 0, len(entries)) +
            table + values + fork)


def read_sidecar(raw):
    magic, _, count = unpack_from('>II16xH', raw)
    if magic != 0x51607:
        raise ValueError('missing AppleDouble header')
    attrs = {}
    for i in range(count):
        kind, pos, size = unpack_from('>III', raw, 26 + i * 12)
        if pos + size > len(raw):
            raise ValueError('truncated AppleDouble entry')
        if kind == 2:
            attrs[FORK] = raw[pos:pos + size]
        if kind == 9:
            attrs[FINDER] = raw[pos:pos + 32]
            header = (pos + 35) & ~3
            if raw[header:header + 4] != b'ATTR':
                continue
            n, = unpack_from('>H', raw, header + 34)
            cursor = header + 36
            for _ in range(n):
                offset, length, width = unpack_from('>II2xB', raw, cursor)
                key = raw[cursor + 11:cursor + 10 + width].decode()
                attrs[key] = raw[offset:offset + length]
                cursor = (cursor + 11 + width + 3) & ~3
    return attrs


def checksum(data, bits):
    value = 0
    for byte in data:
        value = ((value >> 1) + ((value & 1) << (bits - 1)) + byte) % (1 << bits)
    return value


def directory_entry(fs, name, cluster, length):
    # Synthetic names fit a single long name entry on both formats.
    wide = name.encode('utf-16le')
    if fs == 'exFAT':
        stream = pack('<BBxBH2xQ4xIQ', 0xc0, 3, len(name), checksum(wide, 16),
                      length, cluster, length)
        record = pack('<BB2xH26x', 0x85, 2, 0x20) + stream + pack('<BB30s', 0xc1, 0, wide)
        return record[:2] + pack('<H', checksum(record[:2] + record[4:], 16)) + record[4:]

    prefix = b''
    if name.startswith('._'):
        short = f'SC{cluster:06}BIN'.encode()
        chars = (wide + bytes(2)).ljust(26, b'\xff')
        prefix = pack('<B10sBxB12s2x4s', 0x41, chars[:10], 0x0f, checksum(short, 8),
                      chars[10:22], chars[22:])
    else:
        base, ext = name.split('.')
        short = base.ljust(8).encode() + ext.encode()
    return prefix + pack('<11sB14xHI', short, 0x20, cluster, length)


def write_image(fs, records, enabled):
    """Model a data copy followed by a metadata request on an available volume."""
    if fs == 'APFS':
        return plistlib.dumps(records, fmt=plistlib.FMT_BINARY), {}
    directory = bytearray()
    payload = bytearray()
    errors = {}

    def add(name, data):
        if len(data) > BLOCK:
            raise ValueError('fixture needs another cluster')
        directory.extend(directory_entry(fs, name, 2 + len(payload) // BLOCK, len(data)))
        payload.extend(data.ljust(BLOCK, b'\0'))

    for name, (data, attrs) in records.items():
        add(name, data)
        if attrs:
            if enabled:
                add('._' + name, sidecar(attrs))
            else:
                errors[name] = errno.ENOTSUP
    if len(directory) > BLOCK:
        raise ValueError('fixture directory full')
    return bytes(directory.ljust(BLOCK, b'\0') + payload), errors


def reopen(fs, image):
    if fs == 'APFS':
        return plistlib.loads(image)
    streams = {}
    pos = 0
    while image[pos]:
        if fs == 'exFAT':
            width = image[pos + 35]
            cluster, length = unpack_from('<IQ', image, pos + 52)
            name = image[pos + 66:pos + 66 + 2 * width].decode('utf-16le')
            pos += 32 * (1 + image[pos + 1])
        else:
            entry = image[pos:pos + 32]
            if entry[11] == 0x0f:
                wide = entry[1:11] + entry[14:26] + entry[28:32]
                name = wide.decode('utf-16le').split('\0')[0]
                pos += 32
            else:
                name = (entry[:8].rstrip() + b'.' + entry[8:11]).decode()
            cluster, length = unpack_from('<HI', image, pos + 26)
            pos += 32
        offset = (cluster - 1) * BLOCK
        streams[name] = image[offset:offset + length]
    return {name: (data, read_sidecar(streams['._' + name]) if '._' + name in streams else {})
            for name, data in streams.items() if not name.startswith('._')}
