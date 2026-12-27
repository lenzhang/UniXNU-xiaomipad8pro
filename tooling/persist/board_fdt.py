# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos tools/boot-hook.py list_socs and
# boot/darwin/ErhaiMemoryFdt.c em_fdt_open/next. See NOTICE-full-chip-1227.md.
"""Compose the ABL tree from Piano's exact stock tuples. Never manufacture a revision."""
import hashlib
import json
import struct
from pathlib import Path

from board_profile import SOC_IDS, soc_pairs

PINS = Path(__file__).resolve().parents[2] / 'package/PianoA830/board/piano-gpu-inputs.json'
HEADER = struct.Struct('>10I')
PAIR = struct.Struct('>II')


def _root_msm(blob):
    """Return header and root value bounds. A child's identically named property is unrelated."""
    if len(blob) < HEADER.size:
        raise ValueError('short FDT header')
    header = list(HEADER.unpack_from(blob))
    magic, total, pos, strings, reserve, _, _, _, strings_len, size = header
    end = pos + size
    if (magic != 0xd00dfeed or total > len(blob) or pos < HEADER.size or pos % 4 or end > total
            or strings + strings_len > total or reserve > total or reserve % 8):
        raise ValueError('invalid FDT block bounds')
    depth = 0
    result = None
    while pos + 4 <= end:
        tag, = struct.unpack_from('>I', blob, pos)
        pos += 4
        if tag == 4:  # NOP
            continue
        if tag == 1:
            nul = blob.find(b'\0', pos, end)
            if nul < 0:
                raise ValueError('unterminated FDT node')
            pos = (nul + 4) & ~3
            depth += 1
        elif tag == 2 and depth:
            depth -= 1
        elif tag == 3 and depth and pos + 8 <= end:
            length, offset = struct.unpack_from('>II', blob, pos)
            pos += 8
            name = strings + offset
            nul = blob.find(b'\0', name, strings + strings_len)
            if nul < 0 or pos + length > end:
                raise ValueError('invalid FDT property bounds')
            if depth == 1 and blob[name:nul] == b'qcom,msm-id':
                result = pos, pos + length
            pos = (pos + length + 3) & ~3
        elif tag == 9 and not depth:
            return header, result
        else:
            raise ValueError('invalid FDT token or nesting')
    raise ValueError('truncated FDT structure')


def _pairs(blob, span):
    if span is None:
        return []
    start, end = span
    if (end - start) % PAIR.size:
        raise ValueError('incomplete qcom,msm-id pair')
    return list(PAIR.iter_unpack(blob[start:end]))


def stock_socs(blob):
    return _pairs(blob, _root_msm(blob)[1])


def list_socs(dtb, socs):
    """Keep the packaging tree's order. Only add complete Piano tuples from its stock description."""
    header, span = _root_msm(dtb)
    existing = _pairs(dtb, span)
    if not existing:
        raise ValueError('the device tree names no SoC (qcom,msm-id)')
    if not any(word & 0xffff in SOC_IDS for word, _ in existing):
        return dtb
    extra = b''.join(PAIR.pack(*p) for p in soc_pairs(socs) if p[0] & 0xffff in SOC_IDS and tuple(p) not in existing)
    if not extra:
        return dtb
    start, end = span
    out = bytearray(dtb[:end] + extra + dtb[end:])
    header[1] += len(extra)
    header[9] += len(extra)
    for index in (3, 4):  # strings / reserve map, wherever they are relative to the structure
        if header[index] >= end:
            header[index] += len(extra)
    HEADER.pack_into(out, 0, *header)
    struct.pack_into('>I', out, start - 8, end - start + len(extra))
    return bytes(out)


def boot_tree(path):
    """Use the recorded pairs, or extract them from the same pinned local live DT before its first recording."""
    data = path.read_bytes()
    if not PINS.is_file():
        return data
    pins = json.loads(PINS.read_text())
    rows = pins.get('boot_socs')
    if rows is None:
        live = path.with_name('piano-live.dtb')
        if live.is_file():
            blob = live.read_bytes()
            if hashlib.sha256(blob).hexdigest() == pins['live_dtb']['sha256']:
                rows = stock_socs(blob)
    return list_socs(data, rows) if rows else data


def prepare(path, work):
    """The appended tree and the v2 section must use the very same file."""
    copy = work / 'piano-abl.dtb'
    copy.write_bytes(boot_tree(path))
    return copy
