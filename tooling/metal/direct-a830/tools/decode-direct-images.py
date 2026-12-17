#!/usr/bin/env python3
"""Decode PianoA830 DirectRuntimeTrace live image captures (/var/tmp/piano-direct-images/)
into PNGs, a structured summary, and annotated contact sheets.

Usage:
    python3 tooling/metal/direct-a830/tools/decode-direct-images.py <capture-dir> [--out <dir>]

Each .pimg file begins with a 64-byte little-endian PIMG0001 header followed by
tightly packed linear pixel rows:
    magic[8]        = "PIMG0001"
    header_bytes    = 64
    width           = uint32
    height          = uint32
    row_bytes       = uint32
    metal_format    = uint32 (MTLPixelFormat)
    bytes_per_pixel = uint32
    src_row_pitch   = uint32 (original GPU surface row_pitch)
    flags           = uint32 (bit0=tiled, bit1=ubwc, bit2=sampled_tex, bit3=resolve, bit4=pre_pass)
    iosurface_id    = uint64 (IOSurfaceGetID, 0 if private)
    pass_id         = uint64 (capture-local pass id)
    bo_handle       = uint64 (GPU BO handle)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import pathlib
import struct
import sys
from dataclasses import asdict, dataclass, field
from typing import Any

from PIL import Image, ImageDraw, ImageFont

HEADER_MAGIC = b"PIMG0001"
HEADER_STRUCT = struct.Struct("<8sIIIIIIIIQQQ")
assert HEADER_STRUCT.size == 64

FLAG_TILED = 1 << 0
FLAG_UBWC = 1 << 1
FLAG_SAMPLED = 1 << 2
FLAG_RESOLVE = 1 << 3
FLAG_PRE_PASS = 1 << 4

METAL_FORMAT_NAMES = {
    1: "A8Unorm",
    10: "R8Unorm",
    11: "R8Unorm_sRGB",
    12: "R8Snorm",
    13: "R8Uint",
    14: "R8Sint",
    20: "R16Unorm",
    22: "R16Snorm",
    23: "R16Uint",
    24: "R16Sint",
    25: "R16Float",
    30: "RG8Unorm",
    31: "RG8Unorm_sRGB",
    32: "RG8Snorm",
    33: "RG8Uint",
    34: "RG8Sint",
    40: "B5G6R5Unorm",
    41: "A1BGR5Unorm",
    42: "ABGR4Unorm",
    43: "BGR5A1Unorm",
    53: "R32Uint",
    54: "R32Sint",
    55: "R32Float",
    60: "RG16Unorm",
    62: "RG16Snorm",
    63: "RG16Uint",
    64: "RG16Sint",
    65: "RG16Float",
    70: "RGBA8Unorm",
    71: "RGBA8Unorm_sRGB",
    72: "RGBA8Snorm",
    73: "RGBA8Uint",
    74: "RGBA8Sint",
    80: "BGRA8Unorm",
    81: "BGRA8Unorm_sRGB",
    90: "RGB10A2Unorm",
    91: "RGB10A2Uint",
    92: "RG11B10Float",
    93: "RGB9E5Float",
    94: "BGR10A2Unorm",
    103: "RG32Uint",
    104: "RG32Sint",
    105: "RG32Float",
    110: "RGBA16Unorm",
    112: "RGBA16Snorm",
    113: "RGBA16Uint",
    114: "RGBA16Sint",
    115: "RGBA16Float",
    123: "RGBA32Uint",
    124: "RGBA32Sint",
    125: "RGBA32Float",
    250: "Depth16Unorm",
    252: "Depth32Float",
    253: "Stencil8",
    255: "Depth24Unorm_Stencil8",
    260: "Depth32Float_Stencil8",
    552: "BGRA10_XR",
    553: "BGRA10_XR_sRGB",
    554: "BGR10_XR",
    555: "BGR10_XR_sRGB",
}


@dataclass
class PimgHeader:
    width: int
    height: int
    row_bytes: int
    metal_format: int
    bytes_per_pixel: int
    src_row_pitch: int
    flags: int
    iosurface_id: int
    pass_id: int
    bo_handle: int

    @property
    def format_name(self) -> str:
        return METAL_FORMAT_NAMES.get(self.metal_format, f"MTLPixelFormat({self.metal_format})")

    @property
    def layout_name(self) -> str:
        if self.flags & FLAG_UBWC:
            return "ubwc"
        if self.flags & FLAG_TILED:
            return "tiled"
        return "linear"

    @property
    def is_sampled(self) -> bool:
        return bool(self.flags & FLAG_SAMPLED)

    @property
    def is_resolve(self) -> bool:
        return bool(self.flags & FLAG_RESOLVE)

    @property
    def is_pre_pass(self) -> bool:
        return bool(self.flags & FLAG_PRE_PASS)

    @property
    def surface_id(self) -> str:
        if self.iosurface_id:
            return f"iosurf{self.iosurface_id}"
        return f"bo{self.bo_handle}"


@dataclass
class BoundTextureRecord:
    slot: str
    tex_id: str
    size: str
    fmt: str
    layout: str
    pitch: int
    file: str


@dataclass
class PassRecord:
    manifest_file: str
    pass_id: int = 0
    pid: int = 0
    proc: str = ""
    cap: int = 0
    time: str = ""
    mode: str = ""
    width: int = 0
    height: int = 0
    fmt: str = ""
    load: str = ""
    store: str = ""
    damage: tuple[int, int, int, int] | None = None
    render_area: str = ""
    scissor: tuple[int, int, int, int] | None = None
    scissors_n: int = 0
    vp_union: str = ""
    draws: int = 0
    color0_id: str = ""
    color0_layout: str = ""
    color0_pitch: int = 0
    color0_file: str = ""
    pipelines: str = ""
    textures: list[BoundTextureRecord] = field(default_factory=list)


def read_pimg(path: pathlib.Path) -> tuple[PimgHeader, bytes]:
    raw = path.read_bytes()
    if len(raw) < HEADER_STRUCT.size:
        raise ValueError(f"{path}: truncated header ({len(raw)} bytes)")
    fields = HEADER_STRUCT.unpack_from(raw, 0)
    magic, hdr_bytes = fields[0], fields[1]
    if magic != HEADER_MAGIC:
        raise ValueError(f"{path}: bad magic {magic!r}, expected {HEADER_MAGIC!r}")
    if hdr_bytes != HEADER_STRUCT.size:
        raise ValueError(f"{path}: unsupported header_bytes={hdr_bytes}")
    hdr = PimgHeader(
        width=fields[2],
        height=fields[3],
        row_bytes=fields[4],
        metal_format=fields[5],
        bytes_per_pixel=fields[6],
        src_row_pitch=fields[7],
        flags=fields[8],
        iosurface_id=fields[9],
        pass_id=fields[10],
        bo_handle=fields[11],
    )
    payload = raw[hdr_bytes:]
    expected = hdr.height * hdr.row_bytes
    if len(payload) != expected:
        raise ValueError(
            f"{path}: payload size mismatch: got {len(payload)} bytes, expected {expected} "
            f"({hdr.width}x{hdr.height}, row_bytes={hdr.row_bytes})"
        )
    if hdr.row_bytes < hdr.width * hdr.bytes_per_pixel:
        raise ValueError(
            f"{path}: row_bytes {hdr.row_bytes} < width*bpp ({hdr.width}*{hdr.bytes_per_pixel})"
        )
    return hdr, payload


def _tight_rows(payload: bytes, width: int, height: int, bpp: int, row_bytes: int) -> bytes:
    tight = width * bpp
    if row_bytes == tight:
        return payload
    out = bytearray(tight * height)
    mv = memoryview(payload)
    for y in range(height):
        src_off = y * row_bytes
        dst_off = y * tight
        out[dst_off : dst_off + tight] = mv[src_off : src_off + tight]
    return bytes(out)


def _linear_to_srgb_u8(v: float) -> int:
    if not math.isfinite(v) or v <= 0.0:
        return 0
    if v >= 1.0:
        return 255
    if v <= 0.0031308:
        s = v * 12.92
    else:
        s = 1.055 * (v ** (1.0 / 2.4)) - 0.055
    return max(0, min(255, int(round(s * 255.0))))


def _clamp_u8(v: float) -> int:
    if not math.isfinite(v) or v <= 0.0:
        return 0
    if v >= 1.0:
        return 255
    return int(round(v * 255.0))


def _decode_uf11(bits: int) -> float:
    exp = (bits >> 6) & 0x1F
    mant = bits & 0x3F
    if exp == 0:
        return math.ldexp(mant, -20)
    if exp == 31:
        return float("inf") if mant == 0 else float("nan")
    return math.ldexp(64 + mant, exp - 21)


def _decode_uf10(bits: int) -> float:
    exp = (bits >> 5) & 0x1F
    mant = bits & 0x1F
    if exp == 0:
        return math.ldexp(mant, -19)
    if exp == 31:
        return float("inf") if mant == 0 else float("nan")
    return math.ldexp(32 + mant, exp - 20)


def decode_pimg_to_image(
    hdr: PimgHeader,
    payload: bytes,
    *,
    srgb_float: bool = False,
    autorange_float: bool = True,
    flip_y: bool = False,
) -> tuple[Image.Image, dict[str, Any]]:
    w, h, bpp, fmt = hdr.width, hdr.height, hdr.bytes_per_pixel, hdr.metal_format
    tight = _tight_rows(payload, w, h, bpp, hdr.row_bytes)
    n_px = w * h
    meta: dict[str, Any] = {
        "sha256": hashlib.sha256(tight).hexdigest(),
        "payload_bytes": len(tight),
        "decode_note": "exact",
    }

    if fmt in (80, 81):  # BGRA8Unorm / BGRA8Unorm_sRGB
        img = Image.frombytes("RGBA", (w, h), tight, "raw", "BGRA")
    elif fmt in (70, 71):  # RGBA8Unorm / RGBA8Unorm_sRGB
        img = Image.frombytes("RGBA", (w, h), tight, "raw", "RGBA")
    elif fmt in (1, 10, 11, 13, 253):  # A8Unorm, R8Unorm, R8Unorm_sRGB, R8Uint, Stencil8
        gray = Image.frombytes("L", (w, h), tight)
        img = Image.merge("RGBA", (gray, gray, gray, Image.new("L", (w, h), 255)))
        if fmt == 1:
            meta["decode_note"] = "A8_as_grayscale"
    elif fmt == 12:  # R8Snorm
        vals = struct.unpack(f"<{n_px}b", tight)
        out = bytearray(n_px * 4)
        for i, v in enumerate(vals):
            u = max(0, min(255, int(round((v / 127.0) * 127.5 + 127.5))))
            o = i * 4
            out[o] = out[o + 1] = out[o + 2] = u
            out[o + 3] = 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
        meta["decode_note"] = "snorm_mapped_0_255"
    elif fmt in (30, 31, 33):  # RG8Unorm, RG8Unorm_sRGB, RG8Uint
        out = bytearray(n_px * 4)
        out[0::4] = tight[0::2]
        out[1::4] = tight[1::2]
        out[3::4] = b"\xff" * n_px
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt in (20, 23, 250):  # R16Unorm, R16Uint, Depth16Unorm
        vals = struct.unpack(f"<{n_px}H", tight)
        out = bytearray(n_px * 4)
        for i, v in enumerate(vals):
            u = v >> 8
            o = i * 4
            out[o] = out[o + 1] = out[o + 2] = u
            out[o + 3] = 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt in (60, 63):  # RG16Unorm, RG16Uint
        vals = struct.unpack(f"<{n_px * 2}H", tight)
        out = bytearray(n_px * 4)
        for i in range(n_px):
            o = i * 4
            out[o] = vals[i * 2] >> 8
            out[o + 1] = vals[i * 2 + 1] >> 8
            out[o + 3] = 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt in (110, 113):  # RGBA16Unorm, RGBA16Uint
        vals = struct.unpack(f"<{n_px * 4}H", tight)
        out = bytearray(n_px * 4)
        for i in range(n_px * 4):
            out[i] = vals[i] >> 8
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt in (25, 65, 115, 55, 105, 125, 252):
        # Floating-point formats: R16F(25), RG16F(65), RGBA16F(115), R32F(55), RG32F(105), RGBA32F(125), D32F(252)
        if fmt in (25, 65, 115):
            ch = {25: 1, 65: 2, 115: 4}[fmt]
            vals = struct.unpack(f"<{n_px * ch}e", tight)
        else:
            ch = {55: 1, 252: 1, 105: 2, 125: 4}[fmt]
            vals = struct.unpack(f"<{n_px * ch}f", tight)
        finite = [v for v in vals if math.isfinite(v)]
        vmin = min(finite) if finite else 0.0
        vmax = max(finite) if finite else 0.0
        meta["float_min"] = vmin
        meta["float_max"] = vmax
        use_autorange = autorange_float and ch <= 2 and (vmax > 1.5 or vmin < -0.5)
        span = (vmax - vmin) if (use_autorange and vmax > vmin) else 1.0
        conv_rgb = _linear_to_srgb_u8 if (srgb_float and ch == 4 and not use_autorange) else _clamp_u8
        if use_autorange:
            meta["decode_note"] = f"float_autorange[{vmin:.4g},{vmax:.4g}]"
        elif srgb_float and ch == 4:
            meta["decode_note"] = "float_srgb_oetf"
        else:
            meta["decode_note"] = "float_clamped_0_1"
        out = bytearray(n_px * 4)
        if ch == 4:
            for i in range(n_px):
                s = i * 4
                out[s] = conv_rgb(vals[s])
                out[s + 1] = conv_rgb(vals[s + 1])
                out[s + 2] = conv_rgb(vals[s + 2])
                out[s + 3] = _clamp_u8(vals[s + 3])
        elif ch == 2:
            for i in range(n_px):
                s = i * 2
                r = (vals[s] - vmin) / span if use_autorange else vals[s]
                g = (vals[s + 1] - vmin) / span if use_autorange else vals[s + 1]
                o = i * 4
                out[o] = _clamp_u8(r)
                out[o + 1] = _clamp_u8(g)
                out[o + 3] = 255
        else:
            for i in range(n_px):
                v = (vals[i] - vmin) / span if use_autorange else vals[i]
                u = _clamp_u8(v)
                o = i * 4
                out[o] = out[o + 1] = out[o + 2] = u
                out[o + 3] = 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt in (90, 94):  # RGB10A2Unorm / BGR10A2Unorm
        words = struct.unpack(f"<{n_px}I", tight)
        bgr = fmt == 94
        out = bytearray(n_px * 4)
        for i, word in enumerate(words):
            c0 = (word & 0x3FF) * 255 // 1023
            c1 = ((word >> 10) & 0x3FF) * 255 // 1023
            c2 = ((word >> 20) & 0x3FF) * 255 // 1023
            a = ((word >> 30) & 0x3) * 85
            o = i * 4
            out[o] = c2 if bgr else c0
            out[o + 1] = c1
            out[o + 2] = c0 if bgr else c2
            out[o + 3] = a
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt in (554, 555):  # BGR10_XR / BGR10_XR_sRGB
        words = struct.unpack(f"<{n_px}I", tight)
        out = bytearray(n_px * 4)
        for i, word in enumerate(words):
            b = ((word & 0x3FF) - 384) / 510.0
            g = (((word >> 10) & 0x3FF) - 384) / 510.0
            r = (((word >> 20) & 0x3FF) - 384) / 510.0
            o = i * 4
            out[o] = _clamp_u8(r)
            out[o + 1] = _clamp_u8(g)
            out[o + 2] = _clamp_u8(b)
            out[o + 3] = 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
        meta["decode_note"] = "xr10_clamped_0_1"
    elif fmt in (552, 553):  # BGRA10_XR / BGRA10_XR_sRGB
        lanes = struct.unpack(f"<{n_px * 4}H", tight)
        out = bytearray(n_px * 4)
        for i in range(n_px):
            s = i * 4
            b = (((lanes[s] >> 6) & 0x3FF) - 384) / 510.0
            g = (((lanes[s + 1] >> 6) & 0x3FF) - 384) / 510.0
            r = (((lanes[s + 2] >> 6) & 0x3FF) - 384) / 510.0
            a = (((lanes[s + 3] >> 6) & 0x3FF) - 384) / 510.0
            out[s] = _clamp_u8(r)
            out[s + 1] = _clamp_u8(g)
            out[s + 2] = _clamp_u8(b)
            out[s + 3] = _clamp_u8(a)
        img = Image.frombytes("RGBA", (w, h), bytes(out))
        meta["decode_note"] = "xr10_clamped_0_1"
    elif fmt == 92:  # RG11B10Float
        words = struct.unpack(f"<{n_px}I", tight)
        out = bytearray(n_px * 4)
        for i, word in enumerate(words):
            r = _decode_uf11(word & 0x7FF)
            g = _decode_uf11((word >> 11) & 0x7FF)
            b = _decode_uf10((word >> 22) & 0x3FF)
            o = i * 4
            out[o] = _clamp_u8(r)
            out[o + 1] = _clamp_u8(g)
            out[o + 2] = _clamp_u8(b)
            out[o + 3] = 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt == 40:  # B5G6R5Unorm
        words = struct.unpack(f"<{n_px}H", tight)
        out = bytearray(n_px * 4)
        for i, word in enumerate(words):
            b = (word & 0x1F) * 255 // 31
            g = ((word >> 5) & 0x3F) * 255 // 63
            r = ((word >> 11) & 0x1F) * 255 // 31
            o = i * 4
            out[o] = r
            out[o + 1] = g
            out[o + 2] = b
            out[o + 3] = 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    elif fmt in (41, 42, 43):  # A1BGR5, ABGR4, BGR5A1
        words = struct.unpack(f"<{n_px}H", tight)
        out = bytearray(n_px * 4)
        for i, word in enumerate(words):
            if fmt == 42:
                a = (word & 0xF) * 17
                b = ((word >> 4) & 0xF) * 17
                g = ((word >> 8) & 0xF) * 17
                r = ((word >> 12) & 0xF) * 17
            elif fmt == 41:
                a = (word & 0x1) * 255
                b = ((word >> 1) & 0x1F) * 255 // 31
                g = ((word >> 6) & 0x1F) * 255 // 31
                r = ((word >> 11) & 0x1F) * 255 // 31
            else:
                b = (word & 0x1F) * 255 // 31
                g = ((word >> 5) & 0x1F) * 255 // 31
                r = ((word >> 10) & 0x1F) * 255 // 31
                a = ((word >> 15) & 0x1) * 255
            o = i * 4
            out[o] = r
            out[o + 1] = g
            out[o + 2] = b
            out[o + 3] = a
        img = Image.frombytes("RGBA", (w, h), bytes(out))
    else:
        # Generic fallback: view first up-to-4 bytes of each pixel.
        out = bytearray(n_px * 4)
        for i in range(n_px):
            base = i * bpp
            o = i * 4
            out[o] = tight[base]
            out[o + 1] = tight[base + 1] if bpp > 1 else tight[base]
            out[o + 2] = tight[base + 2] if bpp > 2 else tight[base]
            out[o + 3] = tight[base + 3] if bpp > 3 else 255
        img = Image.frombytes("RGBA", (w, h), bytes(out))
        meta["decode_note"] = f"fallback_raw_bpp{bpp}"

    if flip_y:
        img = img.transpose(Image.Transpose.FLIP_TOP_BOTTOM)

    # Pixel occupancy statistics (non-zero raw bytes).
    nonzero_bytes = len(tight) - tight.count(0)
    meta["nonzero_byte_pct"] = round(100.0 * nonzero_bytes / len(tight), 3) if tight else 0.0
    return img, meta


def _parse_rect(value: str) -> tuple[int, int, int, int] | None:
    parts = value.split(",")
    if len(parts) != 4:
        return None
    try:
        return (int(parts[0]), int(parts[1]), int(parts[2]), int(parts[3]))
    except ValueError:
        return None


def _parse_textures(value: str) -> list[BoundTextureRecord]:
    if not value or value == "none":
        return []
    out: list[BoundTextureRecord] = []
    for item in value.split(","):
        # slot:id:WxH:fmtName(id):layout:pitch=P:file=<fname>
        parts = item.split(":", 6)
        if len(parts) < 7:
            continue
        pitch = 0
        if parts[5].startswith("pitch="):
            try:
                pitch = int(parts[5].split("=", 1)[1])
            except ValueError:
                pitch = 0
        fname = parts[6][5:] if parts[6].startswith("file=") else parts[6]
        out.append(
            BoundTextureRecord(
                slot=parts[0],
                tex_id=parts[1],
                size=parts[2],
                fmt=parts[3],
                layout=parts[4],
                pitch=pitch,
                file=fname,
            )
        )
    return out


def parse_manifests(capture_dir: pathlib.Path) -> tuple[list[PassRecord], list[str]]:
    passes: list[PassRecord] = []
    notes: list[str] = []
    manifest_files = sorted(
        list(capture_dir.glob("passes-*.txt"))
        + ([capture_dir / "passes.txt"] if (capture_dir / "passes.txt").is_file() else [])
    )
    for mpath in manifest_files:
        for raw_line in mpath.read_text(errors="replace").splitlines():
            line = raw_line.strip()
            if not line:
                continue
            if line.startswith("#"):
                notes.append(f"{mpath.name}: {line}")
                continue
            kv: dict[str, str] = {}
            for tok in line.split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    kv[k] = v
            if "pass" not in kv:
                continue
            w, h = 0, 0
            if "x" in kv.get("size", ""):
                try:
                    ws, hs = kv["size"].split("x", 1)
                    w, h = int(ws), int(hs)
                except ValueError:
                    pass
            rec = PassRecord(
                manifest_file=mpath.name,
                pass_id=int(kv.get("pass", "0")),
                pid=int(kv.get("pid", "0")),
                proc=kv.get("proc", ""),
                cap=int(kv.get("cap", "0")),
                time=kv.get("time", ""),
                mode=kv.get("mode", ""),
                width=w,
                height=h,
                fmt=kv.get("format", ""),
                load=kv.get("load", ""),
                store=kv.get("store", ""),
                damage=_parse_rect(kv.get("damage", "")),
                render_area=kv.get("render_area", ""),
                scissor=_parse_rect(kv.get("scissor", "")),
                scissors_n=int(kv.get("scissors_n", "0")),
                vp_union=kv.get("vp_union", ""),
                draws=int(kv.get("draws", "0")),
                color0_id=kv.get("color0_id", ""),
                color0_layout=kv.get("color0_layout", ""),
                color0_pitch=int(kv.get("color0_pitch", "0")),
                color0_file=kv.get("color0_file", ""),
                pipelines=kv.get("pipelines", ""),
                textures=_parse_textures(kv.get("textures", "")),
            )
            passes.append(rec)
    passes.sort(key=lambda r: (r.time, r.pid, r.cap, r.pass_id))
    return passes, notes


def _checkerboard(w: int, h: int, cell: int = 8) -> Image.Image:
    # Build a small tile and repeat for speed.
    tile = Image.new("RGBA", (cell * 2, cell * 2), (56, 56, 62, 255))
    d = ImageDraw.Draw(tile)
    d.rectangle([cell, 0, cell * 2 - 1, cell - 1], fill=(78, 78, 86, 255))
    d.rectangle([0, cell, cell - 1, cell * 2 - 1], fill=(78, 78, 86, 255))
    bg = Image.new("RGBA", (w, h))
    for y in range(0, h, cell * 2):
        for x in range(0, w, cell * 2):
            bg.paste(tile, (x, y))
    return bg


def _make_tile(
    img: Image.Image | None,
    lines: list[str],
    thumb_w: int,
    thumb_h: int,
    *,
    scissor: tuple[int, int, int, int] | None = None,
    src_size: tuple[int, int] | None = None,
    draw_scissor_box: bool = True,
) -> Image.Image:
    font = ImageFont.load_default()
    line_h = 13
    pad = 8
    caption_h = pad + len(lines) * line_h + 6
    tile_w = thumb_w + pad * 2
    tile_h = thumb_h + caption_h + pad
    tile = Image.new("RGBA", (tile_w, tile_h), (24, 26, 32, 255))
    draw = ImageDraw.Draw(tile)
    draw.rectangle([0, 0, tile_w - 1, tile_h - 1], outline=(70, 74, 88, 255), width=1)

    if img is not None and img.width > 0 and img.height > 0:
        scale = min(thumb_w / img.width, thumb_h / img.height)
        nw = max(1, int(round(img.width * scale)))
        nh = max(1, int(round(img.height * scale)))
        resized = img.resize((nw, nh), Image.Resampling.BILINEAR)
        ox = pad + (thumb_w - nw) // 2
        oy = pad + (thumb_h - nh) // 2
        bg = _checkerboard(nw, nh)
        comp = Image.alpha_composite(bg, resized.convert("RGBA"))
        tile.paste(comp, (ox, oy))
        draw.rectangle([ox, oy, ox + nw - 1, oy + nh - 1], outline=(110, 115, 130, 255), width=1)
        if draw_scissor_box and scissor and src_size and src_size[0] > 0 and src_size[1] > 0:
            sx, sy, sw, sh = scissor
            if not (sx == 0 and sy == 0 and sw == src_size[0] and sh == src_size[1]):
                rx0 = ox + int(round(sx * scale))
                ry0 = oy + int(round(sy * scale))
                rx1 = ox + int(round((sx + sw) * scale)) - 1
                ry1 = oy + int(round((sy + sh) * scale)) - 1
                rx1 = max(rx0, min(ox + nw - 1, rx1))
                ry1 = max(ry0, min(oy + nh - 1, ry1))
                draw.rectangle([rx0, ry0, rx1, ry1], outline=(255, 80, 60, 255), width=2)
    else:
        draw.rectangle([pad, pad, pad + thumb_w - 1, pad + thumb_h - 1], fill=(38, 34, 42, 255), outline=(120, 70, 70, 255))
        draw.text((pad + 12, pad + thumb_h // 2 - 6), "(no image)", fill=(200, 140, 140, 255), font=font)

    ty = pad + thumb_h + 6
    max_chars = max(16, (thumb_w // 6))
    for i, text in enumerate(lines):
        if len(text) > max_chars:
            text = text[: max_chars - 3] + "..."
        color = (240, 242, 248, 255) if i == 0 else (182, 190, 208, 255)
        draw.text((pad, ty + i * line_h), text, fill=color, font=font)
    return tile


def build_contact_sheet(
    tiles: list[Image.Image],
    title: str,
    cols: int,
) -> Image.Image | None:
    if not tiles:
        return None
    cols = max(1, min(cols, len(tiles)))
    rows = math.ceil(len(tiles) / cols)
    tw, th = tiles[0].width, tiles[0].height
    gap = 10
    header_h = 34
    sheet_w = gap + cols * (tw + gap)
    sheet_h = header_h + gap + rows * (th + gap)
    sheet = Image.new("RGBA", (sheet_w, sheet_h), (14, 16, 20, 255))
    draw = ImageDraw.Draw(sheet)
    draw.text((gap, 10), title, fill=(245, 245, 250, 255), font=ImageFont.load_default())
    for idx, tile in enumerate(tiles):
        r, c = divmod(idx, cols)
        sheet.paste(tile, (gap + c * (tw + gap), header_h + gap + r * (th + gap)))
    return sheet


def _combine_sheets(sheets: list[Image.Image]) -> Image.Image | None:
    valid = [s for s in sheets if s is not None]
    if not valid:
        return None
    if len(valid) == 1:
        return valid[0]
    w = max(s.width for s in valid)
    h = sum(s.height for s in valid) + 12 * (len(valid) - 1)
    out = Image.new("RGBA", (w, h), (14, 16, 20, 255))
    y = 0
    for s in valid:
        out.paste(s, (0, y))
        y += s.height + 12
    return out


def analyze_anomalies(
    passes: list[PassRecord],
    decoded: dict[str, tuple[PimgHeader, dict[str, Any]]],
) -> list[str]:
    findings: list[str] = []
    # Check non-64B-aligned linear row pitches and cross-process IOSurface handoffs.
    iosurf_roles: dict[int, list[str]] = {}
    for fname, (hdr, _) in sorted(decoded.items()):
        tight = hdr.width * hdr.bytes_per_pixel
        aligned64 = (tight + 63) & ~63
        if hdr.layout_name == "linear" and hdr.src_row_pitch and (hdr.src_row_pitch % 64 != 0):
            findings.append(
                f"UNALIGNED_PITCH {fname}: {hdr.width}x{hdr.height} {hdr.format_name} "
                f"bpp={hdr.bytes_per_pixel} src_row_pitch={hdr.src_row_pitch} "
                f"(tight={tight}, align64={aligned64}, mod64={hdr.src_row_pitch % 64})"
            )
        if hdr.iosurface_id:
            role = "tex" if hdr.is_sampled else "color0"
            iosurf_roles.setdefault(hdr.iosurface_id, []).append(
                f"{role}:{fname}:{hdr.width}x{hdr.height}:{hdr.format_name}:{hdr.layout_name}:pitch={hdr.src_row_pitch}"
            )
    for sid, entries in sorted(iosurf_roles.items()):
        if len(entries) > 1:
            findings.append(f"SHARED_IOSURFACE iosurf{sid}: " + " | ".join(entries))
    return findings


def decode_capture_dir(
    capture_dir: pathlib.Path,
    out_dir: pathlib.Path,
    *,
    cols: int = 4,
    thumb_w: int = 420,
    thumb_h: int = 240,
    draw_scissor_box: bool = True,
    alpha_png: bool = False,
    srgb_float: bool = False,
    autorange_float: bool = True,
    flip_y: bool = False,
    filter_proc: str = "",
    filter_pipeline: str = "",
) -> dict[str, Any]:
    png_dir = out_dir / "png"
    png_dir.mkdir(parents=True, exist_ok=True)

    passes, manifest_notes = parse_manifests(capture_dir)
    if filter_proc:
        passes = [p for p in passes if filter_proc.lower() in p.proc.lower()]
    if filter_pipeline:
        passes = [p for p in passes if filter_pipeline.lower() in p.pipelines.lower()]

    pimg_files = sorted(capture_dir.glob("*.pimg"))
    decoded_images: dict[str, Image.Image] = {}
    decoded_meta: dict[str, tuple[PimgHeader, dict[str, Any]]] = {}
    decode_errors: list[str] = []

    for pimg_path in pimg_files:
        try:
            hdr, payload = read_pimg(pimg_path)
            img, meta = decode_pimg_to_image(
                hdr,
                payload,
                srgb_float=srgb_float,
                autorange_float=autorange_float,
                flip_y=flip_y,
            )
            png_path = png_dir / (pimg_path.stem + ".png")
            img.save(png_path)
            meta["png"] = str(png_path)
            if alpha_png:
                a_img = img.getchannel("A")
                a_path = png_dir / (pimg_path.stem + "_alpha.png")
                a_img.save(a_path)
                rgb_img = img.convert("RGB")
                rgb_path = png_dir / (pimg_path.stem + "_rgb.png")
                rgb_img.save(rgb_path)
                meta["alpha_png"] = str(a_path)
                meta["rgb_png"] = str(rgb_path)
            decoded_images[pimg_path.name] = img
            decoded_meta[pimg_path.name] = (hdr, meta)
        except Exception as exc:  # noqa: BLE001
            decode_errors.append(f"{pimg_path.name}: {exc}")

    # Build pass tiles (from manifest if present, else standalone color0 .pimg files).
    pass_tiles: list[Image.Image] = []
    seen_color0_files: set[str] = set()
    for p in passes:
        img = decoded_images.get(p.color0_file)
        if p.color0_file in decoded_images:
            seen_color0_files.add(p.color0_file)
        sc = p.scissor or p.damage
        sc_str = f"{sc[0]},{sc[1]} {sc[2]}x{sc[3]}" if sc else "full"
        lines = [
            f"pass={p.pass_id} {p.proc}[{p.pid}] {p.width}x{p.height} {p.fmt}",
            f"{p.mode} load={p.load} store={p.store} {p.color0_layout} pitch={p.color0_pitch} id={p.color0_id}",
            f"sc={sc_str} (n={p.scissors_n}) draws={p.draws} tex={len(p.textures)}",
            f"pipes: {p.pipelines}",
        ]
        pass_tiles.append(
            _make_tile(
                img,
                lines,
                thumb_w,
                thumb_h,
                scissor=sc,
                src_size=(p.width, p.height),
                draw_scissor_box=draw_scissor_box,
            )
        )

    for fname, (hdr, meta) in sorted(decoded_meta.items()):
        if not hdr.is_sampled and fname not in seen_color0_files:
            lines = [
                f"{fname}",
                f"pass={hdr.pass_id} {hdr.width}x{hdr.height} {hdr.format_name} {hdr.layout_name} pitch={hdr.src_row_pitch}",
                f"id={hdr.surface_id} nz={meta['nonzero_byte_pct']}% {meta['decode_note']}",
            ]
            pass_tiles.append(_make_tile(decoded_images[fname], lines, thumb_w, thumb_h))

    tex_tiles: list[Image.Image] = []
    for fname, (hdr, meta) in sorted(decoded_meta.items()):
        if hdr.is_sampled:
            tag = " pre-pass" if hdr.is_pre_pass else ""
            lines = [
                f"TEX {hdr.surface_id} {hdr.width}x{hdr.height} {hdr.format_name}",
                f"{hdr.layout_name} pitch={hdr.src_row_pitch} first_pass={hdr.pass_id}{tag}",
                f"nz={meta['nonzero_byte_pct']}% {meta['decode_note']} file={fname}",
            ]
            tex_tiles.append(_make_tile(decoded_images[fname], lines, thumb_w, thumb_h))

    sheets_written: list[str] = []
    pass_sheet = build_contact_sheet(
        pass_tiles,
        f"Passes ({len(pass_tiles)}) — {capture_dir.name} [red box = partial scissor/damage]",
        cols,
    )
    tex_sheet = build_contact_sheet(
        tex_tiles,
        f"Sampled Textures ({len(tex_tiles)}, written once each) — {capture_dir.name}",
        cols,
    )
    if pass_sheet is not None:
        p_out = out_dir / "contact_sheet_passes.png"
        pass_sheet.save(p_out)
        sheets_written.append(str(p_out))
    if tex_sheet is not None:
        t_out = out_dir / "contact_sheet_textures.png"
        tex_sheet.save(t_out)
        sheets_written.append(str(t_out))
    combined = _combine_sheets([s for s in (pass_sheet, tex_sheet) if s is not None])
    if combined is not None:
        c_out = out_dir / "contact_sheet.png"
        combined.save(c_out)
        sheets_written.append(str(c_out))

    anomalies = analyze_anomalies(passes, decoded_meta)
    summary = {
        "capture_dir": str(capture_dir),
        "out_dir": str(out_dir),
        "manifest_passes": len(passes),
        "decoded_pimg": len(decoded_meta),
        "color0_pimg": sum(1 for h, _ in decoded_meta.values() if not h.is_sampled),
        "texture_pimg": sum(1 for h, _ in decoded_meta.values() if h.is_sampled),
        "decode_errors": decode_errors,
        "manifest_notes": manifest_notes,
        "anomalies": anomalies,
        "contact_sheets": sheets_written,
        "passes": [asdict(p) for p in passes],
        "images": {
            fname: {**asdict(hdr), "format_name": hdr.format_name, "layout": hdr.layout_name, **meta}
            for fname, (hdr, meta) in sorted(decoded_meta.items())
        },
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")

    # Human-readable summary.txt
    txt_lines = [
        f"capture_dir: {capture_dir}",
        f"decoded_pimg: {summary['decoded_pimg']} (color0={summary['color0_pimg']}, textures={summary['texture_pimg']})",
        f"manifest_passes: {summary['manifest_passes']}",
        f"decode_errors: {len(decode_errors)}",
    ]
    if manifest_notes:
        txt_lines.append("")
        txt_lines.append("Manifest Notes:")
        txt_lines.extend(f"  {n}" for n in manifest_notes)
    if anomalies:
        txt_lines.append("")
        txt_lines.append("Pitch / Cross-Process IOSurface Highlights:")
        txt_lines.extend(f"  {a}" for a in anomalies)
    if passes:
        txt_lines.append("")
        txt_lines.append("Passes:")
        for p in passes:
            sc = f"{p.scissor[0]},{p.scissor[1]},{p.scissor[2]},{p.scissor[3]}" if p.scissor else "none"
            tex_summary = ", ".join(
                f"{t.slot}:{t.tex_id}:{t.size}:{t.fmt}:{t.layout}:p={t.pitch}->{t.file}" for t in p.textures
            ) or "none"
            txt_lines.append(
                f"  pass={p.pass_id} proc={p.proc}[{p.pid}] {p.width}x{p.height} {p.fmt} "
                f"{p.mode} load={p.load} store={p.store} sc={sc} "
                f"c0={p.color0_id}({p.color0_layout},p={p.color0_pitch})->{p.color0_file} "
                f"pipes={p.pipelines} tex=[{tex_summary}]"
            )
    if decode_errors:
        txt_lines.append("")
        txt_lines.append("Decode Errors:")
        txt_lines.extend(f"  {e}" for e in decode_errors)
    (out_dir / "summary.txt").write_text("\n".join(txt_lines) + "\n")
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("capture_dir", type=pathlib.Path, help="Folder fetched from /var/tmp/piano-direct-images/")
    ap.add_argument("--out", type=pathlib.Path, default=None, help="Output folder (default: <capture_dir>/decoded)")
    ap.add_argument("--cols", type=int, default=4, help="Contact sheet columns (default: 4)")
    ap.add_argument("--thumb-w", type=int, default=420, help="Thumbnail width in px (default: 420)")
    ap.add_argument("--thumb-h", type=int, default=240, help="Thumbnail height in px (default: 240)")
    ap.add_argument("--no-scissor-box", action="store_true", help="Disable red partial-scissor overlay box")
    ap.add_argument("--alpha-png", action="store_true", help="Also export *_alpha.png and *_rgb.png")
    ap.add_argument("--srgb-float", action="store_true", help="Apply sRGB OETF to RGBA16F/RGBA32F images")
    ap.add_argument("--no-autorange", action="store_true", help="Disable auto-range on out-of-[0,1] R/RG float textures")
    ap.add_argument("--flip-y", action="store_true", help="Flip decoded images vertically")
    ap.add_argument("--filter-proc", default="", help="Only include passes matching process substring")
    ap.add_argument("--filter-pipeline", default="", help="Only include passes matching pipeline substring")
    args = ap.parse_args()

    if not args.capture_dir.is_dir():
        sys.exit(f"ERROR: capture directory not found: {args.capture_dir}")
    out_dir = args.out or (args.capture_dir / "decoded")
    summary = decode_capture_dir(
        args.capture_dir,
        out_dir,
        cols=args.cols,
        thumb_w=args.thumb_w,
        thumb_h=args.thumb_h,
        draw_scissor_box=not args.no_scissor_box,
        alpha_png=args.alpha_png,
        srgb_float=args.srgb_float,
        autorange_float=not args.no_autorange,
        flip_y=args.flip_y,
        filter_proc=args.filter_proc,
        filter_pipeline=args.filter_pipeline,
    )
    print(
        f"DECODED {summary['decoded_pimg']} images "
        f"(color0={summary['color0_pimg']}, textures={summary['texture_pimg']}) "
        f"from {summary['manifest_passes']} manifest passes -> {out_dir}"
    )
    for sheet in summary["contact_sheets"]:
        print(f"SHEET   {sheet}")
    for note in summary["manifest_notes"]:
        print(f"NOTE    {note}")
    for anom in summary["anomalies"]:
        print(f"HINT    {anom}")
    if summary["decode_errors"]:
        for err in summary["decode_errors"]:
            print(f"ERROR   {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
