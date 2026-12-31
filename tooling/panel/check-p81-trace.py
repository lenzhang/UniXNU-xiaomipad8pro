#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare the cold-path host model's DCS payloads with a local, stock Xiaomi DTBO.
The two boards and all three modes must be present. No device or network access.
"""
import argparse
import hashlib
from pathlib import Path
from struct import unpack_from


def require(condition, why):
    if not condition:
        raise ValueError(why)


def properties(blob):
    """Iterate FDT properties in an Android DT table (uncompressed entries)."""
    magic, size, header, stride, count, table = unpack_from('>6I', blob)
    require(magic == 0xd7b7ab1e and header >= 32 and stride >= 32, 'bad Android DT table')
    require(table + stride * count <= size <= len(blob), 'invalid DT entries')
    for index in range(count):
        length, off = unpack_from('>II', blob, table + index * stride)
        require(off + length <= size, 'entry out of bounds')
        data = blob[off:off + length]
        magic, total, pos, names = unpack_from('>4I', data)
        require(magic == 0xd00dfeed and total <= len(data), 'expected FDT')
        path = []
        while pos < total:
            token, = unpack_from('>I', data, pos)
            pos += 4
            if token == 1:
                end = data.index(0, pos, total)
                path.append(data[pos:end].decode())
                pos = (end + 4) & ~3
            elif token == 2:
                path.pop()
            elif token == 3:
                size_prop, rel = unpack_from('>II', data, pos)
                pos += 8
                start = names + rel
                key = data[start:data.index(0, start, total)].decode()
                require(pos + size_prop <= total, 'property out of bounds')
                yield path, key, data[pos:pos + size_prop]
                pos = (pos + size_prop + 3) & ~3
            elif token == 9:
                break
            else:
                require(token == 4, 'unknown FDT token')


def packets(raw):
    result = []
    while raw:
        require(len(raw) >= 7, 'short DSI header')
        n, = unpack_from('>H', raw, 5)
        require(0 < n <= len(raw) - 7, 'short DSI payload')
        result.append(raw[7:7+n])
        raw = raw[7+n:]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dtbo', type=Path)
    parser.add_argument('trace', type=Path)
    args = parser.parse_args()
    data = args.dtbo.read_bytes()
    print('DTBO SHA256', hashlib.sha256(data).hexdigest())
    trace = {}
    for line in args.trace.read_text().splitlines():
        if line.startswith('DCS '):
            _, name, hz, link, payload = line.split()
            trace.setdefault((name, int(hz), int(link)), []).append(bytes.fromhex(payload))
    panels = {'CSOT': '42_02_0a', 'BOE': '35_02_0b'}
    firmware = {}
    for path, key, value in properties(data):
        if key != 'qcom,mdss-dsi-on-command' or '__local_fixups__' in path:
            continue
        for name, ident in panels.items():
            if 'qcom,mdss_dsi_p81_' + ident + '_dualdsi_dsc_vid' in path:
                mode = (name, int(path[-1].split('@')[1]))
                require(mode not in firmware, f'ambiguous panel {mode}')
                firmware[mode] = packets(value)
    count = 0
    for name in panels:
        for hz in (90, 120, 144):
            expected = firmware[name, hz]
            for link in (0, 1):
                got = trace[name, hz, link]
                require(got == expected, f'payload mismatch on {name} {hz} Hz link {link}')
                count += len(got)
            print(f'{name} {hz} Hz: {len(expected)} DCS payloads per link, DSI0 + DSI1 PASS')
    print(f'{count} ordered DCS payloads match. Packet framing, PPS and hardware timing excluded.')


if __name__ == '__main__':
    main()
