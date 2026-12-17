#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Inspect compiled Apple Neural Engine (.hwx) program containers.

    ane-program.py dump FILE [--json]

Parses the modified 64-bit Mach-O container emitted by ANECompiler (magic
0xbeefface, cputype 0x80) for H14-H18 targets (cpusubtype 5, 6, 7, 9, 10):
segments/sections, procedure and tensor I/O load commands, STABS symbol
metadata, Task Descriptor register streams (Dense/Sparse), and packed weight
layout summaries. Unknown container or runtime versions are refused explicitly
rather than guessed.
"""

from __future__ import annotations

import argparse
import json
import re
import struct
import sys
from pathlib import Path
from typing import Any

HWX_MAGIC = 0xBEEFFACE
HWX_CPUTYPE_ANE = 0x00000080
HWX_FILETYPE_EXECUTE = 2

LC_SYMTAB = 0x00000002
LC_THREAD = 0x00000004
LC_IDENT = 0x00000008
LC_SEGMENT_64 = 0x00000019
LC_NOTE = 0x00000031
LC_ANE_IO_BINDING = 0x00000040

# Supported ANE cpusubtype -> (generation name, ISA version, td_header_words, has_split_kern)
SUPPORTED_SUBTYPES: dict[int, tuple[str, int, int, bool]] = {
    5: ("H14", 11, 8, False),
    6: ("H15", 8, 8, False),
    7: ("H16", 17, 9, True),
    9: ("H17", 19, 9, True),
    10: ("H18", 20, 9, True),
}

KNOWN_UNSUPPORTED_SUBTYPES: dict[int, str] = {
    1: "H11 (legacy fixed-struct format)",
    3: "H12 (legacy fixed-struct format)",
    4: "H13 (legacy 26-bit byte-address stream without 16-byte section header)",
    11: "H19/H18g (__RUNTIME segment container format)",
}

SUPPORTED_RT_VERSIONS = {(1, 1)}
SUPPORTED_TENSOR_DESC_VERSION = 3
SUPPORTED_TEXT_HEADER_SIG = 0x00000001

# STABS / LC_THREAD flavor-3 dtype IDs (from LC_SYMTAB N_LSYM type table)
STABS_DTYPE_NAMES: dict[int, str] = {
    1: "void",
    2: "int8",
    3: "uint8",
    4: "int16",
    5: "float16",
    6: "float32",
    7: "raw10",
    8: "lut",
    9: "uint4",
    10: "uint6",
    11: "uint1",
    12: "uint2",
    13: "packed10",
    14: "y10",
    15: "uint16",
    16: "e4m3",
    17: "int32",
    18: "uint32",
    19: "int64",
    20: "uint64",
    21: "raw12",
    22: "y12",
    23: "int4",
}

CH_FMT_H16: dict[int, str] = {
    0: "uint8",
    1: "int8",
    2: "float16",
    3: "e4m3",
    4: "int4",
    5: "e2m1",
}

CH_FMT_H14: dict[int, str] = {
    0: "int8",
    1: "uint8",
    2: "float16",
}

NE_OP_NAMES: dict[int, str] = {
    0: "conv",
    1: "ew_sqr",
    2: "ew_mul",
    3: "pool",
    4: "bypass",
    5: "rcas",
}

NE_NL_NAMES: dict[int, str] = {
    0: "none",
    1: "relu",
    2: "clamp",
    3: "abs",
}

PE_POOL_NAMES: dict[int, str] = {
    0: "none",
    1: "avg_pool",
    2: "max_pool",
    3: "min_pool",
}

PE_OP_NAMES: dict[int, str] = {
    0: "add",
    1: "mul",
    2: "max",
    3: "min",
    4: "sum_sq",
}

DMA_MEM_FMT_NAMES: dict[int, str] = {
    0: "int8/uint8",
    2: "float16",
    3: "float32",
}

RELOC_TAG_NAMES: dict[int, str] = {
    0x110: "dma_cfg",
    0x114: "io_out_base",
    0x118: "io_in_base",
    0x11C: "kern_base",
}

STABS_TENSOR_RE = re.compile(
    r"^(?P<name>[^:]+):t\d+="
    r"ar1;0;(?P<n>\d+);\d+=s(?P<sn>\d+)n:"
    r"ar1;0;(?P<c>\d+);\d+=s(?P<sc>\d+)c:"
    r"ar1;0;(?P<h>\d+);\d+=s(?P<sh>\d+)h:"
    r"ar1;0;(?P<w>\d+);\d+=s(?P<sw>\d+)w:"
    r"(?P<tid>\d+)$"
)


class AneProgramError(ValueError):
    """Raised when an input file is invalid or uses an unsupported format version."""


def _cstr(buf: bytes, offset: int = 0) -> str:
    if offset < 0 or offset >= len(buf):
        raise AneProgramError(f"String offset 0x{offset:x} out of bounds (len=0x{len(buf):x})")
    end = buf.find(b"\x00", offset)
    raw = buf[offset:] if end == -1 else buf[offset:end]
    return raw.decode("utf-8", errors="replace")


def _fixed_cstr(raw: bytes) -> str:
    return raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")


def _u32_to_f32(val: int) -> float:
    return struct.unpack("<f", struct.pack("<I", val & 0xFFFFFFFF))[0]


def _u16_to_f16(val: int) -> float:
    return struct.unpack("<e", struct.pack("<H", val & 0xFFFF))[0]


def _prot_str(prot: int) -> str:
    return (
        ("r" if prot & 1 else "-")
        + ("w" if prot & 2 else "-")
        + ("x" if prot & 4 else "-")
    )


def _block_bases(subtype: int) -> dict[str, int]:
    if subtype == 5:  # H14
        return {
            "common": 0x0000,
            "l2": 0x0500,
            "pe": 0x0900,
            "ne": 0x0D00,
            "dma_src": 0x1100,
            "dma_dst": 0x1500,
            "kern_dma": 0x1900,
        }
    # H15, H16, H17, H18 all share the 0x4100..0x5900 peripheral register map
    return {
        "common": 0x0000,
        "l2": 0x4100,
        "pe": 0x4500,
        "ne": 0x4900,
        "dma_src": 0x4D00,
        "dma_dst": 0x5100,
        "kern_dma": 0x5500,
        "cache_dma": 0x5900,
    }


def _parse_lc_ident(raw: bytes) -> dict[str, Any]:
    text = raw[8:].rstrip(b"\x00").decode("utf-8", errors="replace")
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    compiler_version = None
    target_arch = None
    coreml_info: dict[str, str] = {}
    for ln in lines:
        if ln.startswith("zin_ane_compiler "):
            compiler_version = ln.split(" ", 1)[1].strip()
        elif ln.startswith("-t "):
            target_arch = ln.split(" ", 1)[1].strip()
        elif ":" in ln and ln.startswith(("coremltools-", "coremlc-")):
            k, v = ln.split(":", 1)
            coreml_info[k.strip()] = v.strip()
    return {
        "compiler_version": compiler_version,
        "target_arch": target_arch,
        "coreml_info": coreml_info,
        "line_count": len(lines),
    }


def _parse_lc_note(raw: bytes) -> dict[str, Any]:
    if len(raw) < 40:
        raise AneProgramError(f"Truncated LC_NOTE command (size={len(raw)})")
    owner_raw, offset, size = struct.unpack_from("<16sQQ", raw, 8)
    owner = _fixed_cstr(owner_raw)
    if offset + size > len(raw):
        raise AneProgramError(
            f"LC_NOTE {owner!r} inline payload [0x{offset:x}:0x{offset + size:x}] "
            f"exceeds command size 0x{len(raw):x}"
        )
    payload = raw[offset : offset + size]
    info: dict[str, Any] = {
        "owner": owner,
        "offset": offset,
        "size": size,
    }
    if owner == "rt.version":
        if size != 4:
            raise AneProgramError(
                f"Unsupported LC_NOTE 'rt.version' payload size {size} (expected 4)"
            )
        minor, major = struct.unpack("<HH", payload)
        if (major, minor) not in SUPPORTED_RT_VERSIONS:
            raise AneProgramError(
                f"Unsupported ANE rt.version {major}.{minor} "
                f"(supported: {', '.join(f'{a}.{b}' for a, b in sorted(SUPPORTED_RT_VERSIONS))})"
            )
        info["major"] = major
        info["minor"] = minor
        info["version"] = f"{major}.{minor}"
    elif owner == "src model info":
        text = payload.rstrip(b"\x00").decode("utf-8", errors="replace").strip()
        parsed: dict[str, str] = {}
        for ln in text.splitlines():
            if ":" in ln:
                k, v = ln.split(":", 1)
                parsed[k.strip()] = v.strip()
        info["metadata"] = parsed
    else:
        info["raw_hex"] = payload.hex()
    return info


def _parse_lc_thread_proc(raw: bytes, subtype: int) -> dict[str, Any]:
    flavor, count = struct.unpack_from("<II", raw, 8)
    body_end = 16 + count * 4
    if body_end > len(raw):
        raise AneProgramError(
            f"LC_THREAD flavor {flavor} body end 0x{body_end:x} exceeds cmdsize 0x{len(raw):x}"
        )
    # H16-H18 procedure command is 0x8a0 (count=0x222); H14-H15 is 0x890 (count=0x21e)
    if body_end < 0x888:
        raise AneProgramError(
            f"Unsupported LC_THREAD procedure command size 0x{len(raw):x} (count=0x{count:x})"
        )
    text_vm = struct.unpack_from("<Q", raw, 0x10)[0]
    const_vm = struct.unpack_from("<Q", raw, 0x20)[0]
    io_out_vm = struct.unpack_from("<Q", raw, 0x60)[0]
    io_in_vm = struct.unpack_from("<Q", raw, 0x70)[0]
    kern_vm = struct.unpack_from("<Q", raw, 0x80)[0] if subtype >= 7 else 0
    entry_vm = struct.unpack_from("<Q", raw, 0x810)[0]
    td_start_word = struct.unpack_from("<I", raw, 0x820)[0]
    text_word_count = struct.unpack_from("<I", raw, 0x824)[0]
    td_count = struct.unpack_from("<I", raw, 0x830)[0]
    name_off = struct.unpack_from("<I", raw, 0x848)[0]
    name = _cstr(raw, name_off) if 0 < name_off < len(raw) else ""

    proc: dict[str, Any] = {
        "name": name,
        "flavor": flavor,
        "vm_bindings": {
            "text": text_vm,
            "const": const_vm,
            "io_out": io_out_vm,
            "io_in": io_in_vm,
            "kern": kern_vm,
        },
        "entry_vmaddr": entry_vm,
        "td_start_word": td_start_word,
        "text_word_count": text_word_count,
        "td_count": td_count,
    }
    if body_end >= 0x894:
        max_lat = _u32_to_f32(struct.unpack_from("<I", raw, 0x880)[0])
        max_cyc = struct.unpack_from("<I", raw, 0x890)[0]
        proc["max_td_latency"] = max_lat
        proc["max_exe_cycles"] = max_cyc
    return proc


def _parse_lc_thread_tensor(raw: bytes) -> dict[str, Any]:
    flavor, count = struct.unpack_from("<II", raw, 8)
    body_end = 16 + count * 4
    if body_end > len(raw) or body_end < 0x88:
        raise AneProgramError(
            f"Truncated LC_THREAD tensor descriptor (flavor={flavor}, cmdsize=0x{len(raw):x})"
        )
    version, direction, proc_off, _, ext_off, dtype_id = struct.unpack_from("<6I", raw, 0x10)
    if version != SUPPORTED_TENSOR_DESC_VERSION:
        raise AneProgramError(
            f"Unsupported LC_THREAD tensor descriptor version {version} "
            f"(supported: {SUPPORTED_TENSOR_DESC_VERSION})"
        )
    if direction == 1:
        dir_name = "input"
    elif direction == 2:
        dir_name = "output"
    else:
        raise AneProgramError(f"Unsupported tensor direction code {direction} (expected 1 or 2)")

    dims = list(struct.unpack_from("<5I", raw, 0x28))
    strides = list(struct.unpack_from("<4Q", raw, 0x50))
    total_bytes = struct.unpack_from("<Q", raw, 0x70)[0]
    plane_count, bind_off = struct.unpack_from("<II", raw, 0x78)
    alloc_bytes = struct.unpack_from("<Q", raw, 0x80)[0]

    proc_name = _cstr(raw, proc_off)
    ext_name = _cstr(raw, ext_off)
    bind_name = _cstr(raw, bind_off)
    dtype_name = STABS_DTYPE_NAMES.get(dtype_id)
    if dtype_name is None:
        raise AneProgramError(f"Unknown tensor dtype ID {dtype_id} in LC_THREAD descriptor")

    return {
        "procedure": proc_name,
        "direction": dir_name,
        "name": ext_name,
        "bind_name": bind_name,
        "dtype": dtype_name,
        "dtype_id": dtype_id,
        "dims": dims,  # [N, C, H, W, D]
        "strides": strides,  # [stride_N, stride_C, stride_H, stride_W]
        "total_bytes": total_bytes,
        "alloc_bytes": alloc_bytes,
        "plane_count": plane_count,
    }


def _parse_symtab(data: bytes, raw: bytes) -> dict[str, Any]:
    if len(raw) < 24:
        raise AneProgramError(f"Truncated LC_SYMTAB command (size={len(raw)})")
    symoff, nsyms, stroff, strsize = struct.unpack_from("<4I", raw, 8)
    if symoff + nsyms * 16 > len(data) or stroff + strsize > len(data):
        raise AneProgramError(
            f"LC_SYMTAB tables out of bounds (symoff=0x{symoff:x}, nsyms={nsyms}, "
            f"stroff=0x{stroff:x}, strsize=0x{strsize:x})"
        )
    strtab = data[stroff : stroff + strsize]
    section_syms: list[dict[str, Any]] = []
    kernel_slices: list[dict[str, Any]] = []
    stabs_types: dict[int, str] = {}
    stabs_tensors: list[dict[str, Any]] = []

    for idx in range(nsyms):
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from(
            "<IBBHQ", data, symoff + idx * 16
        )
        name = _cstr(strtab, n_strx) if n_strx < len(strtab) else ""
        if n_type == 0x0F:
            entry = {
                "name": name,
                "section_index": n_sect,
                "desc": n_desc,
                "vmaddr": n_value,
            }
            section_syms.append(entry)
            if "_ne_" in name:
                kernel_slices.append(entry)
        elif n_type == 0x80 and ":t" in name:
            tname, _, rest = name.partition(":t")
            tid_str = rest.split("=", 1)[0]
            if tid_str.isdigit():
                stabs_types[int(tid_str)] = tname
        elif n_type == 0x20:
            m = STABS_TENSOR_RE.match(name)
            if m:
                tid = int(m.group("tid"))
                stabs_tensors.append(
                    {
                        "name": m.group("name"),
                        "dims": [int(m.group("n")), int(m.group("c")), int(m.group("h")), int(m.group("w"))],
                        "strides": [int(m.group("sn")), int(m.group("sc")), int(m.group("sh")), int(m.group("sw"))],
                        "dtype": stabs_types.get(tid, STABS_DTYPE_NAMES.get(tid, f"type_{tid}")),
                    }
                )

    return {
        "nsyms": nsyms,
        "section_symbols": section_syms,
        "kernel_slices": kernel_slices,
        "stabs_types": stabs_types,
        "stabs_tensors": stabs_tensors,
    }


def _decode_task_registers(
    blob: bytes, subtype: int, td_hdr_words: int
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    if len(blob) < 16:
        raise AneProgramError(f"__TEXT.__text section too short ({len(blob)} bytes)")
    sig, r1, r2, r3 = struct.unpack_from("<4I", blob, 0)
    if sig != SUPPORTED_TEXT_HEADER_SIG:
        raise AneProgramError(
            f"Unsupported __TEXT.__text header signature 0x{sig:08x} "
            f"(expected 0x{SUPPORTED_TEXT_HEADER_SIG:08x})"
        )
    sec_header = {"signature": sig, "reserved": [r1, r2, r3]}

    bases = _block_bases(subtype)
    running: dict[int, int] = {}
    tasks: list[dict[str, Any]] = []
    off = 0x10

    while off + td_hdr_words * 4 <= len(blob):
        w0 = struct.unpack_from("<I", blob, off)[0]
        tid = w0 & 0xFFFF
        task_size = (w0 >> 16) & 0x7FF
        if task_size == 0:
            off += 16
            continue
        size_bytes = task_size * 4
        if task_size < td_hdr_words or off + size_bytes > len(blob):
            raise AneProgramError(
                f"Task Descriptor at __text+0x{off:x} has invalid size {task_size} words "
                f"(section len=0x{len(blob):x})"
            )
        words = struct.unpack_from(f"<{task_size}I", blob, off)
        hdr = words[:td_hdr_words]
        exe_cycles = hdr[1] & 0xFFFF
        ctrl_flags = hdr[8] if td_hdr_words >= 9 else hdr[7]

        reloc_tags: dict[str, list[str]] = {}
        task_written: set[int] = set()
        i = td_hdr_words
        while i < task_size:
            ihdr = words[i]
            i += 1
            hw_byte = (ihdr & 0x7FFF) * 4
            if ((ihdr >> 31) & 1) == 0:
                cnt = (ihdr >> 15) & 0x3F
                tag = (ihdr >> 21) & 0x3FF
                if i + cnt + 1 > task_size:
                    raise AneProgramError(
                        f"Truncated dense register packet at __text+0x{off:x} "
                        f"(needs {cnt + 1} words, only {task_size - i} remain)"
                    )
                for j in range(cnt + 1):
                    addr = hw_byte + j * 4
                    running[addr] = words[i]
                    task_written.add(addr)
                    if tag:
                        tname = RELOC_TAG_NAMES.get(tag, f"tag_0x{tag:x}")
                        reloc_tags.setdefault(tname, []).append(f"0x{addr:04x}")
                    i += 1
            else:
                mask = (ihdr >> 15) & 0xFFFF
                need = 1 + mask.bit_count()
                if i + need > task_size:
                    raise AneProgramError(
                        f"Truncated sparse register packet at __text+0x{off:x} "
                        f"(needs {need} words, only {task_size - i} remain)"
                    )
                running[hw_byte] = words[i]
                task_written.add(hw_byte)
                i += 1
                for bit in range(16):
                    if (mask >> bit) & 1:
                        addr = hw_byte + (bit + 1) * 4
                        running[addr] = words[i]
                        task_written.add(addr)
                        i += 1

        tasks.append(
            _summarize_task(
                index=len(tasks),
                offset=off,
                tid=tid,
                size_bytes=size_bytes,
                exe_cycles=exe_cycles,
                ctrl_flags=ctrl_flags,
                subtype=subtype,
                bases=bases,
                state=dict(running),
                written=task_written,
                reloc_tags=reloc_tags,
            )
        )
        off += (size_bytes + 15) & ~15

    return sec_header, tasks


def _summarize_task(
    *,
    index: int,
    offset: int,
    tid: int,
    size_bytes: int,
    exe_cycles: int,
    ctrl_flags: int,
    subtype: int,
    bases: dict[str, int],
    state: dict[int, int],
    written: set[int],
    reloc_tags: dict[str, list[str]],
) -> dict[str, Any]:
    ene = (ctrl_flags >> 16) & 0x7
    ne_active = ene != 0

    # Common dimensions & channel format
    if subtype >= 7:  # H16+ unpacked
        ch_cfg = state.get(0x0000)
        in_w = state.get(0x0004, 0) & 0x3FFF
        in_h = state.get(0x0008, 0) & 0x3FFF
        in_c = state.get(0x000C, 0) & 0x3FFF
        out_w = state.get(0x0014, 0) & 0x3FFF
        out_h = state.get(0x0018, 0) & 0x3FFF
        out_c = state.get(0x001C, 0) & 0x3FFF
        conv_cfg = state.get(0x0028)
        common_mac = state.get(0x003C, 0)
        ocg_log2 = state.get(0x0040, 0)
        task_type = (common_mac >> 4) & 0xF
        active_ne_pow = (common_mac >> 19) & 0x7
        wino1d = bool((common_mac >> 27) & 1)
        fmt_table = CH_FMT_H16
        default_fmt = "float16"
    else:  # H14/H15 packed InDim/OutDim
        in_dim = state.get(0x0000, 0)
        out_dim = state.get(0x0014, 0)
        in_w = in_dim & 0x7FFF
        in_h = (in_dim >> 16) & 0x7FFF
        in_c = state.get(0x000C, 0) & 0x3FFF
        out_w = out_dim & 0x7FFF
        out_h = (out_dim >> 16) & 0x7FFF
        out_c = state.get(0x0010, 0) & 0x3FFF
        ch_cfg = state.get(0x0008)
        conv_cfg = state.get(0x0020)
        ocg_log2 = state.get(0x001C, 0)
        common_mac = state.get(0x0038, 0)
        task_type = common_mac & 0xF
        active_ne_pow = (common_mac >> 19) & 0x7
        wino1d = False
        fmt_table = CH_FMT_H14 if subtype == 5 else CH_FMT_H16
        default_fmt = "float16"

    if ch_cfg is not None:
        in_fmt = fmt_table.get(ch_cfg & 0x3, f"fmt_{ch_cfg & 0x3}")
        out_fmt = fmt_table.get((ch_cfg >> 4) & 0x3, f"fmt_{(ch_cfg >> 4) & 0x3}")
    else:
        in_fmt = default_fmt
        out_fmt = default_fmt

    # DMA source/dest (only treat as active on this task if written in this task)
    dma_src_base = bases["dma_src"]
    dma_dst_base = bases["dma_dst"]
    src_enabled = (dma_src_base in written) and bool(state.get(dma_src_base, 0) & 1)
    dst_enabled = (dma_dst_base in written) and bool(state.get(dma_dst_base, 0) & 1)
    src_fmt_off = dma_src_base + (0x50 if subtype == 5 else 0x68)
    dst_fmt_off = dma_dst_base + (0x20 if subtype == 5 else 0x38)
    src_fmt_val = state.get(src_fmt_off, 0)
    dst_fmt_val = state.get(dst_fmt_off, 0)

    dma_info: dict[str, Any] = {
        "src_enabled": src_enabled,
        "dst_enabled": dst_enabled,
    }
    if src_enabled:
        dma_info["src_row_stride"] = state.get(dma_src_base + 0x18, 0)
        dma_info["src_plane_stride"] = state.get(dma_src_base + 0x1C, 0)
        dma_info["src_dram_dtype"] = DMA_MEM_FMT_NAMES.get(
            (src_fmt_val >> 12) & 0x3, f"memfmt_{(src_fmt_val >> 12) & 0x3}"
        )
    if dst_enabled:
        dma_info["dst_row_stride"] = state.get(dma_dst_base + 0x10, 0)
        dma_info["dst_plane_stride"] = state.get(dma_dst_base + 0x14, 0)
        dma_info["dst_dram_dtype"] = DMA_MEM_FMT_NAMES.get(
            (dst_fmt_val >> 12) & 0x3, f"memfmt_{(dst_fmt_val >> 12) & 0x3}"
        )
    if reloc_tags:
        dma_info["reloc_tags"] = reloc_tags

    # Neural Engine block
    ne_base = bases["ne"]
    kdma_base = bases["kern_dma"]
    pe_base = bases["pe"]

    conv_info: dict[str, Any] | None = None
    pe_info: dict[str, Any] | None = None
    kernel_slices: list[dict[str, int]] = []

    if ne_active:
        if conv_cfg is not None:
            kw = conv_cfg & 0x3F
            kh = (conv_cfg >> 6) & 0x3F
            sx = (conv_cfg >> 13) & 0x3
            sy = (conv_cfg >> 15) & 0x3
            px = (conv_cfg >> 17) & 0x1F
            py = (conv_cfg >> 22) & 0x1F
        else:
            kw = kh = sx = sy = 1
            px = py = 0

        kcfg = state.get(ne_base + 0x00)
        if kcfg is not None:
            kfmt_id = kcfg & 0x3
            weight_dtype = fmt_table.get(kfmt_id, f"kfmt_{kfmt_id}")
            sparse_weights = bool((kcfg >> 8) & 1)
            detect_zeros = bool((kcfg >> 28) & 1)
        else:
            weight_dtype = default_fmt
            sparse_weights = False
            detect_zeros = False

        ne_mac = state.get(ne_base + 0x04, 0)
        ne_op = NE_OP_NAMES.get(ne_mac & 0x7, f"op_{ne_mac & 0x7}")
        bias_en = bool((ne_mac >> 4) & 1)
        post_en = bool((ne_mac >> 14) & 1)
        nl_mode = NE_NL_NAMES.get((ne_mac >> 16) & 0x3, f"nl_{(ne_mac >> 16) & 0x3}")
        double_int8 = bool((ne_mac >> 26) & 1)
        post_scale_raw = state.get(ne_base + 0x10)
        post_scale = _u16_to_f16(post_scale_raw) if post_scale_raw is not None else None

        active_cores = (1 << active_ne_pow) if active_ne_pow else 0
        oc_tile = 1 << ocg_log2
        n_ocg = (
            out_c // (active_cores * oc_tile)
            if active_cores > 0 and oc_tile > 0 and out_c % (active_cores * oc_tile) == 0
            else None
        )

        # KernelDMA per-core slices
        cfg_off = kdma_base + (0x18 if subtype == 5 else 0x20)
        base_off = kdma_base + (0x58 if subtype == 5 else 0x60)
        size_off = kdma_base + (0x98 if subtype == 5 else 0xA0)
        for core in range(16):
            ccfg = state.get(cfg_off + core * 4, 0)
            csize = state.get(size_off + core * 4, 0)
            cbase = state.get(base_off + core * 4, 0)
            if (ccfg & 1) or csize:
                kernel_slices.append({"core": core, "offset": cbase, "size": csize})

        conv_info = {
            "ne_op": ne_op,
            "kernel": [kh, kw],
            "stride": [sy, sx],
            "pad": [py, px],
            "weight_dtype": weight_dtype,
            "bias_en": bias_en,
            "post_scale_en": post_en,
            "post_scale_scalar": post_scale,
            "activation": nl_mode,
            "sparse_weights": sparse_weights,
            "double_int8": double_int8,
            "wino1d": wino1d,
            "detect_zeros": detect_zeros,
            "active_cores": active_cores,
            "oc_tile_per_core": oc_tile,
            "ocg_count": n_ocg,
        }
    else:
        pe_scale_off = pe_base + 0x08
        pe_cfg_off = pe_base + 0x00
        if pe_scale_off in written or pe_cfg_off in written or task_type != 0:
            pe_cfg = state.get(pe_cfg_off, 0)
            pe_scale = (
                _u32_to_f32(state[pe_scale_off]) if pe_scale_off in written else None
            )
            pe_info = {
                "task_type": task_type,
                "pool": PE_POOL_NAMES.get(pe_cfg & 0x3, f"pool_{pe_cfg & 0x3}"),
                "op": PE_OP_NAMES.get((pe_cfg >> 2) & 0x7, f"pe_op_{(pe_cfg >> 2) & 0x7}"),
                "lut_en": bool((pe_cfg >> 5) & 1),
                "scale": pe_scale,
            }

    # Classify high-level op kind
    op_kind = _classify_op(
        ne_active=ne_active,
        conv_info=conv_info,
        pe_info=pe_info,
        in_w=in_w,
        in_h=in_h,
        out_w=out_w,
        out_h=out_h,
        in_fmt=in_fmt,
        out_fmt=out_fmt,
        src_enabled=src_enabled,
        dst_enabled=dst_enabled,
    )

    task_obj: dict[str, Any] = {
        "index": index,
        "tid": tid,
        "offset": offset,
        "size_bytes": size_bytes,
        "exe_cycles": exe_cycles,
        "ctrl_flags": ctrl_flags,
        "ene_active": ne_active,
        "op_kind": op_kind,
        "input_shape_whc": [in_w, in_h, in_c],
        "output_shape_whc": [out_w, out_h, out_c],
        "in_dtype": in_fmt,
        "out_dtype": out_fmt,
        "dma": dma_info,
    }
    if conv_info is not None:
        task_obj["ne"] = conv_info
        task_obj["kernel_slices"] = kernel_slices
    if pe_info is not None:
        task_obj["pe"] = pe_info
    return task_obj


def _classify_op(
    *,
    ne_active: bool,
    conv_info: dict[str, Any] | None,
    pe_info: dict[str, Any] | None,
    in_w: int,
    in_h: int,
    out_w: int,
    out_h: int,
    in_fmt: str,
    out_fmt: str,
    src_enabled: bool,
    dst_enabled: bool,
) -> str:
    if ne_active and conv_info is not None:
        base = conv_info["ne_op"]
        if base == "conv" and in_w == 1 and in_h == 1 and out_w == 1 and out_h == 1 and conv_info["kernel"] == [1, 1]:
            base = "linear"
        parts = [base]
        if conv_info["bias_en"]:
            parts.append("bias")
        if conv_info["activation"] != "none":
            parts.append(conv_info["activation"])
        return "+".join(parts)
    if in_fmt == "float16" and out_fmt == "int8":
        return "quantize"
    if in_fmt == "int8" and out_fmt == "float16":
        return "dequantize"
    if pe_info is not None and pe_info["pool"] != "none":
        return f"pe_{pe_info['pool']}"
    if src_enabled and not dst_enabled:
        return "dma_in"
    if dst_enabled and not src_enabled:
        return "dma_out"
    if pe_info is not None:
        return "pe_elementwise"
    return "noop"


def parse_hwx_bytes(data: bytes, source_name: str = "<memory>") -> dict[str, Any]:
    """Parse an ANE .hwx binary buffer into a structured summary dict."""
    if len(data) < 32:
        raise AneProgramError(
            f"{source_name}: file too small ({len(data)} bytes) for 32-byte Mach-O header"
        )

    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = (
        struct.unpack_from("<8I", data, 0)
    )
    if magic != HWX_MAGIC:
        raise AneProgramError(
            f"{source_name}: unsupported magic 0x{magic:08x} "
            f"(expected ANE .hwx magic 0x{HWX_MAGIC:08x})"
        )
    if cputype != HWX_CPUTYPE_ANE:
        raise AneProgramError(
            f"{source_name}: unsupported cputype 0x{cputype:08x} "
            f"(expected 0x{HWX_CPUTYPE_ANE:08x} for ANE)"
        )
    if cpusubtype not in SUPPORTED_SUBTYPES:
        known = KNOWN_UNSUPPORTED_SUBTYPES.get(cpusubtype, "unknown generation")
        supported_list = ", ".join(
            f"{k}={v[0]}" for k, v in sorted(SUPPORTED_SUBTYPES.items())
        )
        raise AneProgramError(
            f"{source_name}: unsupported ANE cpusubtype {cpusubtype} ({known}); "
            f"supported subtypes: {supported_list}"
        )
    if filetype != HWX_FILETYPE_EXECUTE:
        raise AneProgramError(
            f"{source_name}: unsupported Mach-O filetype {filetype} (expected {HWX_FILETYPE_EXECUTE})"
        )
    if 32 + sizeofcmds > len(data):
        raise AneProgramError(
            f"{source_name}: load command table [0x20:0x{32 + sizeofcmds:x}] "
            f"exceeds file size 0x{len(data):x}"
        )

    arch_name, isa_version, td_hdr_words, has_split_kern = SUPPORTED_SUBTYPES[cpusubtype]

    segments: list[dict[str, Any]] = []
    sections_by_key: dict[str, tuple[dict[str, Any], bytes]] = {}
    io_bindings: dict[str, int] = {}
    procedures: list[dict[str, Any]] = []
    tensors: list[dict[str, Any]] = []
    notes: list[dict[str, Any]] = []
    ident_info: dict[str, Any] | None = None
    symtab_info: dict[str, Any] | None = None
    unknown_cmds: list[dict[str, Any]] = []

    off = 32
    end_cmds = 32 + sizeofcmds
    for cmd_idx in range(ncmds):
        if off + 8 > end_cmds:
            raise AneProgramError(
                f"{source_name}: load command {cmd_idx} truncated at offset 0x{off:x}"
            )
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end_cmds:
            raise AneProgramError(
                f"{source_name}: load command {cmd_idx} (cmd=0x{cmd:x}) has invalid size 0x{cmdsize:x}"
            )
        raw = data[off : off + cmdsize]

        if cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                raise AneProgramError(f"{source_name}: truncated LC_SEGMENT_64 at 0x{off:x}")
            segname_raw, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, segflags = (
                struct.unpack_from("<16sQQQQIIII", raw, 8)
            )
            segname = _fixed_cstr(segname_raw)
            if filesize > 0 and fileoff + filesize > len(data):
                raise AneProgramError(
                    f"{source_name}: segment {segname!r} file range "
                    f"[0x{fileoff:x}:0x{fileoff + filesize:x}] exceeds file size 0x{len(data):x}"
                )
            if 72 + nsects * 80 > cmdsize:
                raise AneProgramError(
                    f"{source_name}: segment {segname!r} section headers exceed cmdsize"
                )
            seg_sects: list[dict[str, Any]] = []
            for s_idx in range(nsects):
                soff = 72 + s_idx * 80
                (
                    sectname_raw,
                    ssegname_raw,
                    saddr,
                    ssize,
                    sfoff,
                    salign,
                    sreloff,
                    snreloc,
                    sflags,
                    _r1,
                    _r2,
                    _r3,
                ) = struct.unpack_from("<16s16sQQIIIIIIII", raw, soff)
                sectname = _fixed_cstr(sectname_raw)
                ssegname = _fixed_cstr(ssegname_raw)
                if filesize > 0 and ssize > 0 and sfoff + ssize > len(data):
                    raise AneProgramError(
                        f"{source_name}: section {ssegname}.{sectname} exceeds file size"
                    )
                sect_dict = {
                    "segname": ssegname,
                    "sectname": sectname,
                    "addr": saddr,
                    "size": ssize,
                    "offset": sfoff,
                    "align_bytes": 1 << salign if salign < 32 else 0,
                    "align_log2": salign,
                    "flags": sflags,
                }
                seg_sects.append(sect_dict)
                sec_bytes = data[sfoff : sfoff + ssize] if (filesize > 0 and ssize > 0) else b""
                sections_by_key[f"{ssegname}.{sectname}"] = (sect_dict, sec_bytes)

            segments.append(
                {
                    "segname": segname,
                    "vmaddr": vmaddr,
                    "vmsize": vmsize,
                    "fileoff": fileoff,
                    "filesize": filesize,
                    "initprot": _prot_str(initprot),
                    "maxprot": _prot_str(maxprot),
                    "flags": segflags,
                    "sections": seg_sects,
                }
            )
        elif cmd == LC_ANE_IO_BINDING:
            if cmdsize < 24:
                raise AneProgramError(f"{source_name}: truncated CMD_0x40 at 0x{off:x}")
            name_off, _pad, vmaddr = struct.unpack_from("<IIQ", raw, 8)
            bname = _cstr(raw, name_off)
            io_bindings[bname] = vmaddr
        elif cmd == LC_THREAD:
            if cmdsize < 16:
                raise AneProgramError(f"{source_name}: truncated LC_THREAD at 0x{off:x}")
            flavor = struct.unpack_from("<I", raw, 8)[0]
            if flavor == 4:
                procedures.append(_parse_lc_thread_proc(raw, cpusubtype))
            elif flavor == 3:
                tensors.append(_parse_lc_thread_tensor(raw))
            else:
                raise AneProgramError(
                    f"{source_name}: unsupported LC_THREAD flavor {flavor} "
                    "(supported flavors: 3=tensor_io, 4=procedure)"
                )
        elif cmd == LC_IDENT:
            ident_info = _parse_lc_ident(raw)
        elif cmd == LC_NOTE:
            notes.append(_parse_lc_note(raw))
        elif cmd == LC_SYMTAB:
            symtab_info = _parse_symtab(data, raw)
        else:
            unknown_cmds.append({"cmd": cmd, "cmdsize": cmdsize})

        off += cmdsize

    # Attach CMD_0x40 VM addresses onto parsed tensors
    for t in tensors:
        if t["bind_name"] in io_bindings:
            t["vmaddr"] = io_bindings[t["bind_name"]]

    # Decode __TEXT.__text Task Descriptors
    if "__TEXT.__text" not in sections_by_key:
        raise AneProgramError(f"{source_name}: missing required __TEXT.__text section")
    text_meta, text_bytes = sections_by_key["__TEXT.__text"]
    text_header, ops = _decode_task_registers(text_bytes, cpusubtype, td_hdr_words)

    # Summarize weight sections
    weight_sections: list[dict[str, Any]] = []
    if has_split_kern:
        for key, (meta, _blob) in sections_by_key.items():
            if meta["segname"].startswith("__KERN_"):
                weight_sections.append(
                    {
                        "section": key,
                        "vmaddr": meta["addr"],
                        "offset": meta["offset"],
                        "size": meta["size"],
                        "align_bytes": meta["align_bytes"],
                    }
                )
    elif "__TEXT.__const" in sections_by_key:
        meta, _blob = sections_by_key["__TEXT.__const"]
        weight_sections.append(
            {
                "section": "__TEXT.__const",
                "vmaddr": meta["addr"],
                "offset": meta["offset"],
                "size": meta["size"],
                "align_bytes": meta["align_bytes"],
            }
        )

    weight_layouts: list[dict[str, Any]] = []
    for op in ops:
        ne = op.get("ne")
        if not ne:
            continue
        slices = op.get("kernel_slices", [])
        per_core_sizes = sorted({s["size"] for s in slices})
        prefix_kind = "none"
        if ne["bias_en"] and ne["post_scale_en"]:
            prefix_kind = "bias+post_scale"
        elif ne["bias_en"]:
            prefix_kind = "bias"
        elif ne["post_scale_en"]:
            prefix_kind = "post_scale"
        weight_layouts.append(
            {
                "task_index": op["index"],
                "op_kind": op["op_kind"],
                "encoding": "sparse" if ne["sparse_weights"] else "dense",
                "weight_dtype": ne["weight_dtype"],
                "prefix_kind": prefix_kind,
                "active_cores": ne["active_cores"],
                "oc_tile_per_core": ne["oc_tile_per_core"],
                "ocg_count": ne["ocg_count"],
                "slice_count": len(slices),
                "per_core_bytes": per_core_sizes,
                "total_slice_bytes": sum(s["size"] for s in slices),
                "wino1d": ne["wino1d"],
            }
        )

    rt_version = next((n["version"] for n in notes if n["owner"] == "rt.version"), None)
    src_model_info = next(
        (n["metadata"] for n in notes if n["owner"] == "src model info"), None
    )

    return {
        "file": source_name,
        "file_size": len(data),
        "header": {
            "magic": f"0x{magic:08x}",
            "cputype": cputype,
            "cpusubtype": cpusubtype,
            "arch": arch_name,
            "isa_version": isa_version,
            "filetype": filetype,
            "ncmds": ncmds,
            "sizeofcmds": sizeofcmds,
            "flags": f"0x{flags:08x}",
            "reserved": reserved,
            "rt_version": rt_version,
            "compiler_version": ident_info["compiler_version"] if ident_info else None,
            "target_flag": ident_info["target_arch"] if ident_info else None,
            "src_model_info": src_model_info,
        },
        "segments": segments,
        "procedures": procedures,
        "tensors": tensors,
        "ops": ops,
        "weights": {
            "total_bytes": sum(w["size"] for w in weight_sections),
            "sections": weight_sections,
            "kernel_symbols": len(symtab_info["kernel_slices"]) if symtab_info else 0,
            "layouts": weight_layouts,
        },
        "text_header": text_header,
        "stabs_tensors": symtab_info["stabs_tensors"] if symtab_info else [],
        "unknown_load_commands": unknown_cmds,
    }


def parse_hwx_file(path: str | Path) -> dict[str, Any]:
    p = Path(path)
    data = p.read_bytes()
    return parse_hwx_bytes(data, source_name=str(p))


def format_dump_text(info: dict[str, Any]) -> str:
    hdr = info["header"]
    lines: list[str] = []
    lines.append(f"FILE: {info['file']} ({info['file_size']} bytes)")
    lines.append(
        f"HEADER: magic={hdr['magic']} arch={hdr['arch']} (subtype={hdr['cpusubtype']}, "
        f"isa=v{hdr['isa_version']}) rt.version={hdr['rt_version'] or '-'} "
        f"compiler={hdr['compiler_version'] or '-'} target={hdr['target_flag'] or '-'}"
    )

    lines.append(f"SEGMENTS ({len(info['segments'])}):")
    for seg in info["segments"]:
        lines.append(
            f"  {seg['segname']:12s} vm=0x{seg['vmaddr']:08x}+0x{seg['vmsize']:x} "
            f"file=0x{seg['fileoff']:x}+0x{seg['filesize']:x} prot={seg['initprot']}"
        )
        for s in seg["sections"]:
            lines.append(
                f"    .{s['sectname']:12s} addr=0x{s['addr']:08x} off=0x{s['offset']:x} "
                f"size=0x{s['size']:x} align={s['align_bytes']}B"
            )

    if info["procedures"]:
        lines.append(f"PROCEDURES ({len(info['procedures'])}):")
        for proc in info["procedures"]:
            cyc = proc.get("max_exe_cycles")
            cyc_s = f" max_cycles={cyc}" if cyc is not None else ""
            lines.append(
                f"  {proc['name']!r} tds={proc['td_count']} "
                f"text_words={proc['text_word_count']}{cyc_s}"
            )

    lines.append(f"TENSORS ({len(info['tensors'])}):")
    for t in info["tensors"]:
        vm_s = f" vm=0x{t['vmaddr']:08x}" if "vmaddr" in t else ""
        lines.append(
            f"  {t['direction']:6s} {t['name']:14s} bind={t['bind_name']:8s} "
            f"dtype={t['dtype']:7s} dims={t['dims']} strides={t['strides']} "
            f"bytes={t['total_bytes']}{vm_s}"
        )

    lines.append(f"OPS ({len(info['ops'])}):")
    for op in info["ops"]:
        base = (
            f"  [{op['index']}] tid={op['tid']} {op['op_kind']:16s} "
            f"in={op['input_shape_whc']}({op['in_dtype']}) -> "
            f"out={op['output_shape_whc']}({op['out_dtype']}) cycles={op['exe_cycles']}"
        )
        ne = op.get("ne")
        pe = op.get("pe")
        if ne:
            base += (
                f" K={ne['kernel'][0]}x{ne['kernel'][1]} S={ne['stride'][0]}x{ne['stride'][1]} "
                f"P={ne['pad'][0]}x{ne['pad'][1]} wt={ne['weight_dtype']} "
                f"act={ne['activation']} cores={ne['active_cores']} oc_tile={ne['oc_tile_per_core']}"
            )
            if ne["wino1d"]:
                base += " wino1d"
            if ne["sparse_weights"]:
                base += " sparse"
            if ne["double_int8"]:
                base += " dbl_int8"
        elif pe:
            scale_s = f" scale={pe['scale']}" if pe["scale"] is not None else ""
            base += f" pe_op={pe['op']} pool={pe['pool']}{scale_s}"
        lines.append(base)

    w = info["weights"]
    lines.append(
        f"WEIGHTS: total={w['total_bytes']} bytes, sections={len(w['sections'])}, "
        f"kernel_symbols={w['kernel_symbols']}"
    )
    for ws in w["sections"]:
        lines.append(
            f"  {ws['section']:20s} off=0x{ws['offset']:x} size=0x{ws['size']:x} "
            f"({ws['size']} B) align={ws['align_bytes']}B"
        )
    for wl in w["layouts"]:
        lines.append(
            f"  task[{wl['task_index']}] {wl['op_kind']} {wl['encoding']} {wl['weight_dtype']} "
            f"prefix={wl['prefix_kind']} cores={wl['active_cores']} oc_tile={wl['oc_tile_per_core']} "
            f"ocgs={wl['ocg_count']} slice_bytes={wl['total_slice_bytes']}"
        )

    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="ane-program.py",
        description="Inspect compiled Apple Neural Engine (.hwx) program containers.",
    )
    sub = parser.add_subparsers(dest="command", required=True)
    p_dump = sub.add_parser("dump", help="Print a summary of an ANE .hwx container")
    p_dump.add_argument("file", help="Path to compiled .hwx file")
    p_dump.add_argument("--json", action="store_true", help="Emit JSON summary")

    args = parser.parse_args(argv)
    try:
        info = parse_hwx_file(args.file)
    except (OSError, AneProgramError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(info, indent=2, sort_keys=True))
    else:
        print(format_dump_text(info))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
