#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic AppIcon.icns generator for PianoCamera.app.

Matches PianoMonitor's macOS rounded-squircle dark-slate aesthetic (make-icon.py:
824-pt body with 185-pt corner radius on a 1024-pt canvas, slate gradient
#3A4560 -> #1B2133, soft drop shadow, #5EE0C8 accent) with a precision camera
lens graphic. Uses only the Python standard library (zlib/struct/math) so builds
produce byte-identical icns payloads across hosts without Pillow or ImageIO drift.
"""
import functools
import math
from pathlib import Path
import struct
import zlib

TOP = (0x3A, 0x45, 0x60)
BOTTOM = (0x1B, 0x21, 0x33)
ACCENT = (0x5E, 0xE0, 0xC8)
TYPES = (
    ("icp4", 16), ("icp5", 32), ("icp6", 64), ("ic07", 128), ("ic08", 256),
    ("ic09", 512), ("ic10", 1024), ("ic11", 32), ("ic12", 64), ("ic13", 256), ("ic14", 512),
)


def _clamp01(v):
    return 0.0 if v <= 0.0 else (1.0 if v >= 1.0 else v)


def _blend(dst_r, dst_g, dst_b, dst_a, src_r, src_g, src_b, src_a):
    if src_a <= 0.0:
        return dst_r, dst_g, dst_b, dst_a
    if src_a >= 1.0 or dst_a <= 0.0:
        return src_r, src_g, src_b, src_a + dst_a * (1.0 - src_a)
    inv = 1.0 - src_a
    out_a = src_a + dst_a * inv
    w_dst = (dst_a * inv) / out_a
    w_src = src_a / out_a
    return (
        dst_r * w_dst + src_r * w_src,
        dst_g * w_dst + src_g * w_src,
        dst_b * w_dst + src_b * w_src,
        out_a,
    )


def _rounded_box_sdf(x, y, half, radius):
    qx = abs(x) - (half - radius)
    qy = abs(y) - (half - radius)
    ox = qx if qx > 0.0 else 0.0
    oy = qy if qy > 0.0 else 0.0
    outside = math.hypot(ox, oy)
    inside = min(max(qx, qy), 0.0)
    return outside + inside - radius


def _png_rgba(px, raw_rows):
    def chunk(kind, payload):
        body = kind + payload
        return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", px, px, 8, 6, 0, 0, 0)
    idat = zlib.compress(raw_rows, 9)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def _render_rgba(px):
    """Analytical SDF rasterizer at resolution px (16..256) in normalized 1024-pt space."""
    scale = 1024.0 / px
    aa = max(scale, 1.0)
    inv_aa = 1.0 / aa
    half_body = 412.0
    radius = 185.0
    rows = bytearray()

    for py in range(px):
        cy = (py + 0.5) * scale - 512.0
        t_grad = _clamp01(((py + 0.5) * scale - 100.0) / 824.0)
        bg_r = TOP[0] + (BOTTOM[0] - TOP[0]) * t_grad
        bg_g = TOP[1] + (BOTTOM[1] - TOP[1]) * t_grad
        bg_b = TOP[2] + (BOTTOM[2] - TOP[2]) * t_grad
        rows.append(0)  # PNG filter type None

        for px_x in range(px):
            cx = (px_x + 0.5) * scale - 512.0
            r = g = b = a = 0.0

            # Drop shadow (offset +10 pt down, soft 20-pt falloff)
            sd_shadow = _rounded_box_sdf(cx, cy - 10.0, half_body, radius)
            if sd_shadow < 22.0:
                sh_a = 0.30 * _clamp01(1.0 - max(sd_shadow, 0.0) / 22.0)
                r, g, b, a = _blend(r, g, b, a, 0.0, 0.0, 0.0, sh_a)

            # Squircle body
            sd_body = _rounded_box_sdf(cx, cy, half_body, radius)
            body_cov = _clamp01(0.5 - sd_body * inv_aa)
            if body_cov > 0.0:
                r, g, b, a = _blend(r, g, b, a, bg_r, bg_g, bg_b, body_cov)

                # Radial distance from optical center (512, 520 -> offset +8 pt)
                ly = cy - 8.0
                dist = math.hypot(cx, ly)

                # Outer brushed silver/white lens bezel (r = 216..272)
                if dist < 272.0 + aa:
                    outer_cov = _clamp01(0.5 - (dist - 272.0) * inv_aa)
                    r, g, b, a = _blend(r, g, b, a, 244.0, 248.0, 255.0, 0.92 * outer_cov * body_cov)

                # Dark anodized inner lens barrel (r <= 224)
                if dist < 224.0 + aa:
                    barrel_cov = _clamp01(0.5 - (dist - 224.0) * inv_aa)
                    r, g, b, a = _blend(r, g, b, a, 16.0, 22.0, 34.0, barrel_cov * body_cov)

                # Signature PianoMonitor mint-teal aperture ring (r = 166..192)
                ring_sd = abs(dist - 179.0) - 13.0
                if ring_sd < aa:
                    ring_cov = _clamp01(0.5 - ring_sd * inv_aa)
                    r, g, b, a = _blend(r, g, b, a, ACCENT[0], ACCENT[1], ACCENT[2], ring_cov * body_cov)

                # Multi-coated sapphire optical lens core (r <= 148)
                if dist < 148.0 + aa:
                    glass_cov = _clamp01(0.5 - (dist - 148.0) * inv_aa)
                    gt = _clamp01(dist / 148.0)
                    gr = 38.0 * (1.0 - gt) + 11.0 * gt
                    gg = 112.0 * (1.0 - gt) + 24.0 * gt
                    gb = 148.0 * (1.0 - gt) + 46.0 * gt
                    r, g, b, a = _blend(r, g, b, a, gr, gg, gb, glass_cov * body_cov)

                    # Inner pupil (r <= 62)
                    if dist < 62.0 + aa:
                        pupil_cov = _clamp01(0.5 - (dist - 62.0) * inv_aa)
                        r, g, b, a = _blend(r, g, b, a, 8.0, 14.0, 26.0, 0.85 * pupil_cov * body_cov)

                    # Upper-left specular highlight
                    hi_d = math.hypot(cx + 50.0, ly + 50.0)
                    if hi_d < 36.0 + aa:
                        hi_cov = _clamp01(0.5 - (hi_d - 36.0) * inv_aa)
                        r, g, b, a = _blend(r, g, b, a, 255.0, 255.0, 255.0, 0.78 * hi_cov * glass_cov * body_cov)

                    # Lower-right teal coating glint
                    gl_d = math.hypot(cx - 54.0, ly - 54.0)
                    if gl_d < 18.0 + aa:
                        gl_cov = _clamp01(0.5 - (gl_d - 18.0) * inv_aa)
                        r, g, b, a = _blend(r, g, b, a, ACCENT[0], ACCENT[1], ACCENT[2], 0.62 * gl_cov * glass_cov * body_cov)

                # Active camera indicator dot at top-right of squircle
                dot_d = math.hypot(cx - 248.0, cy + 248.0)
                if dot_d < 22.0 + aa:
                    dot_cov = _clamp01(0.5 - (dot_d - 22.0) * inv_aa)
                    r, g, b, a = _blend(r, g, b, a, ACCENT[0], ACCENT[1], ACCENT[2], dot_cov * body_cov)

            rows.extend((int(r + 0.5), int(g + 0.5), int(b + 0.5), int(a * 255.0 + 0.5)))

    return bytes(rows)


def _upscale_2x(px, src_rows):
    """Exact 2x nearest/bilinear row expansion for 512/1024 icns slots from a crisp 256 master."""
    stride = 1 + px * 4
    dst_px = px * 2
    out = bytearray()
    for y in range(px):
        row_off = y * stride + 1
        next_off = min(y + 1, px - 1) * stride + 1
        top_row = bytearray([0])
        bot_row = bytearray([0])
        for x in range(px):
            i0 = row_off + x * 4
            i1 = row_off + min(x + 1, px - 1) * 4
            j0 = next_off + x * 4
            j1 = next_off + min(x + 1, px - 1) * 4
            c00 = src_rows[i0:i0 + 4]
            c10 = bytes((a + b + 1) >> 1 for a, b in zip(c00, src_rows[i1:i1 + 4]))
            c01 = bytes((a + b + 1) >> 1 for a, b in zip(c00, src_rows[j0:j0 + 4]))
            c11 = bytes((a + b + c + d + 2) >> 2 for a, b, c, d in zip(
                c00, src_rows[i1:i1 + 4], src_rows[j0:j0 + 4], src_rows[j1:j1 + 4]))
            top_row.extend(c00)
            top_row.extend(c10)
            bot_row.extend(c01)
            bot_row.extend(c11)
        assert len(top_row) == 1 + dst_px * 4
        out.extend(top_row)
        out.extend(bot_row)
    return bytes(out)


@functools.lru_cache(maxsize=1)
def build_icns():
    """Return deterministic AppIcon.icns bytes with all standard 1x/2x macOS icon slots."""
    raw = {px: _render_rgba(px) for px in (16, 32, 64, 128, 256)}
    raw[512] = _upscale_2x(256, raw[256])
    raw[1024] = _upscale_2x(512, raw[512])
    pngs = {px: _png_rgba(px, data) for px, data in raw.items()}
    chunks = b"".join(
        kind.encode("ascii") + struct.pack(">I", len(pngs[px]) + 8) + pngs[px]
        for kind, px in TYPES
    )
    return b"icns" + struct.pack(">I", len(chunks) + 8) + chunks


if __name__ == "__main__":
    import sys
    target = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent / "AppIcon.icns"
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(build_icns())
