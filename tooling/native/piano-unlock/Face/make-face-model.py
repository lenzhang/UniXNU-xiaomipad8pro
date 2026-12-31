#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
"""The two networks of face unlock, fetched by hash and written as the one file FaceNet.h reads.

    make-face-model.py OUT [--cache DIR]

YuNet (face detection, MIT) and SFace (face recognition, Apache-2.0) come from OpenCV Zoo at one pinned commit. Neither the ONNX files
nor OUT are kept in this repository: every build checks the hashes below. Python's standard library is enough, and the same input
always gives the same bytes. PIANO_FACE_MODELS=DIR names a directory that has the ONNX files already (a build without a network).

OUT, little-endian: "PFACE1\\0\\0", u32 number of networks; a network: 4 letters, u32 tensors, u32 operations, u32 outputs, u32 output
tensor of each; an operation: u32 x 8 (kind, input, second input, output, channels in, channels out, kernel, stride) and its numbers.
Convolution and full-connection weights are float16, everything else float32. Batch normalisation is folded into the layer before it.
"""
import argparse
import hashlib
import os
import struct
import sys
import tempfile
import urllib.request
from pathlib import Path

COMMIT = '48b10fa505aeb51fbd127fc60a5c660040e823b7'
BASE = f'https://media.githubusercontent.com/media/opencv/opencv_zoo/{COMMIT}/models'
YUNET = ('face_detection_yunet/face_detection_yunet_2023mar.onnx', 232589,
         '8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4')
SFACE = ('face_recognition_sface/face_recognition_sface_2021dec.onnx', 38696353,
         '0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79')
CONV, DEPTHWISE, POOL, UP_ADD, SCALE, FULL = range(1, 7)
PLAIN, RELU, PRELU = range(3)


def fetch(entry, cache):
    name, size, digest = entry
    base = name.rpartition('/')[2]
    given = os.environ.get('PIANO_FACE_MODELS')
    for path in ([Path(given) / base] if given else []) + [cache / base]:
        if path.is_file():
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() == digest:
                return data
            if given and path.parent == Path(given):
                raise SystemExit(f'{path}: not the pinned file (SHA-256 {digest})')
    with urllib.request.urlopen(f'{BASE}/{name}', timeout=60) as reply:
        data = reply.read(size + 1)
    if len(data) != size or hashlib.sha256(data).hexdigest() != digest:
        raise SystemExit(f'{name}: the download is not the pinned file')
    cache.mkdir(parents=True, exist_ok=True)
    write_atomic(cache / base, data)
    return data


def write_atomic(path, data):
    fd, temp = tempfile.mkstemp(dir=path.parent, prefix=path.name + '.')
    with os.fdopen(fd, 'wb') as f:
        f.write(data)
    os.chmod(temp, 0o644)
    os.replace(temp, path)


# ---- as much of protobuf and ONNX as these two files use -------------------------------------------------------------------------
def fields(buf):
    pos, end = 0, len(buf)

    def varint(pos):
        value = shift = 0
        while True:
            byte = buf[pos]
            value |= (byte & 127) << shift
            pos, shift = pos + 1, shift + 7
            if byte < 128:
                return value, pos
    while pos < end:
        key, pos = varint(pos)
        kind = key & 7
        if kind == 0:
            value, pos = varint(pos)
        elif kind == 2:
            size, pos = varint(pos)
            value, pos = buf[pos:pos + size], pos + size
        elif kind == 5:
            value, pos = buf[pos:pos + 4], pos + 4
        elif kind == 1:
            value, pos = buf[pos:pos + 8], pos + 8
        else:
            raise SystemExit(f'protobuf wire type {kind}')
        yield key >> 3, value


def ints(value):
    """One varint field, or a packed run of them."""
    if isinstance(value, int):
        return [value]
    out, number, shift = [], 0, 0
    for byte in value:
        number |= (byte & 127) << shift
        shift += 7
        if byte < 128:
            out.append(number)
            number = shift = 0
    return out


