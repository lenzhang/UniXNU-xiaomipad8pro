# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Independent test model for the SEC map and both published ADT partitions."""
from pathlib import Path
import re
import struct

PAGE = 4096
ROOT = Path(__file__).resolve().parents[2]


def merge(intervals):
    out = []
    for start, end in sorted(intervals):
        if start >= end:
            continue
        if out and start <= out[-1][1]:
            out[-1][1] = max(end, out[-1][1])
        else:
            out.append([start, end])
    return out


def subtract(ranges, holes):
    result = []
    for a, b in merge(ranges):
        for c, d in merge(holes):
            if d <= a or c >= b:
                continue
            if a < c:
                result.append([a, c])
            a = max(a, d)
        if a < b:
            result.append([a, b])
    return result


def intersection(rows, start, end):
    return [[max(a,start),min(b,end)] for a,b in rows if a < end and start < b]


def recorded_holes():
    # Use recorded endpoints, independent of the C table. Include firmware
    # gaps and the FD-only retained portions from the Piano owner audit.
    text = (ROOT / 'docs/hyp-evidence/memory-map-running-dt.txt').read_text()
    rows = [(int(a,16), int(b,16)) for a,b in
            re.findall(r'^(0x\w+) (0x\w+) +[0-9.]+M +(?:RSV|HOLE) ', text, re.M)
            if int(a,16) < (1 << 32)]
    assert (0xb8200000, 0xbd980000) in rows
    return rows + [(0xa3400000, 0xa7000000), (0xa7600000, 0xa7602000), (0xa7605000, 0xa760d000),
                   (0xd7f00000, 0xd8000000), (0xfc400000, 0xfc800000), (0xff300000, 0xff800000)]


def physical_layout(banks, hlos, reserved):
    retained = list(reserved)
    for rows in (banks, hlos, reserved):
        if any(type(a) is not int or type(b) is not int or not 0 <= a < b < 1 << 64 for a,b in rows):
            raise ValueError('A RAM interval has invalid endpoints')
    banks = sorted(banks)
    if any(b > c for (_,b),(c,_) in zip(banks,banks[1:])):
        raise ValueError('DDR banks overlap')
    # Keep the board minimum even when the live FDT omits or shortens a reservation.
    retained.extend(recorded_holes())
    hlos = merge(hlos)
    if not banks or not hlos or subtract(hlos, banks):
        raise ValueError('Missing or inconsistent DDR banks and ABL grants')
    held = merge([[a & -PAGE, (b+PAGE-1) & -PAGE] for a,b in retained])
    free = merge([[(a+PAGE-1) & -PAGE, b & -PAGE] for a,b in subtract(hlos, held)])
    low = [row for row in free if row[1] <= 1 << 32]
    high = [row for row in free if row[0] >= 1 << 32]
    if len(low)+len(high) != len(free) or not high:
        raise ValueError('Unexpected low/high DDR layout')
    span = [high[0][0], high[-1][1]]
    if len(banks) > 16 or len(low) > 128:
        raise ValueError("Map exceeds the XNU DDR or outside range capacity")
    if span[0] % (2 << 20):
        raise ValueError('The first high grant is not 2 MiB aligned')
    return dict(banks=banks, granted=hlos, reserved=subtract(hlos, free), main=high,
                excluded=subtract([span], high), outside=low)
