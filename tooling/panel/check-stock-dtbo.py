#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The on-command tables of data/panel against a stock Xiaomi dtbo image: every write and every wait, in order, of both modules at 90,
120 and 144 Hz. It also lists the properties in which the stock tree tells the two modules apart. The image is only read; it is vendor
data and stays out of the repository.

Usage:
    check-stock-dtbo.py DTBO.img [data/panel]
"""
import hashlib
import importlib.util
import sys
from pathlib import Path
from struct import unpack_from

HERE = Path(__file__).resolve().parent
NODE = 'qcom,mdss_dsi_p81_{}_dualdsi_dsc_vid'
MODULES = {'nt36532-csot-on-command.tbl': '42_02_0a', 'nt36532-on-command.tbl': '35_02_0b'}
RATES = {90: (0x00, 0x80), 120: (0x91, 0x40), 144: (0x00, 0x00)}   # B2, B3


def require(condition, why):
    if not condition:
        raise ValueError(why)


def properties(blob):
    """(path, name, value) of every property in an Android DT table (uncompressed entries)."""
    magic, size, header, stride, count, table = unpack_from('>6I', blob)
    require(magic == 0xd7b7ab1e and header >= 32 and stride >= 32, 'not an Android DT table')
    require(table + stride * count <= size <= len(blob), 'invalid DT entries')
    for index in range(count):
        length, off = unpack_from('>II', blob, table + index * stride)
        require(off + length <= size, 'entry out of bounds')
        data = blob[off:off + length]
        magic, total, pos, names = unpack_from('>4I', data)
        require(magic == 0xd00dfeed and total <= len(data), 'an entry is not a flattened tree')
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
                length, name = unpack_from('>II', data, pos)
                pos += 8
                require(pos + length <= total, 'property out of bounds')
                start = names + name
                yield path, data[start:data.index(0, start, total)].decode(), data[pos:pos + length]
                pos = (pos + length + 3) & ~3
            elif token == 9:
                break
            else:
                require(token == 4, 'unknown token')


def records(raw):
    """A Qualcomm command set (type, last, channel, flags, wait in ms, 16-bit length, payload) as the tables write it."""
    out = []
    while raw:
        require(len(raw) >= 7, 'short packet header')
        wait, length = unpack_from('>BH', raw, 4)
        require(0 < length <= len(raw) - 7, 'short packet')
        out.append(('w', list(raw[7:7 + length])))
        if wait:
            out.append(('d', wait))
        raw = raw[7 + length:]
    return out


def main(argv):
    if len(argv) not in (1, 2):
        sys.exit(__doc__)
    image = Path(argv[0]).read_bytes()
    tables = Path(argv[1]) if len(argv) == 2 else HERE.parents[1] / 'data/panel'
    spec = importlib.util.spec_from_file_location('panel_tables', HERE / 'panel-tables.py')
    panel_tables = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(panel_tables)
    print('dtbo', hashlib.sha256(image).hexdigest())
    stock = {ident: {} for ident in MODULES.values()}
    for path, name, value in properties(image):
        if path and path[0] in ('__fixups__', '__local_fixups__', '__symbols__') or len(path) > 1 and path[1] == '__local_fixups__':
            continue
        for ident, found in stock.items():
            if NODE.format(ident) in path and name != 'phandle':
                key = '/'.join(path[path.index(NODE.format(ident)) + 1:] + [name])
                require(found.get(key, value) == value, f'{ident}: two values of {key}')
                found[key] = value
    for table, ident in MODULES.items():
        ours = panel_tables.load_panel(tables, table)['records']
        for hz, (b2, b3) in RATES.items():
            key = f'qcom,mdss-dsi-display-timings/timing@{hz}/qcom,mdss-dsi-on-command'
            require(key in stock[ident], f'{ident}: the image has no on-command at {hz} Hz')
            # The table holds the 120 Hz bytes; the driver puts the live rate's into the last B2 and B3 (DpuPanel.h sendOnCommand).
            want = [(kind, list(value) if kind == 'w' else value) for kind, value in ours]
            for kind, value in want[-5:-3]:
                value[1] = {0xb2: b2, 0xb3: b3}[value[0]]
            got = records(stock[ident][key])
            for n, pair in enumerate(zip(got, want)):
                require(pair[0] == pair[1], f'{ident} at {hz} Hz, record {n}: stock {pair[0]}, table {pair[1]}')
            require(len(got) == len(want), f'{ident} at {hz} Hz: stock has {len(got)} records, the table {len(want)}')
            print(f'{ident} {hz} Hz: {sum(k == "w" for k, _ in got)} writes and waits {[v for k, v in got if k == "d"]} ms equal')
    csot, boe = stock['42_02_0a'], stock['35_02_0b']
    print(f'{len(csot.keys() | boe.keys())} properties; the modules differ in:')
    for key in sorted(k for k in csot.keys() | boe.keys() if csot.get(k) != boe.get(k)):
        print('  ' + key)


if __name__ == '__main__':
    try:
        main(sys.argv[1:])
    except ValueError as error:
        sys.exit(f'check-stock-dtbo: {error}')