def tensor(buf):
    dims, kind, name, raw, floats = [], 1, '', b'', []
    for number, value in fields(buf):
        if number == 1:
            dims += ints(value)
        elif number == 2:
            kind = value
        elif number == 4:
            floats.append(bytes(value))
        elif number == 8:
            name = bytes(value).decode()
        elif number == 9:
            raw = bytes(value)
    raw = raw or b''.join(floats)
    return name, dims, struct.unpack(f'<{len(raw) // 4}f', raw) if kind == 1 else None


def attributes(node):
    out = {}
    for value in node:
        name, got = '', None
        for number, field in fields(value):
            if number == 1:
                name = bytes(field).decode()
            elif number == 2:
                got = struct.unpack('<f', field)[0]
            elif number == 3:
                got = field
            elif number == 8:
                got = (got or []) + ints(field)
        out[name] = got
    return out


def graph(data):
    body = next(value for number, value in fields(memoryview(data)) if number == 7)
    nodes, weights, inputs = [], {}, []
    for number, value in fields(body):
        if number == 1:
            node = {'in': [], 'out': [], 'attributes': []}
            for n, v in fields(value):
                if n in (1, 2):
                    node['in' if n == 1 else 'out'].append(bytes(v).decode())
                elif n == 4:
                    node['op'] = bytes(v).decode()
                elif n == 5:
                    node['attributes'].append(v)
            node['a'] = attributes(node.pop('attributes'))
            nodes.append(node)
        elif number == 5:
            name, dims, values = tensor(value)
            weights[name] = (dims, values)
        elif number == 11:
            inputs.append(next(bytes(v).decode() for n, v in fields(value) if n == 1))
    return nodes, weights, [i for i in inputs if i not in weights][0]


# ---- the operations ------------------------------------------------------------------------------------------------------------
class Net:
    def __init__(self, tag, source):
        self.tag, self.ids, self.ops, self.alias = tag, {source: 0}, [], {}

    def id(self, name):
        name = self.alias.get(name, name)
        return self.ids.setdefault(name, len(self.ids))

    def add(self, **op):
        self.ops.append(op)
        return op

    def bytes(self, outputs):
        head = [struct.pack('<4sIII', self.tag, len(self.ids), len(self.ops), len(outputs)),
                struct.pack(f'<{len(outputs)}I', *(self.id(o) for o in outputs))]
        for op in self.ops:
            head.append(struct.pack('<8I', op['kind'] | op.get('act', 0) << 8, op['x'], op.get('y', 0), op['out'],
                                    op['cin'], op['cout'], op.get('k', 1), op.get('stride', 1)))
            if 'w' in op:
                if max(map(abs, op['w'])) > 65000:
                    raise SystemExit('a weight does not fit float16')
                half = struct.pack(f'<{len(op["w"])}e', *op['w'])
                head.append(half + b'\0' * (-len(half) % 4))
            for key in ('scale', 'bias', 'slope'):
                if key in op:
                    head.append(struct.pack(f'<{len(op[key])}f', *op[key]))
        return b''.join(head)


