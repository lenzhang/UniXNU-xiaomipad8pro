#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cut an older-format network at one engine segment: the layers between the blobs its model key names, nothing else.

usage: cut_net.py NET.espresso.net KEY.json OUTDIR   -> OUTDIR/model.espresso.net + .shape, weights linked in place
Layers address weights by blob number, so the weight file stays as it is. Host experiment for cpu_segment.m."""
import ctypes
import json
import os
import re
import struct
import sys

CODECS = {b"e": 0x801, b"x": 0x306, b"z": 0x205, b"4": 0x100}


def read(path):
    data = open(path, "rb").read()
    if data[:3] != b"pbz":
        return data
    lib = ctypes.CDLL("/usr/lib/libcompression.dylib")
    lib.compression_decode_buffer.restype = ctypes.c_size_t
    at, out = 12, []
    while at + 16 <= len(data):
        size, packed = struct.unpack(">QQ", data[at:at + 16])
        chunk = data[at + 16:at + 16 + packed]
        at += 16 + packed
        if size != packed:
            buf = ctypes.create_string_buffer(size)
            got = lib.compression_decode_buffer(buf, ctypes.c_size_t(size), chunk, ctypes.c_size_t(packed), None, CODECS[data[3:4]])
            if got != size:
                raise SystemExit("cannot unpack " + path)
            chunk = buf.raw
        out.append(chunk)
    return b"".join(out)


def loads(raw):
    return json.loads(re.sub(rb",(\s*[}\]])", rb"\1", raw).decode("utf-8", "replace"))


def blobs(value):
    return [b for b in str(value or "").split(",") if b]


def main():
    path, key_path, out = sys.argv[1:4]
    key, net = json.load(open(key_path)), loads(read(path))
    base = lambda name: re.sub(r"_ctx_tx_.*$", "", name)
    ins, outs = {base(k): v for k, v in key["inputs"].items()}, [base(k) for k in key["outputs"]]
    maker = {}
    for i, layer in enumerate(net["layers"]):
        for top in blobs(layer.get("top")):
            maker.setdefault(top, []).append(i)
    keep, todo, seen = set(), list(outs), set(ins)
    while todo:
        blob = todo.pop()
        if blob in seen:
            continue
        seen.add(blob)
        for i in maker.get(blob, []):
            keep.add(i)
            todo += blobs(net["layers"][i].get("bottom"))
    net["layers"] = [layer for i, layer in enumerate(net["layers"]) if i in keep]
    stem = path[:-len(".net")]
    shapes = loads(read(stem + ".shape")) if os.path.exists(stem + ".shape") else {"layer_shapes": {}}
    for blob, v in ins.items():
        w, h, d, c, n = (v["shape"] + [1] * 5)[:5]
        shapes["layer_shapes"].setdefault(blob, {"k": c, "w": w, "h": h, "n": n, "_rank": 4})
    os.makedirs(out, exist_ok=True)
    storage = net.get("storage", os.path.basename(stem) + ".weights")
    source = os.path.join(os.path.dirname(os.path.abspath(path)), storage)
    if os.path.exists(source) and not os.path.lexists(os.path.join(out, storage)):
        os.symlink(source, os.path.join(out, storage))
    json.dump(net, open(os.path.join(out, "model.espresso.net"), "w"))
    json.dump(shapes, open(os.path.join(out, "model.espresso.shape"), "w"))
    print("layers kept %d of %d" % (len(net["layers"]), sum(1 for _ in loads(read(path))["layers"])))


if __name__ == "__main__":
    main()
