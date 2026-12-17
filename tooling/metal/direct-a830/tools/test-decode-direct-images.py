#!/usr/bin/env python3
"""Unit tests for tooling/metal/direct-a830/tools/decode-direct-images.py."""

from __future__ import annotations

import importlib.util
import json
import pathlib
import struct
import sys
import tempfile

from PIL import Image

TOOLS_DIR = pathlib.Path(__file__).resolve().parent
DECODER_PATH = TOOLS_DIR / "decode-direct-images.py"


def load_decoder():
    spec = importlib.util.spec_from_file_location("decode_direct_images", DECODER_PATH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["decode_direct_images"] = mod
    spec.loader.exec_module(mod)
    return mod


def write_pimg(
    path: pathlib.Path,
    width: int,
    height: int,
    metal_format: int,
    bpp: int,
    payload: bytes,
    *,
    row_bytes: int | None = None,
    src_row_pitch: int | None = None,
    flags: int = 0,
    iosurface_id: int = 0,
    pass_id: int = 1,
    bo_handle: int = 1,
) -> None:
    rb = row_bytes if row_bytes is not None else width * bpp
    sp = src_row_pitch if src_row_pitch is not None else rb
    hdr = struct.pack(
        "<8sIIIIIIIIQQQ",
        b"PIMG0001",
        64,
        width,
        height,
        rb,
        metal_format,
        bpp,
        sp,
        flags,
        iosurface_id,
        pass_id,
        bo_handle,
    )
    assert len(hdr) == 64
    path.write_bytes(hdr + payload)


def pixels_rgba(img: Image.Image) -> list[tuple[int, int, int, int]]:
    raw = img.tobytes()
    return [tuple(raw[i : i + 4]) for i in range(0, len(raw), 4)]


def test_formats(dec) -> None:
    with tempfile.TemporaryDirectory(prefix="piano-decode-fmt-") as tmp:
        d = pathlib.Path(tmp)

        # 1. BGRA8Unorm (80): verify exact B,G,R,A -> R,G,B,A swap.
        bgra = bytes([10, 20, 30, 255, 200, 150, 100, 128])
        p = d / "bgra.pimg"
        write_pimg(p, 2, 1, 80, 4, bgra)
        hdr, payload = dec.read_pimg(p)
        img, meta = dec.decode_pimg_to_image(hdr, payload)
        assert pixels_rgba(img) == [(30, 20, 10, 255), (100, 150, 200, 128)], pixels_rgba(img)
        assert meta["decode_note"] == "exact"

        # 2. RGBA8Unorm (70) with padded row_bytes.
        row0 = bytes([1, 2, 3, 255, 4, 5, 6, 200, 0xAA, 0xBB, 0xCC, 0xDD])
        row1 = bytes([7, 8, 9, 100, 10, 11, 12, 50, 0xEE, 0xFF, 0x11, 0x22])
        p = d / "rgba_padded.pimg"
        write_pimg(p, 2, 2, 70, 4, row0 + row1, row_bytes=12)
        hdr, payload = dec.read_pimg(p)
        img, _ = dec.decode_pimg_to_image(hdr, payload)
        assert pixels_rgba(img) == [
            (1, 2, 3, 255),
            (4, 5, 6, 200),
            (7, 8, 9, 100),
            (10, 11, 12, 50),
        ]

        # 3. A8Unorm (1): rendered as visible grayscale.
        p = d / "a8.pimg"
        write_pimg(p, 3, 1, 1, 1, bytes([0, 128, 255]))
        hdr, payload = dec.read_pimg(p)
        img, meta = dec.decode_pimg_to_image(hdr, payload)
        assert pixels_rgba(img) == [(0, 0, 0, 255), (128, 128, 128, 255), (255, 255, 255, 255)]
        assert meta["decode_note"] == "A8_as_grayscale"

        # 4. RGBA16Float (115): linear clamp and sRGB OETF.
        f16 = struct.pack("<8e", 0.0, 0.5, 1.0, 1.0, 0.25, 0.75, 0.0, 0.5)
        p = d / "rgba16f.pimg"
        write_pimg(p, 2, 1, 115, 8, f16)
        hdr, payload = dec.read_pimg(p)
        img_lin, _ = dec.decode_pimg_to_image(hdr, payload, srgb_float=False)
        assert pixels_rgba(img_lin) == [(0, 128, 255, 255), (64, 191, 0, 128)]
        img_srgb, meta_srgb = dec.decode_pimg_to_image(hdr, payload, srgb_float=True)
        px0 = img_srgb.getpixel((0, 0))
        assert px0[0] == 0 and 186 <= px0[1] <= 190 and px0[2] == 255 and px0[3] == 255, px0
        assert meta_srgb["decode_note"] == "float_srgb_oetf"

        # 5. RG16Float (65) out-of-range JFA coordinates auto-range cleanly.
        jfa = struct.pack("<8e", 0.0, 0.0, 350.0, 175.0, 700.0, 350.0, 175.0, 700.0)
        p = d / "rg16f_jfa.pimg"
        write_pimg(p, 2, 2, 65, 4, jfa)
        hdr, payload = dec.read_pimg(p)
        img_jfa, meta_jfa = dec.decode_pimg_to_image(hdr, payload, autorange_float=True)
        assert meta_jfa["decode_note"].startswith("float_autorange[")
        assert img_jfa.getpixel((0, 0)) == (0, 0, 0, 255)
        assert img_jfa.getpixel((0, 1)) == (255, 128, 0, 255)

        # 6. BGR10_XR (554) and BGRA10_XR (552).
        # code = round(v * 510 + 384): 0.0 -> 384, 0.5 -> 639, 1.0 -> 894
        word_xr = 384 | (639 << 10) | (894 << 20)
        p = d / "bgr10xr.pimg"
        write_pimg(p, 1, 1, 554, 4, struct.pack("<I", word_xr))
        hdr, payload = dec.read_pimg(p)
        img_xr, _ = dec.decode_pimg_to_image(hdr, payload)
        assert img_xr.getpixel((0, 0)) == (255, 128, 0, 255), img_xr.getpixel((0, 0))

        lanes_xr = struct.pack("<4H", 894 << 6, 384 << 6, 639 << 6, 639 << 6)
        p = d / "bgra10xr.pimg"
        write_pimg(p, 1, 1, 552, 8, lanes_xr)
        hdr, payload = dec.read_pimg(p)
        img_bgra_xr, _ = dec.decode_pimg_to_image(hdr, payload)
        assert img_bgra_xr.getpixel((0, 0)) == (128, 0, 255, 128), img_bgra_xr.getpixel((0, 0))

        # 7. BGR10A2Unorm (94).
        w94 = 0 | (512 << 10) | (1023 << 20) | (3 << 30)
        p = d / "bgr10a2.pimg"
        write_pimg(p, 1, 1, 94, 4, struct.pack("<I", w94))
        hdr, payload = dec.read_pimg(p)
        img_94, _ = dec.decode_pimg_to_image(hdr, payload)
        assert img_94.getpixel((0, 0)) == (255, 127, 0, 255), img_94.getpixel((0, 0))

        # 8. Corrupted magic rejected.
        bad = d / "bad.pimg"
        bad.write_bytes(b"NOPE0001" + b"\x00" * 60)
        try:
            dec.read_pimg(bad)
            raise AssertionError("expected ValueError on bad magic")
        except ValueError:
            pass


def test_manifest_and_contact_sheet(dec) -> None:
    with tempfile.TemporaryDirectory(prefix="piano-decode-sheet-") as tmp:
        cap = pathlib.Path(tmp) / "capture"
        out = pathlib.Path(tmp) / "decoded"
        cap.mkdir()

        # Loginwindow produces IOSurface 42 (unaligned pitch 2736 to test anomaly flag).
        w_clk, h_clk = 68, 32
        clk_px = bytearray(w_clk * h_clk * 4)
        for y in range(h_clk):
            for x in range(w_clk):
                o = (y * w_clk + x) * 4
                clk_px[o : o + 4] = bytes([x * 3 % 256, y * 7 % 256, 200, 255])
        c0_lw = "p200_c1_pass0001_color0.pimg"
        write_pimg(
            cap / c0_lw,
            w_clk,
            h_clk,
            80,
            4,
            bytes(clk_px),
            src_row_pitch=288,  # 288 % 64 == 32 -> UNALIGNED_PITCH
            iosurface_id=42,
            pass_id=1,
            bo_handle=11,
        )

        # WindowServer samples IOSurface 42 and renders into 128x64 with partial scissor.
        w_ws, h_ws = 128, 64
        ws_px = bytearray(w_ws * h_ws * 4)
        for y in range(h_ws):
            for x in range(w_ws):
                o = (y * w_ws + x) * 4
                ws_px[o : o + 4] = bytes([40, 80, 140, 255])
        c0_ws = "p100_c1_pass0001_color0.pimg"
        tex_ws = "p100_c1_tex_iosurf42_68x32_f80.pimg"
        write_pimg(
            cap / c0_ws,
            w_ws,
            h_ws,
            80,
            4,
            bytes(ws_px),
            src_row_pitch=512,
            iosurface_id=99,
            pass_id=1,
            bo_handle=21,
        )
        write_pimg(
            cap / tex_ws,
            w_clk,
            h_clk,
            80,
            4,
            bytes(clk_px),
            src_row_pitch=288,
            flags=dec.FLAG_SAMPLED,
            iosurface_id=42,
            pass_id=1,
            bo_handle=22,
        )

        (cap / "passes-loginwindow-pid200.txt").write_text(
            "# capture pid=200 proc=loginwindow cap=1 frames=10 match=* images_max=64\n"
            f"pass=1 pid=200 proc=loginwindow cap=1 time=2026-12-18T03:01:00.100000 mode=sysmem "
            f"size={w_clk}x{h_clk} format=BGRA8Unorm(80) load=clear store=store damage=0,0,{w_clk},{h_clk} "
            f"render_area=full scissor=0,0,{w_clk},{h_clk} scissors_n=1 vp_union=0,0,{w_clk},{h_clk} draws=1 "
            f"color0_id=iosurf42 color0_layout=linear color0_pitch=288 color0_file={c0_lw} "
            f"pipelines=rb_vs/distanceGradient_v1 textures=none\n"
        )
        (cap / "passes-WindowServer-pid100.txt").write_text(
            "# capture pid=100 proc=WindowServer cap=1 frames=10 match=* images_max=64\n"
            f"pass=1 pid=100 proc=WindowServer cap=1 time=2026-12-18T03:01:00.200000 mode=sysmem "
            f"size={w_ws}x{h_ws} format=BGRA8Unorm(80) load=load store=store damage=16,12,68,32 "
            f"render_area=full scissor=16,12,68,32 scissors_n=1 vp_union=0,0,{w_ws},{h_ws} draws=2 "
            f"color0_id=iosurf99 color0_layout=linear color0_pitch=512 color0_file={c0_ws} "
            f"pipelines=Vfx/glass_background_all_lph(x2) "
            f"textures=fs4:iosurf42:{w_clk}x{h_clk}:BGRA8Unorm(80):linear:pitch=288:file={tex_ws}\n"
        )

        summary = dec.decode_capture_dir(cap, out, alpha_png=True)
        assert summary["decode_errors"] == []
        assert summary["manifest_passes"] == 2
        assert summary["decoded_pimg"] == 3
        assert summary["color0_pimg"] == 2
        assert summary["texture_pimg"] == 1
        assert any("UNALIGNED_PITCH" in a for a in summary["anomalies"]), summary["anomalies"]
        assert any("SHARED_IOSURFACE iosurf42" in a for a in summary["anomalies"]), summary["anomalies"]
        for name in ("contact_sheet.png", "contact_sheet_passes.png", "contact_sheet_textures.png", "summary.txt", "summary.json"):
            assert (out / name).is_file(), f"missing {name}"
        # Verify decoded PNG pixel-exact match against source BGRA buffer.
        decoded_png = Image.open(out / "png" / "p200_c1_pass0001_color0.png")
        assert decoded_png.size == (w_clk, h_clk)
        assert decoded_png.getpixel((5, 3)) == (200, (3 * 7) % 256, (5 * 3) % 256, 255)
        # Verify alpha + rgb companion PNGs exist.
        assert (out / "png" / "p200_c1_pass0001_color0_alpha.png").is_file()
        assert (out / "png" / "p200_c1_pass0001_color0_rgb.png").is_file()
        # Verify JSON summary is valid and preserves chronological multi-process order.
        loaded = json.loads((out / "summary.json").read_text())
        assert [p["proc"] for p in loaded["passes"]] == ["loginwindow", "WindowServer"]


def main() -> int:
    dec = load_decoder()
    test_formats(dec)
    test_manifest_and_contact_sheet(dec)
    print("PASS test-decode-direct-images: 2/2 suites (formats + multi-process manifest/contact-sheet)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
