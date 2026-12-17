#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Unit tests for tooling/ane/ane-program.py using synthetic .hwx fixtures.

Builds minimal, specification-derived ANE .hwx containers purely in memory
(no Apple-produced binaries are stored in the repository) and exercises header
validation, segment/section parsing, LC_THREAD procedure/tensor metadata,
Dense/Sparse Task Descriptor register decoding, stateful carryover across tasks,
weight layout classification, strict version refusal, and CLI text/JSON output.

When local compiled models exist under ~/scratch/ane-programs, an optional
integration test validates them as well (skipped automatically when absent).
"""

from __future__ import annotations

import importlib.util
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

TOOL_PATH = Path(__file__).resolve().parent / "ane-program.py"


def _load_parser_module():
    spec = importlib.util.spec_from_file_location("ane_program", TOOL_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


ane = _load_parser_module()


def _align_up(n: int, align: int) -> int:
    return (n + align - 1) & ~(align - 1)


def _pack_dense(hw_byte: int, values: list[int], tag: int = 0) -> list[int]:
    assert hw_byte % 4 == 0
    assert 1 <= len(values) <= 64
    ihdr = ((tag & 0x3FF) << 21) | (((len(values) - 1) & 0x3F) << 15) | ((hw_byte // 4) & 0x7FFF)
    return [ihdr] + [v & 0xFFFFFFFF for v in values]


def _pack_sparse(base_byte: int, base_val: int, offsets_vals: dict[int, int]) -> list[int]:
    assert base_byte % 4 == 0
    mask = 0
    words = [base_val & 0xFFFFFFFF]
    for bit in range(16):
        byte_off = base_byte + (bit + 1) * 4
        if byte_off in offsets_vals:
            mask |= 1 << bit
            words.append(offsets_vals[byte_off] & 0xFFFFFFFF)
    ihdr = (1 << 31) | ((mask & 0xFFFF) << 15) | ((base_byte // 4) & 0x7FFF)
    return [ihdr] + words


def _pack_td(
    *,
    tid: int,
    exe_cycles: int,
    ctrl_flags: int,
    instr_words: list[int],
    hdr_words: int = 9,
) -> bytes:
    total_words = hdr_words + len(instr_words)
    w0 = ((total_words & 0x7FF) << 16) | (tid & 0xFFFF)
    hdr = [w0, exe_cycles & 0xFFFF, 0x04000068, 0, 0x00FFF868, 0, 0, 0]
    if hdr_words == 9:
        hdr.append(ctrl_flags & 0xFFFFFFFF)
    else:
        hdr[7] = ctrl_flags & 0xFFFFFFFF
    raw = struct.pack(f"<{total_words}I", *(hdr + instr_words))
    pad = _align_up(len(raw), 16) - len(raw)
    return raw + b"\x00" * pad


def _build_lc_segment_64(
    segname: str,
    vmaddr: int,
    vmsize: int,
    fileoff: int,
    filesize: int,
    maxprot: int,
    initprot: int,
    sections: list[tuple[str, str, int, int, int, int, int]],
    flags: int = 0,
) -> bytes:
    cmdsize = 72 + 80 * len(sections)
    out = bytearray(
        struct.pack(
            "<II16sQQQQIIII",
            ane.LC_SEGMENT_64,
            cmdsize,
            segname.encode("ascii").ljust(16, b"\x00"),
            vmaddr,
            vmsize,
            fileoff,
            filesize,
            maxprot,
            initprot,
            len(sections),
            flags,
        )
    )
    for sectname, ssegname, addr, size, foff, align_log2, sflags in sections:
        out += struct.pack(
            "<16s16sQQIIIIIIII",
            sectname.encode("ascii").ljust(16, b"\x00"),
            ssegname.encode("ascii").ljust(16, b"\x00"),
            addr,
            size,
            foff,
            align_log2,
            0,
            0,
            sflags,
            0,
            0,
            0,
        )
    return bytes(out)


def _build_cmd_0x40(name: str, vmaddr: int) -> bytes:
    nb = name.encode("ascii") + b"\x00"
    raw = struct.pack("<IIIIQ", ane.LC_ANE_IO_BINDING, 0, 0x18, 0, vmaddr) + nb
    cmdsize = _align_up(len(raw), 8)
    raw = raw.ljust(cmdsize, b"\x00")
    return struct.pack("<II", ane.LC_ANE_IO_BINDING, cmdsize) + raw[8:]


def _build_lc_thread_proc(
    *,
    flavor: int = 4,
    subtype: int = 9,
    text_vm: int = 0x30200000,
    const_vm: int = 0x30200200,
    io_out_vm: int = 0x30000000,
    io_in_vm: int = 0x30100000,
    kern_vm: int = 0x30208000,
    text_word_count: int = 120,
    td_count: int = 1,
    max_exe_cycles: int = 25,
    name: str = "main",
) -> bytes:
    count = 0x222 if subtype >= 7 else 0x21E
    body_size = count * 4
    body = bytearray(body_size)
    struct.pack_into("<Q", body, 0x10 - 16, text_vm)
    struct.pack_into("<Q", body, 0x20 - 16, const_vm)
    struct.pack_into("<Q", body, 0x60 - 16, io_out_vm)
    struct.pack_into("<Q", body, 0x70 - 16, io_in_vm)
    if subtype >= 7:
        struct.pack_into("<Q", body, 0x80 - 16, kern_vm)
    struct.pack_into("<Q", body, 0x810 - 16, text_vm)
    struct.pack_into("<I", body, 0x820 - 16, 4)
    struct.pack_into("<I", body, 0x824 - 16, text_word_count)
    struct.pack_into("<I", body, 0x830 - 16, td_count)
    name_off = 16 + body_size
    struct.pack_into("<I", body, 0x848 - 16, name_off)
    if body_size >= 0x894 - 16:
        struct.pack_into("<f", body, 0x880 - 16, 10000.0)
        struct.pack_into("<I", body, 0x890 - 16, max_exe_cycles)
    tail = name.encode("ascii") + b"\x00"
    total = _align_up(16 + body_size + len(tail), 8)
    tail = tail.ljust(total - 16 - body_size, b"\x00")
    return struct.pack("<IIII", ane.LC_THREAD, total, flavor, count) + bytes(body) + tail


def _build_lc_thread_tensor(
    *,
    direction: int,
    dtype_id: int,
    dims: list[int],
    strides: list[int],
    ext_name: str,
    bind_name: str,
    proc_name: str = "main",
    version: int = 3,
) -> bytes:
    count = 0x34A
    body_size = count * 4
    body = bytearray(body_size)
    tail = bytearray()
    base_tail = 16 + body_size

    proc_off = base_tail + len(tail)
    tail += proc_name.encode("ascii") + b"\x00"
    ext_off = base_tail + len(tail)
    tail += ext_name.encode("ascii") + b"\x00"
    bind_off = base_tail + len(tail)
    tail += bind_name.encode("ascii") + b"\x00"

    total_bytes = dims[0] * strides[0]
    struct.pack_into("<6I", body, 0x10 - 16, version, direction, proc_off, 0, ext_off, dtype_id)
    struct.pack_into("<5I", body, 0x28 - 16, *dims)
    struct.pack_into("<4Q", body, 0x50 - 16, *strides)
    struct.pack_into("<Q", body, 0x70 - 16, total_bytes)
    struct.pack_into("<II", body, 0x78 - 16, 1, bind_off)
    struct.pack_into("<Q", body, 0x80 - 16, total_bytes)

    total = _align_up(16 + body_size + len(tail), 8)
    tail += b"\x00" * (total - 16 - body_size - len(tail))
    return struct.pack("<IIII", ane.LC_THREAD, total, 3, count) + bytes(body) + bytes(tail)


def _build_lc_ident(target: str = "h17s") -> bytes:
    text = (
        f"ANEC v1\nzin_ane_compiler v10.205.4\n\n"
        f"coremltools-version: 9.0\ncoremlc-version: 3610.2.3\n\n"
        f"\t-t {target}\n\x00"
    ).encode("ascii")
    cmdsize = _align_up(8 + len(text), 8)
    return struct.pack("<II", ane.LC_IDENT, cmdsize) + text.ljust(cmdsize - 8, b"\x00")


def _build_lc_note(owner: str, payload: bytes) -> bytes:
    cmdsize = _align_up(40 + len(payload), 8)
    return (
        struct.pack(
            "<II16sQQ",
            ane.LC_NOTE,
            cmdsize,
            owner.encode("ascii").ljust(16, b"\x00"),
            0x28,
            len(payload),
        )
        + payload
        + b"\x00" * (cmdsize - 40 - len(payload))
    )


def _build_synthetic_hwx(
    *,
    magic: int = ane.HWX_MAGIC,
    cputype: int = ane.HWX_CPUTYPE_ANE,
    cpusubtype: int = 9,
    filetype: int = ane.HWX_FILETYPE_EXECUTE,
    target: str = "h17s",
    rt_version: tuple[int, int] = (1, 1),
    text_sig: int = ane.SUPPORTED_TEXT_HEADER_SIG,
    tds: list[bytes] | None = None,
    kern_bytes: bytes = b"\x00" * 0x1200,
    in_dims: list[int] | None = None,
    in_strides: list[int] | None = None,
    in_dtype: int = 6,
    out_dims: list[int] | None = None,
    out_strides: list[int] | None = None,
    out_dtype: int = 6,
    out_name: str = "conv",
    tensor_desc_version: int = 3,
    proc_flavor: int = 4,
    include_text_section: bool = True,
    kernel_sym_count: int = 4,
) -> bytes:
    """Assemble a valid synthetic ANE .hwx binary image from scratch."""
    has_split_kern = cpusubtype >= 7
    in_dims = in_dims or [1, 64, 64, 64, 1]
    out_dims = out_dims or [1, 64, 64, 64, 1]
    in_strides = in_strides or [1048576, 16384, 256, 4]
    out_strides = out_strides or [1048576, 16384, 256, 4]

    if tds is None:
        instr = (
            _pack_sparse(0x5500, 0x000102C0, {0x5520: 0x21, 0x5524: 0x21, 0x5528: 0x21, 0x552C: 0x21})
            + _pack_dense(0x5564, [0x480, 0x900, 0xD80])
            + _pack_dense(0x55A0, [0x480, 0x480, 0x480, 0x480])
            + _pack_dense(0x0004, [64, 64, 64])
            + _pack_dense(0x0014, [64, 64, 64])
            + _pack_dense(0x0028, [0x5042A0C3])  # K=3x3 S=1x1 P=1x1
            + _pack_dense(0x003C, [0x08110000, 2])  # active_ne=2 (4 cores), wino1d=1, ocg_log2=2 (4)
            + _pack_dense(0x4900, [0x10000082, 0x00103C00])
            + _pack_dense(0x4910, [0x00003C00])
            + _pack_dense(0x4D18, [256, 16384])
            + _pack_dense(0x4D68, [0x01003103])
            + _pack_dense(0x5110, [256, 16384])
            + _pack_dense(0x5138, [0x01303103])
            + _pack_dense(0x5510, [0, 0], tag=0x11C)
            + _pack_dense(0x4D10, [0, 0], tag=0x118)
            + _pack_dense(0x5108, [0, 0], tag=0x114)
            + _pack_dense(0x4D00, [0x21], tag=0x110)
            + _pack_dense(0x5100, [0x01000021], tag=0x110)
        )
        tds = [_pack_td(tid=0, exe_cycles=25, ctrl_flags=0x00050009, instr_words=instr, hdr_words=9)]

    text_payload = struct.pack("<4I", text_sig, 0, 0, 0) + b"".join(tds)
    const_payload = b"\x00" * 0x4000 if has_split_kern else kern_bytes

    text_fileoff = 0x4000
    const_rel = _align_up(len(text_payload), 64)
    text_seg_data = text_payload.ljust(const_rel, b"\x00") + const_payload
    text_seg_filesize = _align_up(len(text_seg_data), 0x4000)

    out_arena_sz = _align_up(out_dims[0] * out_strides[0], 0x4000)
    in_arena_sz = _align_up(in_dims[0] * in_strides[0], 0x4000)
    out_vm = 0x30000000
    in_vm = out_vm + out_arena_sz
    text_vm = in_vm + in_arena_sz
    const_vm = text_vm + const_rel
    kern_vm = text_vm + text_seg_filesize
    kern_fileoff = text_fileoff + text_seg_filesize
    kern_filesize = _align_up(len(kern_bytes), 0x4000) if has_split_kern else 0

    text_sects = []
    if include_text_section:
        text_sects.append(("__text", "__TEXT", text_vm, len(text_payload), text_fileoff, 14, 0x128))
    text_sects.append(("__const", "__TEXT", const_vm, len(const_payload), text_fileoff + const_rel, 6, 0x26))

    lcs: list[bytes] = [
        _build_lc_segment_64("__PAGEZERO", 0, 0x4000, 0, 0, 0, 0, [], flags=4),
        _build_lc_segment_64(
            "__FVMLIB", out_vm, out_arena_sz, 0, 0, 2, 2,
            [("__data", "__FVMLIB", out_vm, out_arena_sz, 0, 14, 0x23)], flags=6,
        ),
        _build_lc_segment_64(
            "__FVMLIB", in_vm, in_arena_sz, 0, 0, 1, 1,
            [("__const", "__FVMLIB", in_vm, in_arena_sz, 0, 14, 0x21)], flags=6,
        ),
        _build_lc_segment_64(
            "__TEXT", text_vm, text_seg_filesize, text_fileoff, text_seg_filesize, 5, 5, text_sects
        ),
    ]
    if has_split_kern:
        lcs.append(
            _build_lc_segment_64(
                "__KERN_0", kern_vm, kern_filesize, kern_fileoff, kern_filesize, 1, 1,
                [("__kern_0", "__KERN_0", kern_vm, len(kern_bytes), kern_fileoff, 6, 0x26)], flags=4,
            )
        )

    lcs.extend([
        _build_cmd_0x40(out_name, out_vm),
        _build_cmd_0x40("x", in_vm),
        _build_lc_thread_proc(
            flavor=proc_flavor,
            subtype=cpusubtype,
            text_vm=text_vm,
            const_vm=const_vm,
            io_out_vm=out_vm,
            io_in_vm=in_vm,
            kern_vm=kern_vm if has_split_kern else 0,
            text_word_count=len(text_payload) // 4,
            td_count=len(tds),
            max_exe_cycles=25,
        ),
        _build_lc_thread_tensor(
            direction=1, dtype_id=in_dtype, dims=in_dims, strides=in_strides,
            ext_name="x", bind_name="x", version=tensor_desc_version,
        ),
        _build_lc_thread_tensor(
            direction=2, dtype_id=out_dtype, dims=out_dims, strides=out_strides,
            ext_name=f"{out_name}@output", bind_name=out_name, version=tensor_desc_version,
        ),
        _build_lc_ident(target=target),
        _build_lc_note("src model info", b"\ncoremltools-version: 9.0\ncoremlc-version: 3610.2.3\n\x00"),
        _build_lc_note("rt.version", struct.pack("<HH", rt_version[1], rt_version[0])),
    ])

    # Build LC_SYMTAB inside page 0 right after the load commands
    strtab = bytearray(b"\x00")
    nlists = bytearray()

    def add_sym(name: str, n_type: int, n_sect: int, n_desc: int, n_value: int) -> None:
        nonlocal strtab, nlists
        strx = len(strtab)
        strtab += name.encode("ascii") + b"\x00"
        nlists += struct.pack("<IBBHQ", strx, n_type, n_sect, n_desc, n_value)

    add_sym(out_name, 0x0F, 1, 0, out_vm)
    add_sym("x", 0x0F, 2, 0, in_vm)
    for c in range(kernel_sym_count):
        add_sym(f"KSYNTH_ne_{c}", 0x0F, 5 if has_split_kern else 4, 0, (kern_vm if has_split_kern else const_vm) + c * 0x480)
    add_sym("float16:t5=r1;2;0", 0x80, 0, 0, 0)
    add_sym("float:t6=r1;4;0", 0x80, 0, 0, 0)
    add_sym(
        f"{out_name}:t24=ar1;0;{out_dims[0]};25=s{out_strides[0]}n:"
        f"ar1;0;{out_dims[1]};26=s{out_strides[1]}c:"
        f"ar1;0;{out_dims[2]};27=s{out_strides[2]}h:"
        f"ar1;0;{out_dims[3]};28=s{out_strides[3]}w:{out_dtype}",
        0x20, 0, 0, 0,
    )
    add_sym(
        f"x:t29=ar1;0;{in_dims[0]};30=s{in_strides[0]}n:"
        f"ar1;0;{in_dims[1]};31=s{in_strides[1]}c:"
        f"ar1;0;{in_dims[2]};32=s{in_strides[2]}h:"
        f"ar1;0;{in_dims[3]};33=s{in_strides[3]}w:{in_dtype}",
        0x20, 0, 0, 0,
    )

    sizeofcmds_no_sym = sum(len(c) for c in lcs)
    sizeofcmds = sizeofcmds_no_sym + 24
    symoff = _align_up(32 + sizeofcmds, 16)
    stroff = _align_up(symoff + len(nlists), 16)
    nsyms = len(nlists) // 16
    lcs.append(struct.pack("<6I", ane.LC_SYMTAB, 24, symoff, nsyms, stroff, len(strtab)))

    total_file_size = kern_fileoff + kern_filesize if has_split_kern else text_fileoff + text_seg_filesize
    img = bytearray(total_file_size)
    struct.pack_into(
        "<8I", img, 0,
        magic, cputype, cpusubtype, filetype, len(lcs), sizeofcmds, 0x00200000, 0,
    )
    pos = 32
    for lc in lcs:
        img[pos : pos + len(lc)] = lc
        pos += len(lc)
    assert stroff + len(strtab) <= text_fileoff
    img[symoff : symoff + len(nlists)] = nlists
    img[stroff : stroff + len(strtab)] = strtab
    img[text_fileoff : text_fileoff + len(text_seg_data)] = text_seg_data
    if has_split_kern:
        img[kern_fileoff : kern_fileoff + len(kern_bytes)] = kern_bytes
    return bytes(img)


class TestAneProgramSynthetic(unittest.TestCase):
    def test_h17_conv_basic(self):
        raw = _build_synthetic_hwx()
        info = ane.parse_hwx_bytes(raw, "synth_conv.hwx")
        self.assertEqual(info["header"]["arch"], "H17")
        self.assertEqual(info["header"]["cpusubtype"], 9)
        self.assertEqual(info["header"]["rt_version"], "1.1")
        self.assertEqual(info["header"]["compiler_version"], "v10.205.4")
        self.assertEqual(info["header"]["target_flag"], "h17s")
        self.assertEqual(len(info["segments"]), 5)
        self.assertEqual(len(info["tensors"]), 2)
        self.assertEqual(info["tensors"][0]["direction"], "input")
        self.assertEqual(info["tensors"][0]["dims"], [1, 64, 64, 64, 1])
        self.assertEqual(info["tensors"][0]["vmaddr"], 0x30100000)
        self.assertEqual(info["tensors"][1]["direction"], "output")
        self.assertEqual(info["tensors"][1]["bind_name"], "conv")
        self.assertEqual(info["tensors"][1]["vmaddr"], 0x30000000)
        self.assertEqual(len(info["ops"]), 1)
        op = info["ops"][0]
        self.assertEqual(op["op_kind"], "conv")
        self.assertEqual(op["exe_cycles"], 25)
        self.assertEqual(op["input_shape_whc"], [64, 64, 64])
        self.assertEqual(op["output_shape_whc"], [64, 64, 64])
        self.assertEqual(op["ne"]["kernel"], [3, 3])
        self.assertEqual(op["ne"]["stride"], [1, 1])
        self.assertEqual(op["ne"]["pad"], [1, 1])
        self.assertEqual(op["ne"]["activation"], "none")
        self.assertEqual(op["ne"]["active_cores"], 4)
        self.assertEqual(op["ne"]["oc_tile_per_core"], 4)
        self.assertTrue(op["ne"]["wino1d"])
        self.assertEqual(op["dma"]["src_dram_dtype"], "float32")
        self.assertEqual(op["dma"]["dst_dram_dtype"], "float32")
        self.assertIn("kern_base", op["dma"]["reloc_tags"])
        self.assertEqual(info["weights"]["total_bytes"], 0x1200)
        self.assertEqual(info["weights"]["kernel_symbols"], 4)
        self.assertEqual(info["weights"]["layouts"][0]["encoding"], "dense")
        self.assertEqual(len(info["stabs_tensors"]), 2)

    def test_h17_conv_bias_relu_asymmetric_and_padded_stride(self):
        # Asymmetric kernel Kh=3, Kw=5, Sx=1, Sy=2, Px=2, Py=1 + bias + ReLU
        conv_cfg = (5 << 0) | (3 << 6) | (1 << 13) | (2 << 15) | (2 << 17) | (1 << 22)
        ne_mac = 0x00103C00 | (1 << 4) | (1 << 16)  # bias_en=1, nl_mode=1 (relu)
        instr = (
            _pack_sparse(0x5500, 0x000102C0, {0x5520: 0x21, 0x5524: 0x21})
            + _pack_dense(0x5564, [0x940])
            + _pack_dense(0x55A0, [0x940, 0x940])
            + _pack_dense(0x0004, [64, 64, 32])
            + _pack_dense(0x0014, [62, 31, 16])
            + _pack_dense(0x0028, [conv_cfg])
            + _pack_dense(0x003C, [0x00090000, 3])  # active_ne=1 (2 cores), oc_tile=8
            + _pack_dense(0x4900, [0x10000082, ne_mac])
            + _pack_dense(0x5110, [256, 31 * 256])
            + _pack_dense(0x5138, [0x01303103])
            + _pack_dense(0x5100, [0x01000021], tag=0x110)
        )
        td = _pack_td(tid=0, exe_cycles=18, ctrl_flags=0x00050009, instr_words=instr, hdr_words=9)
        raw = _build_synthetic_hwx(
            tds=[td],
            kern_bytes=b"\x00" * 0x1280,
            out_dims=[1, 16, 31, 62, 1],
            out_strides=[16 * 31 * 256, 31 * 256, 256, 4],
            out_name="relu",
        )
        info = ane.parse_hwx_bytes(raw)
        op = info["ops"][0]
        self.assertEqual(op["op_kind"], "conv+bias+relu")
        self.assertEqual(op["ne"]["kernel"], [3, 5])
        self.assertEqual(op["ne"]["stride"], [2, 1])
        self.assertEqual(op["ne"]["pad"], [1, 2])
        self.assertTrue(op["ne"]["bias_en"])
        self.assertEqual(op["ne"]["activation"], "relu")
        self.assertEqual(op["dma"]["dst_row_stride"], 256)  # 64B aligned for 62*4=248B
        self.assertEqual(info["weights"]["layouts"][0]["prefix_kind"], "bias")

    def test_multi_td_linear_stateful_carryover_and_zero_padding(self):
        # Task 0: DMA-in (1x1x2048); Task 1: NE linear+bias (inherits nothing, sets NE);
        # insert 16-byte zero padding between Task 1 and Task 2;
        # Task 2: DMA-out (inherits InDim/OutDim from Task 1 via stateful register carryover!)
        td0 = _pack_td(
            tid=0, exe_cycles=1, ctrl_flags=0x1,
            instr_words=(
                _pack_dense(0x0004, [1, 1, 2048])
                + _pack_dense(0x0014, [1, 1, 2048])
                + _pack_dense(0x4D68, [0x01003103])
                + _pack_dense(0x4D00, [0x21], tag=0x110)
            ),
        )
        td1 = _pack_td(
            tid=1, exe_cycles=100, ctrl_flags=0x00050001,
            instr_words=(
                _pack_sparse(0x5500, 0x00020240, {0x5520 + i * 4: 0x00010021 for i in range(4)})
                + _pack_dense(0x55A0, [0x80100] * 4)
                + _pack_dense(0x003C, [0x10200000, 4])  # active_ne=4 (16), oc_tile=16 -> 8 OCGs
                + _pack_dense(0x4900, [0x10000082, 0x00103C10])
            ),
        )
        # Task 2 intentionally omits Common InDim/OutDim to verify stateful carryover
        td2 = _pack_td(
            tid=2, exe_cycles=0, ctrl_flags=0x9,
            instr_words=(
                _pack_dense(0x5138, [0x01303103])
                + _pack_dense(0x5100, [0x01020021], tag=0x110)
            ),
        )
        raw = _build_synthetic_hwx(
            tds=[td0, td1, b"\x00" * 16, td2],
            in_dims=[1, 1, 1, 2048, 1],
            in_strides=[8192, 8192, 8192, 4],
            out_dims=[1, 1, 1, 2048, 1],
            out_strides=[8192, 8192, 8192, 4],
            out_name="linear",
        )
        info = ane.parse_hwx_bytes(raw)
        self.assertEqual([o["op_kind"] for o in info["ops"]], ["dma_in", "linear+bias", "dma_out"])
        self.assertEqual(info["ops"][1]["ne"]["oc_tile_per_core"], 16)
        self.assertEqual(info["ops"][1]["ne"]["ocg_count"], 8)
        # Stateful carryover verified on Task 2:
        self.assertEqual(info["ops"][2]["input_shape_whc"], [1, 1, 2048])
        self.assertEqual(info["ops"][2]["output_shape_whc"], [1, 1, 2048])

    def test_w8a8_three_task_quant_conv_dequant(self):
        f32_32 = struct.unpack("<I", struct.pack("<f", 32.0))[0]
        f32_inv16 = struct.unpack("<I", struct.pack("<f", 0.0625))[0]
        td0 = _pack_td(
            tid=0, exe_cycles=6, ctrl_flags=0x1,
            instr_words=(
                _pack_dense(0x0000, [0x1A, 64, 64, 64])  # fp16 -> int8
                + _pack_dense(0x0014, [64, 64, 64])
                + _pack_dense(0x003C, [0x20])
                + _pack_dense(0x4508, [f32_32])
            ),
        )
        td1 = _pack_td(
            tid=1, exe_cycles=7, ctrl_flags=0x00050001,
            instr_words=(
                _pack_dense(0x0000, [0x19])  # int8 -> int8
                + _pack_dense(0x0028, [0x5042A0C3])
                + _pack_dense(0x003C, [0x08244400, 2])
                + _pack_dense(0x4900, [0x10000081, 0x04104000])  # kfmt=int8, dbl_int8=1, post_en=1
            ),
        )
        td2 = _pack_td(
            tid=2, exe_cycles=6, ctrl_flags=0x9,
            instr_words=(
                _pack_dense(0x0000, [0x29])  # int8 -> fp16
                + _pack_dense(0x003C, [0x20])
                + _pack_dense(0x4508, [f32_inv16])
            ),
        )
        raw = _build_synthetic_hwx(
            tds=[td0, td1, td2],
            in_dtype=5, out_dtype=5,
            in_strides=[524288, 8192, 128, 2],
            out_strides=[524288, 8192, 128, 2],
            out_name="dq_out",
        )
        info = ane.parse_hwx_bytes(raw)
        self.assertEqual([o["op_kind"] for o in info["ops"]], ["quantize", "conv", "dequantize"])
        self.assertAlmostEqual(info["ops"][0]["pe"]["scale"], 32.0)
        self.assertEqual(info["ops"][1]["in_dtype"], "int8")
        self.assertEqual(info["ops"][1]["out_dtype"], "int8")
        self.assertEqual(info["ops"][1]["ne"]["weight_dtype"], "int8")
        self.assertTrue(info["ops"][1]["ne"]["double_int8"])
        self.assertTrue(info["ops"][1]["ne"]["post_scale_en"])
        self.assertAlmostEqual(info["ops"][2]["pe"]["scale"], 0.0625)

    def test_h14_and_h15_packed_dims_and_const_weights(self):
        for subtype, arch, kdma, ne_base in [(5, "H14", 0x1900, 0x0D00), (6, "H15", 0x5500, 0x4900)]:
            with self.subTest(arch=arch):
                packed_64x64 = (64 << 16) | 64
                instr = (
                    _pack_dense(0x0000, [packed_64x64])
                    + _pack_dense(0x000C, [64, 64, packed_64x64])
                    + _pack_dense(0x001C, [2, 0x5042A0C3])
                    + _pack_dense(0x0038, [0x00210000])  # active_ne=4 (16)
                    + _pack_dense(ne_base + 0x04, [0x00101C00])
                    + _pack_dense(kdma + (0x98 if subtype == 5 else 0xA0), [0x1200] * 4)
                )
                td = _pack_td(tid=0, exe_cycles=21, ctrl_flags=0x00050009, instr_words=instr, hdr_words=8)
                raw = _build_synthetic_hwx(
                    cpusubtype=subtype,
                    target=arch.lower(),
                    tds=[td],
                    kern_bytes=b"\x00" * 0x12000,
                )
                info = ane.parse_hwx_bytes(raw)
                self.assertEqual(info["header"]["arch"], arch)
                self.assertEqual(info["ops"][0]["op_kind"], "conv")
                self.assertEqual(info["ops"][0]["input_shape_whc"], [64, 64, 64])
                self.assertEqual(info["ops"][0]["ne"]["kernel"], [3, 3])
                self.assertEqual(info["weights"]["sections"][0]["section"], "__TEXT.__const")
                self.assertEqual(info["weights"]["total_bytes"], 0x12000)

    def test_refuses_unknown_and_unsupported_versions(self):
        cases = [
            ("standard_macho_magic", dict(magic=0xFEEDFACF), "unsupported magic"),
            ("arm64_cputype", dict(cputype=0x0100000C), "unsupported cputype"),
            ("h13_subtype", dict(cpusubtype=4), "unsupported ANE cpusubtype 4"),
            ("h19_subtype", dict(cpusubtype=11), "unsupported ANE cpusubtype 11"),
            ("future_subtype_99", dict(cpusubtype=99), "unsupported ANE cpusubtype 99"),
            ("bad_filetype", dict(filetype=1), "unsupported Mach-O filetype"),
            ("future_rt_version", dict(rt_version=(2, 0)), "Unsupported ANE rt.version 2.0"),
            ("bad_tensor_desc_ver", dict(tensor_desc_version=4), "tensor descriptor version 4"),
            ("bad_proc_flavor", dict(proc_flavor=7), "unsupported LC_THREAD flavor 7"),
            ("bad_text_sig", dict(text_sig=2), "header signature 0x00000002"),
            ("missing_text_sect", dict(include_text_section=False), "missing required __TEXT.__text"),
        ]
        for label, kwargs, needle in cases:
            with self.subTest(case=label):
                raw = _build_synthetic_hwx(**kwargs)
                with self.assertRaises(ane.AneProgramError) as ctx:
                    ane.parse_hwx_bytes(raw, f"{label}.hwx")
                self.assertIn(needle, str(ctx.exception))

    def test_h16_and_h18_targets(self):
        for subtype, arch, target in [(7, "H16", "h16"), (10, "H18", "h18")]:
            with self.subTest(arch=arch):
                raw = _build_synthetic_hwx(cpusubtype=subtype, target=target)
                info = ane.parse_hwx_bytes(raw)
                self.assertEqual(info["header"]["arch"], arch)
                self.assertEqual(info["header"]["target_flag"], target)
                self.assertEqual(info["ops"][0]["op_kind"], "conv")

    def test_refuses_truncated_file(self):
        with self.assertRaises(ane.AneProgramError):
            ane.parse_hwx_bytes(b"\xce\xfa\xef\xbe" * 2, "short.hwx")

    def test_refuses_truncated_td_packet(self):
        # Dense packet header claiming 8 words (cnt=7) but only 1 value follows
        bad_ihdr = (7 << 15) | (0x0004 // 4)
        td = _pack_td(tid=0, exe_cycles=1, ctrl_flags=0x00050009, instr_words=[bad_ihdr, 64])
        raw = _build_synthetic_hwx(tds=[td])
        with self.assertRaises(ane.AneProgramError) as ctx:
            ane.parse_hwx_bytes(raw)
        self.assertIn("Truncated dense register packet", str(ctx.exception))

    def test_cli_dump_text_json_and_error_exit(self):
        with tempfile.TemporaryDirectory() as tmp:
            good_path = Path(tmp) / "good.hwx"
            bad_path = Path(tmp) / "bad_v99.hwx"
            good_path.write_bytes(_build_synthetic_hwx())
            bad_path.write_bytes(_build_synthetic_hwx(cpusubtype=99))

            r_txt = subprocess.run(
                [sys.executable, str(TOOL_PATH), "dump", str(good_path)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r_txt.returncode, 0, r_txt.stderr)
            for heading in ("HEADER:", "SEGMENTS", "TENSORS", "OPS", "WEIGHTS:"):
                self.assertIn(heading, r_txt.stdout)

            for args in (["dump", str(good_path), "--json"], ["dump", "--json", str(good_path)]):
                r_json = subprocess.run(
                    [sys.executable, str(TOOL_PATH), *args],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(r_json.returncode, 0, r_json.stderr)
                parsed = json.loads(r_json.stdout)
                self.assertEqual(parsed["header"]["arch"], "H17")
                self.assertEqual(parsed["ops"][0]["op_kind"], "conv")

            r_bad = subprocess.run(
                [sys.executable, str(TOOL_PATH), "dump", str(bad_path)],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(r_bad.returncode, 0)
            self.assertIn("cpusubtype 99", r_bad.stderr)


class TestLocalCompiledPrograms(unittest.TestCase):
    """Optional check over real local compiles in ~/scratch/ane-programs (skipped if absent)."""

    LOCAL_ROOT = Path.home() / "scratch" / "ane-programs"

    def setUp(self):
        if not self.LOCAL_ROOT.is_dir():
            self.skipTest("local compiled ANE programs directory not present")
        hwx_files = list(self.LOCAL_ROOT.rglob("*.hwx"))
        if not hwx_files:
            self.skipTest("no local .hwx files present under ~/scratch/ane-programs")

    def test_parse_all_local_supported_and_refuse_unsupported(self):
        parsed_count = 0
        for p in sorted(self.LOCAL_ROOT.rglob("*.hwx")):
            arch_dir = p.parent.name
            if arch_dir in ("h13", "h19"):
                with self.assertRaises(ane.AneProgramError):
                    ane.parse_hwx_file(p)
                continue
            info = ane.parse_hwx_file(p)
            self.assertGreaterEqual(len(info["ops"]), 1, str(p))
            self.assertGreaterEqual(len(info["tensors"]), 2, str(p))
            parsed_count += 1

        self.assertGreater(parsed_count, 0)

        # Spot-check the core primary models when present
        checks: dict[str, tuple[list[str], int]] = {
            "conv_c64s64/h17s/model.hwx": (["conv"], 73728),
            "conv_c64s64_relu/h17s/model.hwx": (["conv+relu"], 73728),
            "linear_w2048/h17s/model.hwx": (["dma_in", "linear+bias", "dma_out"], 8392704),
            "conv_c64s64_w8a8/h17s/model.hwx": (["quantize", "conv", "dequantize"], 37888),
        }
        for rel, (expected_ops, expected_wt) in checks.items():
            cand = self.LOCAL_ROOT / rel
            if cand.exists():
                info = ane.parse_hwx_file(cand)
                self.assertEqual([o["op_kind"] for o in info["ops"]], expected_ops, rel)
                self.assertEqual(info["weights"]["total_bytes"], expected_wt, rel)


if __name__ == "__main__":
    unittest.main()
