# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic Core ML rank-five fixtures. Only stdlib, Xcode and public Core ML.

Encode just the protobuf fields of a specificationVersion 4 NeuralNetwork.
No model, framework data or third-party generated protobuf code is checked in.
Use exact array mapping. Core ML 2-D convolutions consume the last three
axes, so supply [batch, depth, channels, height, width] for independent slices.
"""
import struct
import subprocess
from pathlib import Path


def varint(n):
    return bytes([n]) if n < 128 else bytes([(n & 127) | 128]) + varint(n >> 7)


def field(key, value):
    if isinstance(value, int):
        return varint(key * 8) + varint(value)
    if isinstance(value, str):
        value = value.encode()
    return varint(key * 8 + 2) + varint(len(value)) + value


def feature(name, shape):
    array = field(1, b"".join(map(varint, shape))) + field(2, 65568)  # FLOAT32
    return field(1, name) + field(3, field(5, array))


def layer(name, source, kind, params):
    return field(1, field(1, name) + field(2, source) + field(3, name) + field(kind, params))


def model(shape, cout, kernel, kh, kw, dy, dx, groups):
    batch, depth, cin, h, w = shape
    out = [batch, depth, cout, h - (kh - 1) * dy, w - (kw - 1) * dx]
    desc = field(1, feature("x", shape)) + field(10, feature("relu", shape)) + field(10, feature("conv", out))
    weights = struct.pack(f"<{len(kernel)}f", *kernel)
    conv = (field(1, cout) + field(2, cin // groups) + field(10, groups) +
            field(20, kh) + field(20, kw) + field(30, 1) + field(30, 1) +
            field(40, dy) + field(40, dx) + field(50, b"") + field(90, field(1, weights)))
    net = field(5, 1) + layer("relu", "x", 130, field(10, b"")) + layer("conv", "relu", 100, conv)
    return field(1, 4) + field(2, desc) + field(500, net), out


def build_reference(directory):
    runner = Path(directory) / "coreml_layers"
    subprocess.run(["xcrun", "clang", "-O1", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                    "-framework", "Foundation", "-framework", "CoreML",
                    str(Path(__file__).with_name("coreml_layers.m")), "-o", runner], check=True)
    return runner


def swap_cd(values, shape):
    b, d, c, h, w = shape
    return [values[((i*d + z)*c + j)*h*w + k]
            for i in range(b) for j in range(c) for z in range(d) for k in range(h*w)]


def reference(directory, runner, shape, cout, kernel, kh, kw, dy, dx, groups):
    root = Path(directory)
    raw, out = model(shape, cout, kernel, kh, kw, dy, dx, groups)
    source = root / "layers.mlmodel"
    source.write_bytes(raw)
    subprocess.run(["xcrun", "coremlcompiler", "compile", source, root], stdout=subprocess.PIPE, check=True)
    b, d, c, h, w = shape
    values = [(i * 17 % 41 - 20) / 8 for i in range(b*d*c*h*w)]
    x = root / "x"
    x.write_bytes(struct.pack(f"<{len(values)}f", *values))
    result = subprocess.run([runner, root / "layers.mlmodelc", x, "relu", "conv"],
                            check=True, stdout=subprocess.PIPE, text=True)
    layers = []
    for name, dims in zip(("relu", "conv"), (shape, out)):
        if f"{name} " + ",".join(map(str, dims)) not in result.stdout.splitlines():
            raise AssertionError(result.stdout)
        buf = x.with_suffix("." + name).read_bytes()
        layers.append(swap_cd(struct.unpack(f"<{len(buf)//4}f", buf), dims))
    return swap_cd(values, shape), layers
