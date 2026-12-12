#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Bake neutral picker assets or a separate header from local sRGB icon masters."""

import argparse
import ctypes
import math
import subprocess
import sys
import tempfile
from functools import lru_cache
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from picker_assets import MASTERS, PRIVATE_OUT, icon_directory, private_output, sprite_flags

ROOT = Path(__file__).resolve().parents[2]
FIRMWARE = ROOT / "firmware/bootmenu"
RESOURCES = ROOT / "userland/piano-startup-disk/Sources/PianoStartupDisk/Resources"
NAMES = tuple(MASTERS)
SIZE = 256
PADDING = 4


def fit_sprite(rgba, name):
    from PIL import Image

    bounds = rgba.getbbox()
    if bounds is None:
        raise ValueError(f"{name}: no icon found")
    rgba = rgba.crop(bounds)
    extent = SIZE - 2 * PADDING
    scale = extent / max(rgba.size)
    width, height = (max(1, round(length * scale)) for length in rgba.size)
    # Pillow resizes RGBA in premultiplied space, avoiding dark fringes.
    sprite = Image.new("RGBA", (SIZE, SIZE))
    sprite.paste(rgba.resize((width, height), Image.Resampling.LANCZOS),
                 ((SIZE - width) // 2, (SIZE - height) // 2))
    return sprite


def extract_sprite(path):
    from PIL import Image, ImageChops

    with Image.open(path) as master:
        rgba = master.convert("RGBA")
    if rgba.getchannel("A").getextrema() == (255, 255):
        red, green, blue, _ = rgba.split()
        value = ImageChops.lighter(ImageChops.lighter(red, green), blue)
        # Remove near-black matte noise, including in any holes in the artwork.
        alpha = value.point(lambda v: 255 if v > 12 else 0)
        bounds = alpha.getbbox()
        if bounds and (0 in bounds[:2] or bounds[2] == rgba.width or bounds[3] == rgba.height):
            raise ValueError(f"{path.name}: expected an isolated, black-backed icon")
        rgba.putalpha(alpha)
    return fit_sprite(rgba, path.name)


def neutral_sprite(name):
    from PIL import Image, ImageDraw

    image = Image.new("RGBA", (1024, 1024))
    draw = ImageDraw.Draw(image)

    def polygon(points, color):
        draw.polygon([(16 * x, 16 * y) for x, y in points], fill=color)

    def rectangle(bounds, color):
        draw.rounded_rectangle(tuple(16 * v for v in bounds), radius=48, fill=color)

    if name == "macos":
        polygon(((32, 4), (60, 32), (32, 60), (4, 32)), "#6298E5")
        polygon(((32, 4), (32, 60), (4, 32)), "#91BBF3")
    elif name == "android":
        rectangle((4, 28, 18, 60), "#70BBA6")
        rectangle((25, 16, 39, 60), "#86CFBA")
        rectangle((46, 4, 60, 60), "#9CE0CB")
    elif name == "ubuntu":
        polygon(((32, 4), (49, 36), (15, 36)), "#F0A56F")
        polygon(((12, 42), (52, 42), (61, 60), (3, 60)), "#CD794C")
    elif name == "windows":
        # A plain four-pane window in the shared flat language: upright
        # rounded panes in two glass blues, lighter where a reflection sits.
        rectangle((6, 6, 28, 28), "#7FA9E8")
        rectangle((36, 6, 58, 28), "#5B87CE")
        rectangle((6, 36, 28, 58), "#5B87CE")
        rectangle((36, 36, 58, 58), "#7FA9E8")
    else:
        for x, y in ((5, 5), (36, 5), (5, 36), (36, 36)):
            rectangle((x, y, x + 23, y + 23), "#9B9BA1")
    return fit_sprite(image, name)


def array(name, values):
    return f"static const uint8_t {name}[] = {{\n" + "".join(
        "    " + ", ".join(f"0x{value:02x}" for value in values[start:start + 16]) + ",\n"
        for start in range(0, len(values), 16)
    ) + "};\n"


def native_rounding(indexed, palette, alpha):
    """Encode the original Retina raster's half-way rounding for each background.

    The original Apple Clang renderer fused operations while sampling and blending.
    Exact integer bilinear weights agree except at ties. A sparse stream of runs
    preserves those pixels at 2x. The firmware uses integer arithmetic throughout.
    """
    fma = getattr(math, "fma", None)
    if fma is None:  # macOS Python before 3.13
        fma = ctypes.CDLL(None).fma
        fma.restype = ctypes.c_double
        fma.argtypes = [ctypes.c_double] * 3

    @lru_cache(maxsize=None)
    def texel(x, y):
        if not (0 <= x < SIZE and 0 <= y < SIZE):
            return (0, 0, 0, 0)
        i = y * SIZE + x
        rgb = palette[3 * indexed[i]:3 * indexed[i] + 3]
        return (rgb[2], rgb[1], rgb[0], alpha[i])

    def legacy_channel(samples, component, fx, fy, backdrop):
        def channel(at, c):
            coverage = samples[at][3] / 255.0
            return coverage if c == 3 else samples[at][c] * coverage

        def interpolate(c):
            top_left, top_right, bottom_left, bottom_right = (channel(i, c) for i in range(4))
            top = fma(top_right - top_left, fx, top_left)
            bottom = fma(bottom_right - bottom_left, fx, bottom_left)
            return fma(bottom - top, fy, top)

        return int(fma(backdrop, 1.0 - interpolate(3), interpolate(component)) + 0.5)

    def encode(runs):
        encoded = bytearray()
        end = 0
        for start, length, mask in runs:
            gap = start - end
            while gap >= 128:
                encoded.append((gap & 127) | 128)
                gap >>= 7
            encoded.extend((gap, ((length - 1) << 3) | mask))
            end = start + length
        return encoded + bytes((0, 0))

    edge = 288
    axis = []
    for pixel in range(edge):
        base, part = divmod(16 * pixel - 1, 18)
        old = fma(pixel + 0.5, SIZE / edge, -0.5)
        assert base == math.floor(old)
        axis.append((base, part, old - base))

    runs = ([], [])
    total = 255 * 18 * 18
    for y, (iy, dy, fy) in enumerate(axis):
        for x, (ix, dx, fx) in enumerate(axis):
            samples = texel(ix, iy), texel(ix + 1, iy), texel(ix, iy + 1), texel(ix + 1, iy + 1)
            weights = (18 - dx) * (18 - dy), dx * (18 - dy), (18 - dx) * dy, dx * dy
            for spans, background in zip(runs, ((0, 0, 0), (30, 28, 28)), strict=True):
                mask = 0
                for channel, backdrop in enumerate(background):
                    value = sum((sample[channel] * sample[3] + backdrop * (255 - sample[3])) * weight
                                for sample, weight in zip(samples, weights, strict=True))
                    if value % total == total // 2:
                        old = legacy_channel(samples, channel, fx, fy, backdrop)
                        if old < (value + total // 2) // total:
                            mask |= 1 << channel
                if mask:
                    start = y * edge + x
                    if (spans and spans[-1][0] + spans[-1][1] == start and
                            spans[-1][1] < 32 and spans[-1][2] == mask):
                        spans[-1][1] += 1
                    else:
                        spans.append([start, 1, mask])
    return tuple(encode(spans) for spans in runs)


def indexed_sprite(name, sprite):
    from PIL import Image

    rgb = sprite.convert("RGB")
    colors = [pixel[:3] for pixel in sprite.get_flattened_data() if pixel[3]]
    sample = Image.new("RGB", (len(colors), 1))
    sample.putdata(colors)
    palette = sample.quantize(colors=256, method=Image.Quantize.MEDIANCUT)
    indexed = rgb.quantize(palette=palette, dither=Image.Dither.FLOYDSTEINBERG).tobytes()
    alpha = sprite.getchannel("A").tobytes()
    indices, coverage, rows = bytearray(), bytearray(), []
    for y in range(SIZE):
        start = y * SIZE
        row = alpha[start:start + SIZE]
        visible = [x for x, a in enumerate(row) if a]
        first, end = (visible[0], visible[-1] + 1) if visible else (0, 0)
        # Skip transparent ends and the longest opaque span. Retain exact
        # 8-bit alpha everywhere else, including any internal holes.
        opaque_first = opaque_end = first
        x = first
        while x < end:
            run = x
            while x < end and row[x] == 255:
                x += 1
            if x - run > opaque_end - opaque_first:
                opaque_first, opaque_end = run, x
            x += 1
        rows.append((len(indices), len(coverage), first, end, opaque_first, opaque_end))
        indices.extend(indexed[start + first:start + end])
        coverage.extend(row[first:opaque_first])
        coverage.extend(row[opaque_end:end])
    rgb_palette = palette.getpalette()
    normal_rounding, focus_rounding = native_rounding(indexed, rgb_palette, alpha)
    retina = f"{name}_retina"
    retina_focused = retina if focus_rounding == normal_rounding else f"{name}_retina_focused"
    return (
        array(f"{name}_palette", rgb_palette)
        + array(f"{name}_indices", indices)
        + array(f"{name}_coverage", coverage)
        + array(retina, normal_rounding)
        + (array(retina_focused, focus_rounding) if retina_focused != retina else "")
        + f"static const struct picker_sprite_row {name}_rows[PICKER_SPRITE_SIZE] = {{\n"
        + "".join("    {" + ", ".join(map(str, row)) + "},\n" for row in rows)
        + "};\n"
        + f"static const struct picker_sprite sprite_{name} = {{\n"
        + f"    {name}_palette, {name}_indices, {name}_coverage, {name}_rows,\n"
        + f"    {{ {retina}, {retina_focused} }}\n"
        + "};\n\n"
    )


def header_text(sprites):
    data = f"""/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Generated by tooling/bootmenu/bake-assets.py. */
#ifndef PIANO_PICKER_SPRITES_H
#define PIANO_PICKER_SPRITES_H

#include <stdint.h>

enum {{ PICKER_SPRITE_SIZE = {SIZE} }};

struct picker_sprite_row {{
    uint16_t index_offset, alpha_offset;
    uint16_t first, end, opaque_first, opaque_end;
}};

struct picker_sprite {{
    const uint8_t *palette, *indices, *alpha;
    const struct picker_sprite_row *rows;
    const uint8_t *retina_rounding[2];
}};

"""
    for name, sprite in sprites.items():
        data += indexed_sprite(name, sprite)
    return data + "#endif\n"


def private_sprites(directory):
    try:
        return {name: extract_sprite(directory / f"v4-logo-{master}.png")
                for name, master in MASTERS.items()}
    except ModuleNotFoundError as error:
        raise ValueError("private picker builds need Pillow 13 in the active Python environment") from error


def prepare(args):
    if args.allow_neutral_sprites and args.icon_dir:
        raise ValueError("--icon-dir conflicts with --allow-neutral-sprites")
    directory = None if args.allow_neutral_sprites else icon_directory(
        args.icon_dir, required=args.require_private_sprites)
    if directory is None:
        print("neutral")
        return
    if args.discover:
        print("private-v4")
        return
    sprites = private_sprites(directory)
    if args.app_resources:
        for name in NAMES[:-1]:
            target = private_output(args.app_resources / f"icon-{name}.png")
            sprites[name].save(target, optimize=True)
    else:
        header = private_output((args.output_dir or PRIVATE_OUT) / "picker_private_sprites.h")
        data = header_text(sprites)
        header.parent.mkdir(parents=True, exist_ok=True)
        if not header.exists() or header.read_text() != data:
            with tempfile.NamedTemporaryFile("w", dir=header.parent, delete=False) as temp:
                temp.write(data)
            Path(temp.name).replace(header)
    print("private-v4")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sprite_flags(parser)
    parser.add_argument("--icon-dir", type=Path, help="Directory of private v4-logo-*.png masters")
    parser.add_argument("--prepare", action="store_true", help="auto-select local masters or public assets")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--discover", action="store_true", help="print the selected mode without writing files")
    output.add_argument("--output-dir", type=Path, help="Output directory for the private sprite header")
    output.add_argument("--app-resources", type=Path, help="Overlay private OS icons in a staged app bundle")
    args = parser.parse_args()
    if any(vars(args).values()):
        try:
            prepare(args)
        except (OSError, ValueError) as error:
            parser.error(str(error))
        return

    # The no-argument public maintainer command never reads private masters.
    font = subprocess.check_output(["swift", str(Path(__file__).with_name("bake-labels.swift"))])
    sprites = {name: neutral_sprite(name) for name in NAMES}
    (FIRMWARE / "picker_sprites.h").write_text(header_text(sprites), encoding="utf-8")
    (FIRMWARE / "picker_font.h").write_bytes(font)
    for name in NAMES[:-1]:
        sprites[name].save(RESOURCES / f"icon-{name}.png", optimize=True)


if __name__ == "__main__":
    main()
