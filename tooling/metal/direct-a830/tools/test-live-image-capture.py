#!/usr/bin/env python3
"""End-to-end host test: capture a known multi-pass scene via DirectRenderEngine
images=1 (linear IOSurface, UBWC color0, tiled RGBA16Float, unaligned-pitch 77x43,
cross-process IOSurface sampled texture, A8Unorm sampled texture, UBWC sampled
texture), run decode-direct-images.py to produce PNGs + contact sheets, and
compare every decoded PNG pixel-for-pixel against the direct readback reference.

Usage:
    python3 tooling/metal/direct-a830/tools/test-live-image-capture.py \\
        --build-dir <out/direct-a830/arm64>
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

from PIL import Image

TOOLS_DIR = pathlib.Path(__file__).resolve().parent
DECODER = TOOLS_DIR / "decode-direct-images.py"


def expected_rgba_from_raw(raw: bytes, width: int, height: int, fmt: int) -> bytes:
    n = width * height
    if fmt == 80:  # BGRA8Unorm -> RGBA
        return Image.frombytes("RGBA", (width, height), raw, "raw", "BGRA").tobytes()
    if fmt == 70:  # RGBA8Unorm -> RGBA
        return raw
    if fmt == 1:  # A8Unorm -> grayscale (v,v,v,255)
        out = bytearray(n * 4)
        for i, v in enumerate(raw):
            o = i * 4
            out[o] = out[o + 1] = out[o + 2] = v
            out[o + 3] = 255
        return bytes(out)
    if fmt == 115:  # RGBA16Float -> linear clamped [0,1] -> u8
        vals = struct.unpack(f"<{n * 4}e", raw)
        out = bytearray(n * 4)
        for i, v in enumerate(vals):
            c = 0.0 if v < 0.0 else (1.0 if v > 1.0 else v)
            out[i] = int(round(c * 255.0))
        return bytes(out)
    raise ValueError(f"unsupported reference format {fmt}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build-dir", required=True, type=pathlib.Path,
                    help="Meson build directory containing src/piano-direct-a830/render/direct-render-tests")
    args = ap.parse_args()

    render_dir = args.build_dir / "src/piano-direct-a830/render"
    test_bin = render_dir / "direct-render-tests"
    metallib = render_dir / "DirectRenderTests.metallib"
    air = render_dir / "DirectRenderTests.air"
    scanout = render_dir / "DirectScanoutKernels.air"
    for p in (test_bin, metallib, air, scanout):
        if not p.is_file():
            sys.exit(f"ERROR: missing build artifact {p}")

    with tempfile.TemporaryDirectory(prefix="piano-e2e-image-capture-") as tmp:
        root = pathlib.Path(tmp)
        exp_dir = root / "export"
        dec_dir = root / "decoded"

        env = dict(os.environ)
        env["PIANO_METAL_DIRECT_RENDER"] = "1"
        env["PIANO_DIRECT_RENDER_MODE"] = "auto"
        env["PIANO_LIVE_IMAGE_CAPTURE_EXPORT_DIR"] = str(exp_dir)

        res = subprocess.run(
            [str(test_bin), "live-image-capture", str(metallib), str(air), str(scanout)],
            env=env,
            text=True,
            capture_output=True,
            check=True,
        )
        print(res.stdout.strip())

        dec_res = subprocess.run(
            [sys.executable, str(DECODER), str(exp_dir / "images"), "--out", str(dec_dir), "--alpha-png"],
            text=True,
            capture_output=True,
            check=True,
        )
        print(dec_res.stdout.strip())

        refs = json.loads((exp_dir / "references.json").read_text())
        assert len(refs) == 7, f"expected 7 exported images, got {len(refs)}"
        total_pixels = 0
        for item in refs:
            pimg_name = item["pimg"]
            stem = pathlib.Path(pimg_name).stem
            png_path = dec_dir / "png" / f"{stem}.png"
            assert png_path.is_file(), f"missing decoded PNG {png_path}"
            img = Image.open(png_path).convert("RGBA")
            w, h, fmt = item["width"], item["height"], item["format"]
            assert img.size == (w, h), f"{pimg_name}: size {img.size} != {(w, h)}"
            got = img.tobytes()
            ref_raw = (exp_dir / "refs" / item["ref"]).read_bytes()
            exp = expected_rgba_from_raw(ref_raw, w, h, fmt)
            assert len(got) == len(exp), f"{pimg_name}: byte len {len(got)} != {len(exp)}"
            max_delta = max(abs(a - b) for a, b in zip(got, exp))
            assert max_delta == 0, f"{pimg_name}: decoded PNG differs from direct readback (max_delta={max_delta})"
            total_pixels += w * h
            print(f"EXACT   {pimg_name:44s} {w:3d}x{h:<3d} fmt={fmt:3d} max_delta=0 ({w*h} px)")

        summary = json.loads((dec_dir / "summary.json").read_text())
        assert summary["decode_errors"] == []
        assert summary["manifest_passes"] == 4
        assert summary["color0_pimg"] == 4
        assert summary["texture_pimg"] == 3
        assert any("UNALIGNED_PITCH" in a for a in summary["anomalies"]), summary["anomalies"]
        for name in ("contact_sheet.png", "contact_sheet_passes.png", "contact_sheet_textures.png", "summary.txt", "summary.json"):
            path = dec_dir / name
            assert path.is_file() and path.stat().st_size > 0, f"missing/empty {path}"
        cs = Image.open(dec_dir / "contact_sheet.png")
        assert cs.width > 400 and cs.height > 400, f"contact sheet too small: {cs.size}"
        print(
            f"PASS e2e-live-image-capture: {len(refs)}/{len(refs)} images ({total_pixels} px) "
            f"decoded and verified pixel-exact (max_delta=0) against direct readback; "
            f"contact_sheet={cs.width}x{cs.height}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
