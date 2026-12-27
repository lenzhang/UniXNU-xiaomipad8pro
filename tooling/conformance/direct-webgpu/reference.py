#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""What page/workload.js must read back, computed on the CPU from the WebGPU specification alone.

expected() maps each case to its outputs, and wrong() names what a known defect would give instead, so that compare.py can
say which one it sees. `reference.py` prints the expected outputs as JSON."""
import functools
import json
import struct

SENTINEL = 0xEE


def noise(count, seed):
    return bytes(((i * 167 + seed * 59 + (i >> 8) * 13 + 1) & 0x7F) | 1 for i in range(count))


def blank(size):
    return bytearray([SENTINEL] * size)


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def sparse(data):
    runs, i = [], 0
    while i < len(data):
        if data[i] == SENTINEL:
            i += 1
            continue
        end = i
        while end < len(data) and data[end] != SENTINEL:
            end += 1
        runs.append([i, bytes(data[i:end]).hex()])
        i = end
    return {"length": len(data), "runs": runs}


def dense(output):
    data = blank(output["length"])
    for offset, run in output["runs"]:
        data[offset:offset + len(run) // 2] = bytes.fromhex(run)
    return bytes(data)


def copy(source, start, stride, target, at, pitch, row, rows):
    """`rows` rows of `row` bytes from one linear layout to another; a source row past the end reads as nothing."""
    for y in range(rows):
        data = source[start + y * stride:start + y * stride + row]
        target[at + y * pitch:at + y * pitch + len(data)] = data


# ---- buffers and compute

def chain(size):
    data = noise(size, size)
    return {"written": data, "copied": data + blank(16)}


# Where each type's members lie, by the layout rules of WGSL: columns or elements, their stride and their size.
LAYOUTS = {
    "vec3i": (1, 16, 12), "vec3f": (1, 16, 12), "vec2f": (1, 8, 8), "array-u32-2": (2, 4, 4), "array-vec3f-3": (3, 16, 12),
    "mat2x2f": (2, 8, 8), "mat2x3f": (2, 16, 12), "mat3x3f": (3, 16, 12), "mat4x2f": (4, 8, 8), "mat4x3f": (4, 16, 12),
    "mat4x4f": (4, 16, 16), "array-mat3x3f-3": (9, 16, 12), "array-mat4x3f-3": (12, 16, 12), "mat4x2h": (4, 4, 4),
    "mat4x4h": (4, 8, 8)}


def layout(name):
    count, stride, used = LAYOUTS[name]
    size = used if count == 1 else count * stride
    source = struct.pack(f"<{size // 2}H", *(0x3C00 + 0x51 * i for i in range(size // 2))) if name.endswith("h") else noise(size, 21)
    result = blank((size + 31) & ~15)
    copy(source, 0, stride, result, 0, stride, used, count)  # the padding stays
    return {"source": source, "result": result}


def between_passes():
    values, kept = [1] * 16, b""
    for _ in range(3):
        values = [v * 3 + i for i, v in enumerate(values)]
        kept += words(*values)
    return {"kept": kept}


def dispatches(counts):
    kept = b""
    for x, y, z in counts:
        hits = [0] * 16
        for i in range(x):
            for j in range(y):
                hits[i + 4 * j] += sum(1 + k for k in range(z))
        kept += words(*hits)
    return {"kept": kept}


# ---- textures

def padded(texel, stride=256, pitch=512):
    source, back = noise(16 * texel + 256 * 6 * 2, texel), blank(32 * texel + 512 * 7 * 2)
    for layer in range(2):
        copy(source, 16 * texel + layer * 6 * stride, stride, back, 32 * texel + layer * 7 * pitch, pitch, 7 * texel, 5)
    return {"back": back}


def volume(images=(5, 4)):
    source, back = noise(256 * 5 * 3, 9), blank(256 * 4 * 3)
    for z in range(3):
        copy(source, z * 256 * images[0], 256, back, z * 256 * images[1], 256, 24, 4)
    return {"back": back[:256 * 4 * 3]}


def write_texture():
    back = blank(256 * 8)
    copy(noise(71 * 8, 5), 0, 71, back, 0, 256, 64, 8)
    copy(noise(4 + 21 * 3, 6), 4, 21, back, 2 * 256 + 12, 256, 20, 3)
    return {"back": back}


def between_mips():
    back = blank(256 * 8 * 2)
    copy(noise(512, 32), 0, 32, back, 0, 256, 32, 16)
    copy(noise(256, 31), 2 * 32 + 4, 32, back, 256 * (8 + 4) + 12, 256, 16, 3)
    return {"back": back}


def aspect_buffer(texel, stride=256, pitch=512):
    source, back = noise(256 * 4 * 2, 41), blank(512 * 3 * 2)
    for layer in range(2):
        copy(source, layer * 4 * stride, stride, back, layer * 3 * pitch, pitch, 5 * texel, 3)
    return {"back": back}


def aspect_queue(texel):
    back = blank(256 * 3)
    copy(noise(18 * texel, 42), 0, 6 * texel, back, 0, 256, 5 * texel, 3)
    return {"back": back}


def oversized():
    stride = (1 << 18) + 256
    back = blank(stride + 8)
    back[:8], back[stride:] = noise(8, 51), noise(8, 52)
    return {"back": back}


BLOCKS = {
    "bc1-rgba-unorm": "00f800f800000000", "bc3-rgba-unorm-srgb": "ffff00000000000000f800f800000000",
    "bc4-r-snorm": "7f7f000000000000", "bc5-rg-snorm": "7f7f0000000000000000000000000000",
    "bc6h-rgb-ufloat": "e33d0000780000000000000000000000", "bc6h-rgb-float": "031f00003e0000000000000000000000"}


def one_texel(block):
    back = blank(256)
    back[:len(block)] = block
    return {"sampled": bytes([255, 0, 0, 255]) + blank(12), "back": back}


def neighbours(size):
    image, back = bytearray(noise(size * 6, 61)), blank(512)
    image[size:2 * size] = noise(size * 4, 62)[3 * size:]
    copy(image, 0, 3 * size, back, 0, 256, 3 * size, 2)
    return {"back": back}


# ---- images of 16x8 pixels in rows of 256 bytes

def rects(f):
    return [((f, 1, 2, 3), (20 + 40 * f, 200, 30)), ((8, f, f + 1, 2), (10, 60 * f, 250)),
            ((12, 6, 4, 1), (255, 255, 0)), ((2 * f, 7, 1, 1), (0, 255, 255))]


BLUE = ((0, 0, 8, 4), (0, 0, 255))


def image(drawn, width=16, height=8):
    data = blank(256 * height)
    for y in range(height):
        data[256 * y:256 * y + 4 * width] = bytes([0, 0, 0, 255]) * width
    for (left, top, wide, high), color in drawn:
        for y in range(top, min(top + high, height)):
            for x in range(left, min(left + wide, width)):
                data[256 * y + 4 * x:256 * y + 4 * x + 4] = bytes([*color, 255])
    return data


def frames(*lists):
    return {"frames": b"".join(bytes(image(drawn)) for drawn in lists)}


def indirect():
    return frames(*(part for f in range(3) for part in (rects(f + 1)[:f], rects(f + 1)[:3 + f % 2])))


def resolved():
    one = blank(256 * 4)
    for y in range(4):
        one[256 * y:256 * y + 32] = bytes([0, 204, 0, 204]) * 4 + bytes([0, 0, 0, 255]) * 4
    return {"resolved": bytes(one) * 2}


def canvas(frame, order=(0, 1, 2, 3), pitch=64):
    data = blank(pitch * 16)
    for y in range(16):
        for x in range(16):
            i = y // 4 * 4 + x // 4
            texel = [255 * ((i + frame) & 1), 255 * (((i >> 1) + frame) & 1), 255 * (i >> 2 & 1), 255]
            data[y * pitch + 4 * x:y * pitch + 4 * x + 4] = bytes(texel[c] for c in order)
    return data


@functools.cache
def expected():
    cases = {f"buffer.chain.{size}": chain(size) for size in (16, 64, 144, 192, 4096)}
    cases["buffer.rewrite"] = {"all": b"".join(noise(64, i) for i in range(4))}
    for name in LAYOUTS:
        cases[f"compute.layout.storage.{name}"] = layout(name)
        if name != "array-u32-2":
            cases[f"compute.layout.uniform.{name}"] = layout(name)
    cases["compute.copy-between-passes"] = between_passes()
    cases["compute.indirect"] = dispatches([(4, 1, 1), (2, 3, 2), (1, 4, 3)])
    for name, texel in TEXELS.items():
        cases[f"texture.padded.{name}"] = padded(texel)
    cases["texture.write-texture"] = write_texture()
    cases["texture.volume"] = volume()
    cases["texture.between-mips"] = between_mips()
    for name, texel in ASPECTS.items():
        cases[f"aspect.{name}.buffer"] = aspect_buffer(texel)
        cases[f"aspect.{name}.queue"] = aspect_queue(texel)
    cases["depth16.oversized-rows"] = oversized()
    cases["depth16.sampled"] = {"result": words(0, 1, 255, 256, 15073, 32767, 32768, 65535) + blank(16)}
    for name, text in BLOCKS.items():
        cases[f"block.{name}.1x1"] = one_texel(bytes.fromhex(text))
        cases[f"block.{name}.neighbours"] = neighbours(len(text) // 2)
    cases["bundle.repeated"] = frames(*(rects(f)[:3] for f in range(5)))
    cases["bundle.rebuilt"] = frames(*(rects(4 - f)[:3] for f in range(5)))
    cases["bundle.copied-arguments"] = frames(*(rects(f) for f in range(3)))
    cases["bundle.order"] = frames(rects(3)[:2] + [BLUE], [BLUE] + rects(3)[:2], rects(3)[:2] + [BLUE, rects(3)[3]])
    cases["bundle.indirect"] = indirect()
    cases["render.resolve-twice"] = resolved()
    cases["canvas.textured"] = {"bgra8unorm": canvas(1, (2, 1, 0, 3), 256), "rgba8unorm": canvas(1, pitch=256)}  # either one
    cases["canvas.presented"] = {f"{when}{f}": canvas(f) for f in range(4) for when in ("drawn", "presented")}
    return {case: {name: sparse(data) for name, data in outputs.items()} for case, outputs in cases.items()}


TEXELS = {"r8unorm": 1, "rg8unorm": 2, "rgba8unorm": 4, "rgba16uint": 8, "rgba32float": 16}
ASPECTS = {"depth16unorm.all": 2, "depth16unorm.depth-only": 2, "stencil8.all": 1, "stencil8.stencil-only": 1,
           "depth24plus-stencil8.stencil-only": 1}
# Outputs made of equal parts, one for each time the arguments changed: a part that repeats another one's is stale.
PARTS = {"buffer.rewrite": 4, "compute.copy-between-passes": 3, "compute.indirect": 3, "bundle.repeated": 5, "bundle.rebuilt": 5,
         "bundle.copied-arguments": 3, "bundle.order": 3, "bundle.indirect": 6}


@functools.cache
def wrong():
    """{case: {defect: outputs}} for the row layouts a transfer can mix up."""
    cases = {}
    for name, texel in TEXELS.items():
        cases[f"texture.padded.{name}"] = [padded(texel, 512, 256), padded(texel, 512, 512), padded(texel, 256, 256)]
    for name, texel in ASPECTS.items():
        cases[f"aspect.{name}.buffer"] = [aspect_buffer(texel, 512, 256), aspect_buffer(texel, 512, 512), aspect_buffer(texel, 256, 256)]
    cases["texture.volume"] = [volume((4, 5)), volume((4, 4)), volume((5, 5))]
    return {case: [{name: sparse(data) for name, data in outputs.items()} for outputs in variants] for case, variants in cases.items()}


if __name__ == "__main__":
    print(json.dumps(expected(), indent=1))