def convert(data, tag, outputs, size_in):
    nodes, weights, source = graph(data)
    net = Net(tag, source)
    made, channels, constant = {}, {source: size_in}, {}
    for node in nodes:
        op, x, out, a = node['op'], node['in'][0], node['out'][0], node['a']
        x = net.alias.get(x, x)
        if op == 'Conv':
            (cout, per, k, _), w = weights[node['in'][1]]
            groups, stride = a.get('group') or 1, (a.get('strides') or [1])[0]
            if k not in (1, 3) or (groups != 1 and (groups != cout or per != 1)) or (a.get('pads') or [0])[0] != k // 2:
                raise SystemExit(f'{out}: a convolution FaceNet.h does not have')
            bias = weights[node['in'][2]][1] if len(node['in']) > 2 else [0.0] * cout
            made[out] = net.add(kind=DEPTHWISE if groups > 1 else CONV, x=net.id(x), out=net.id(out), cin=channels[x], cout=cout,
                                k=k, stride=stride, w=list(w), bias=list(bias))
            channels[out] = cout
        elif op == 'Gemm':
            (cout, cin), w = weights[node['in'][1]]
            made[out] = net.add(kind=FULL, x=net.id(x), out=net.id(out), cin=cin, cout=cout, w=list(w),
                                bias=list(weights[node['in'][2]][1]))
            channels[out] = cout
        elif op == 'BatchNormalization':
            gamma, beta, mean, var = (weights[i][1] for i in node['in'][1:5])
            scale = [g / (v + a['epsilon']) ** 0.5 for g, v in zip(gamma, var)]
            shift = [b - m * s for b, m, s in zip(beta, mean, scale)]
            before = made.get(x)
            if before and 'w' in before and not before.get('act'):
                per = len(before['w']) // before['cout']
                before['w'] = [v * scale[i // per] for i, v in enumerate(before['w'])]
                before['bias'] = [v * s + t for v, s, t in zip(before['bias'], scale, shift)]
                net.alias[out] = x
                made[x] = before
            else:
                net.add(kind=SCALE, x=net.id(x), out=net.id(out), cin=channels[x], cout=channels[x], scale=scale, bias=shift)
                channels[out] = channels[x]
        elif op in ('Relu', 'PRelu'):
            before = made[x]
            before['act'] = RELU if op == 'Relu' else PRELU
            if op == 'PRelu':
                before['slope'] = list(weights[node['in'][1]][1])
            net.alias[out] = x
        elif op in ('Sub', 'Mul'):      # SFace's (x - 127.5) / 128 at its input
            constant[op] = weights[node['in'][1]][1][0]
            net.alias[out] = x
            if op == 'Mul':
                name = out + '_scaled'
                net.add(kind=SCALE, x=net.id(source), out=net.id(name), cin=size_in, cout=size_in, scale=[constant['Mul']] * size_in,
                        bias=[-constant['Sub'] * constant['Mul']] * size_in)
                channels[name] = size_in
                net.alias = {source: source, node['out'][0]: name}
        elif op == 'MaxPool':
            net.add(kind=POOL, x=net.id(x), out=net.id(out), cin=channels[x], cout=channels[x], k=2, stride=2)
            channels[out] = channels[x]
        elif op == 'Resize':
            constant[out] = x
        elif op == 'Add':
            y = net.alias.get(node['in'][1], node['in'][1])
            net.add(kind=UP_ADD, x=net.id(x), y=net.id(constant[y]), out=net.id(out), cin=channels[x], cout=channels[x])
            channels[out] = channels[x]
        elif op in ('Dropout', 'Flatten', 'Transpose', 'Reshape', 'Sigmoid'):   # the decoder in FaceNet.h does the last three itself
            net.alias[out] = x
        else:
            raise SystemExit(f'operation {op}')
    return net.bytes(outputs)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('out', type=Path)
    parser.add_argument('--cache', type=Path, default=Path(__file__).resolve().parents[4] / 'out/face-models')
    a = parser.parse_args()
    heads = [f'{kind}_{stride}' for kind in ('cls', 'obj', 'bbox', 'kps') for stride in (8, 16, 32)]
    data = b'PFACE1\0\0' + struct.pack('<I', 2) + convert(fetch(YUNET, a.cache), b'YUNT', heads, 3) + \
        convert(fetch(SFACE, a.cache), b'SFAC', ['fc1'], 3)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    write_atomic(a.out, data)
    print(f'{a.out}: {len(data)} bytes, SHA-256 {hashlib.sha256(data).hexdigest()}')


if __name__ == '__main__':
    sys.exit(main())
