#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Load and execute (CPU reference) the op-level graph the neural-engine compiler takes as input.

The graph is a property list (`net.plist`) next to a weights file. Every unit names its inputs
("Bottom"), its kind ("Type") and its parameters; "Units" is the execution order. This module is the
reference the NPU executor is checked against: plain numpy, float32 arithmetic with an optional
round-to-float16 after every unit (the hardware's tensor format).

Validate the operation, operands and layout by name. Extra compiler annotations are optional.
"""
from __future__ import annotations

import math
import plistlib
from pathlib import Path
from typing import Any

import numpy as np


class Unsupported(ValueError):
    """The graph uses something this reference does not implement."""


_DTYPES = {"Float16": np.dtype("<f2"), "Float32": np.dtype("<f4"), "Int8": np.dtype("i1"), "UInt8": np.dtype("u1")}
_AXES = {"Channel": 0, "Height": 1, "Width": 2}
_NEURONS = {"SigmoidHighPrecision", "Sigmoid", "ReLU", "ClampedReLU", "Rsqrt", "Tanh"}
_MAX_ELEMS = 1 << 28


def half_bits(v: Any) -> float:
    """A scalar parameter stored as the bit pattern of a float16 in a signed 16-bit integer."""
    if isinstance(v, bool) or not isinstance(v, int) or not -32768 <= v <= 32767:
        raise Unsupported(f"scalar {v!r}")
    return float(np.array([v], dtype="<i2").view("<f2")[0])


def _integer(v: Any) -> int:
    if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) or int(v) != v:
        raise Unsupported(f"integer geometry {v!r}")
    return int(v)


def _shape(*dims: int) -> tuple[int, ...]:
    if min(dims) < 1 or max(dims) > 1 << 14 or math.prod(dims) > _MAX_ELEMS:
        raise Unsupported(f"tensor size {dims}")
    return dims


def _window(p, h, w):
    def pair(key):
        values = p.get(key, [1, 1])
        if not isinstance(values, list) or len(values) != 2:
            raise Unsupported(f"{key} geometry")
        return tuple(map(_integer, values))

    kh, kw = _integer(p["KernelHeight"]), _integer(p["KernelWidth"])
    sy, sx = pair("Step")
    dy, dx = pair("Dilation")
    pt, pb, pl, pr = (_integer(p.get(k, 0)) for k in ("PadTop", "PadBot", "PadLeft", "PadRight"))
    eh, ew = (kh - 1) * dy + 1, (kw - 1) * dx + 1
    if min(kh, kw, sy, sx, dy, dx) < 1 or min(pt, pb, pl, pr) < 0 or h + pt + pb < eh or w + pl + pr < ew \
            or max(sy, sx, dy, dx, h + pt + pb, w + pl + pr) >= 1 << 31 or _integer(p.get("KernelDepth", 1)) != 1:
        raise Unsupported("window geometry")
    oh, ow = (h + pt + pb - eh) // sy + 1, (w + pl + pr - ew) // sx + 1
    return kh, kw, sy, sx, dy, dx, pt, pb, pl, pr, oh, ow


def _tap(x, y, col, sy, sx, oh, ow, fill=0.0):
    """Gather a strided window tap without allocating the padded canvas."""
    c, h, w = x.shape
    top, left = max(0, -(y // sy)), max(0, -(col // sx))
    bottom, right = min(oh, (h - 1 - y) // sy + 1), min(ow, (w - 1 - col) // sx + 1)
    if top >= bottom or left >= right:
        return np.full((c, oh, ow), fill, np.float32), (slice(0), slice(0))
    region = slice(top, bottom), slice(left, right)
    data = x[:, y + top*sy:y + bottom*sy:sy, col + left*sx:col + right*sx:sx]
    if data.shape == (c, oh, ow):
        return data, region
    buf = np.full((c, oh, ow), fill, np.float32)
    buf[:, region[0], region[1]] = data
    return buf, region


def _public(x):
    return x[0, :, 0] if x.shape[0] == x.shape[2] == 1 else x


class Graph:
    def __init__(self, directory: str | Path, plist_name: str = "net.plist"):
        self.dir = Path(directory)
        with open(self.dir / plist_name, "rb") as f:
            top = plistlib.load(f)
        names = top.get("Networks")
        if not isinstance(names, list) or len(names) != 1:
            raise Unsupported(f"expected one network, got {names!r}")
        self.name = names[0]
        net = top[self.name]
        self.net = net
        self.units: list[str] = list(net["Units"])
        self.inputs: list[str] = list(net["Inputs"])
        self.outputs: list[str] = list(net["Outputs"])
        self.weight_files: list[str] = list(net.get("Weights", []))
        self._weights: dict[int, np.memmap] = {}
        self.constants: list[str] = list(net.get("Constants", []))
        for n in self.units:
            if n not in net or "Type" not in net[n]:
                raise Unsupported(f"unit {n!r} has no description")

    # ---- description -------------------------------------------------------------------------
    def input_shape(self, name: str) -> tuple[int, ...]:
        d = self.net[name]
        kind = d.get("InputType", "Float16")
        il, c = _integer(d.get("InputInterleave", 1)), _integer(d["InputChannels"])
        if not ((kind == "Float16" and il == 1) or (kind == "UInt8" and il in (1, c))):
            raise Unsupported(f"input {name}: interleave/type {il}/{kind}")
        b, depth = _integer(d.get("BatchSize", 1)), _integer(d.get("InputDepth", 1))
        shape = _shape(b, c, depth, _integer(d["InputHeight"]), _integer(d["InputWidth"]))
        return (c, *shape[-2:]) if b == depth == 1 else shape

    def input_layout(self, name: str) -> tuple[str, int]:
        """(element type, channels stored side by side) of an input's surface."""
        self.input_shape(name)
        d = self.net[name]
        return d.get("InputType", "Float16"), int(d.get("InputInterleave", 1))

    def kinds(self) -> dict[str, int]:
        out: dict[str, int] = {}
        for n in self.units:
            u = self.net[n]
            k = u["Type"]
            sub = (u.get("Params") or {}).get("Type")
            key = f"{k}/{sub}" if isinstance(sub, str) else k
            out[key] = out.get(key, 0) + 1
        return out

    def check(self) -> list[str]:
        """Every reason this reference could not run the graph (empty = runnable)."""
        problems = []
        for n in self.units:
            try:
                self._check_unit(n, self.net[n])
            except Unsupported as e:
                problems.append(f"{n}: {e}")
        return problems

    # ---- weights -----------------------------------------------------------------------------
    def _blob(self, index: int, offset: int, count: int, kind: str) -> np.ndarray:
        if kind not in _DTYPES:
            raise Unsupported(f"weight type {kind}")
        if index not in self._weights:
            if not 0 <= index < len(self.weight_files):
                raise Unsupported(f"weight file index {index}")
            path = self.dir / Path(self.weight_files[index]).name
            if not path.is_file():
                raise Unsupported(f"weight file {path.name} not present")
            self._weights[index] = np.memmap(path, dtype=np.uint8, mode="r")
        buf = self._weights[index]
        dt = _DTYPES[kind]
        end = offset + count * dt.itemsize
        if offset < 0 or not 0 < count <= _MAX_ELEMS or end > buf.size:
            raise Unsupported(f"weights [{offset}, {end}) outside file of {buf.size} bytes")
        return np.frombuffer(buf, dtype=dt, count=count, offset=offset).astype(np.float32)

    # ---- units -------------------------------------------------------------------------------
    def _check_unit(self, name: str, u: dict[str, Any]) -> None:
        if u.get("OutputType") != "Float16":
            raise Unsupported(f"output type {u.get('OutputType')}")
        p = u.get("Params", {})
        if not isinstance(p, dict):
            raise Unsupported("Params")
        t = u["Type"]
        if t == "Conv":
            if p.get("Type") not in ("Conv", "ChannelWiseConv"):
                raise Unsupported(f"Conv type {p.get('Type')}")
            if p.get("KernelMode") != "Dense" or p.get("KernelGroupReuse"):
                raise Unsupported(f"kernel mode {p.get('KernelMode')} reuse {p.get('KernelGroupReuse')}")
            if p.get("PaddingMode", "Zero") != "Zero":
                raise Unsupported(f"padding mode {p.get('PaddingMode')}")
        elif t == "GOC":
            if not {"BiasScaleGroupData", "BiasScalar", "ScaleScalar"}.intersection(p):
                raise Unsupported(f"GOC params {sorted(p)}")
            g = p.get("BiasScaleGroupData", {})
            if not isinstance(g, dict):
                raise Unsupported(f"GOC data {sorted(g) if isinstance(g, dict) else g!r}")
            if ("BiasScalar" in p and "BiasCount" in g) or ("ScaleScalar" in p and "ScaleCount" in g):
                raise Unsupported("GOC scalar and table for the same term")
        elif t == "ScaledElementWise":
            if p.get("Type") not in ("Add", "Mult", "Max", "Min"):
                raise Unsupported(f"ScaledElementWise params {p}")
        elif t == "Neuron":
            if p.get("Type") not in _NEURONS:
                raise Unsupported(f"Neuron params {p}")
            want = {"Type", "ReluMin", "ReluMax"} if p["Type"] == "ClampedReLU" else {"Type"}
            if not want.issubset(p):
                raise Unsupported(f"Neuron params {p}")
        elif t == "Reduction":
            dims = p.get("Dimension")
            if p.get("Type") not in ("Avg", "Sum") or not isinstance(dims, list) \
                    or not dims or len(set(dims)) != len(dims) or any(d not in _AXES for d in dims):
                raise Unsupported(f"Reduction params {p}")
        elif t == "InputView":
            if not {"Offset", "Size"}.issubset(p) or p.get("Dimension") not in _AXES:
                raise Unsupported(f"InputView params {p}")
        elif t == "Concat":
            if p.get("Dimension") not in _AXES:
                raise Unsupported(f"Concat params {p}")
        elif t == "Pooling":
            if p.get("Type") not in ("Avg", "Max") or p.get("PaddingMode", "Zero") != "Zero":
                raise Unsupported(f"Pooling params {p}")
        elif t == "Resize":
            if not {"SamplingGridInfo", "SamplingMethodInfo", "ScaleFactorX", "ScaleFactorY"}.issubset(p):
                raise Unsupported(f"Resize params {sorted(p)}")
            grid = sorted((d.get("Coordinate"), d.get("SamplingGridMode")) for d in p["SamplingGridInfo"])
            meth = sorted((d.get("Coordinate"), d.get("SamplingMethod")) for d in p["SamplingMethodInfo"])
            if grid != [("Height", "UnalignedCorners"), ("Width", "UnalignedCorners")] or \
                    meth not in ([("Height", "Linear"), ("Width", "Linear")],
                                 [("Height", "NearestNeighbor"), ("Width", "NearestNeighbor")]):
                raise Unsupported(f"Resize sampling {grid} {meth}")
        elif t == "MatrixMultiplication":
            pass  # Both matrix shapes are checked at execution.
        elif t == "Softmax":
            if p.get("Dimension") not in _AXES:
                raise Unsupported(f"Softmax params {p}")
        elif t == "Padding":
            if any(int(p.get(k, 0)) for k in ("PadBatchFront", "PadBatchBack", "PadFront", "PadBack")):
                raise Unsupported("Padding of batch or depth")
            modes = {d.get("Coordinate"): d.get("PaddingMode") for d in p.get("PaddingInfo", [])}
            for axis, keys in (("Width", ("PadLeft", "PadRight")), ("Height", ("PadTop", "PadBot")),
                               ("Channel", ("PadChannelFront", "PadChannelBack"))):
                if any(not 0 <= int(p.get(k, 0)) <= 4096 for k in keys):
                    raise Unsupported(f"Padding amount on {axis}")
                if any(int(p.get(k, 0)) for k in keys) and modes.get(axis, "Background") != "Background":
                    raise Unsupported(f"Padding mode {modes.get(axis)} on {axis}")
        elif t == "Reshape":
            if not {"ReshapedBatch", "ReshapedChannel", "ReshapedDepth", "ReshapedHeight", "ReshapedWidth"}.issubset(p):
                raise Unsupported(f"Reshape params {p}")
        elif t == "Transpose":
            dims = p.get("TransposeDimensions")
            if not isinstance(dims, list) or not dims or any(
                    not isinstance(d, dict) or not {"TransposeDestinationDimension", "TransposeSourceDimension"}.issubset(d)
                    or d["TransposeDestinationDimension"] not in _AXES or d["TransposeSourceDimension"] not in _AXES
                    for d in dims):
                raise Unsupported(f"Transpose params {p}")
            perm = self._permutation(p)
            if sorted(perm) != [0, 1, 2]:
                raise Unsupported(f"Transpose is not a permutation: {p}")
        else:
            raise Unsupported(f"unit kind {t}")

    def _conv(self, u: dict[str, Any], x: np.ndarray) -> np.ndarray:
        p = u["Params"]
        cin, h, w = x.shape
        cout, groups = _integer(u["OutputChannels"]), _integer(u.get("NumGroups", 1))
        kh, kw, sy, sx, dy, dx, pt, pb, pl, pr, oh, ow = _window(p, h, w)
        _shape(cout, oh, ow)
        if groups < 1 or cin % groups or cout % groups:
            raise Unsupported(f"groups {groups} for {cin}->{cout}")
        cg = cin // groups
        k = self._blob(int(p["KernelIndex"]), int(p["KernelOffset"]), cout * cg * kh * kw, p["KernelType"])
        k = k.reshape(cout, cg, kh, kw)
        y = np.zeros((cout, oh * ow), dtype=np.float32)
        og = cout // groups
        for i in range(kh):
            for j in range(kw):
                values, _ = _tap(x, i*dy - pt, j*dx - pl, sy, sx, oh, ow)
                tap = values.reshape(cin, oh * ow)
                if groups == 1:
                    y += k[:, :, i, j] @ tap
                elif cg == 1 and og == 1:
                    y += k[:, 0, i, j][:, None] * tap
                else:
                    for g in range(groups):
                        y[g * og:(g + 1) * og] += k[g * og:(g + 1) * og, :, i, j] @ tap[g * cg:(g + 1) * cg]
        return y.reshape(cout, oh, ow)

    def _goc(self, u: dict[str, Any], x: np.ndarray) -> np.ndarray:
        """Offset then gain: y = (x + bias) * scale, each a per-channel table or one scalar. The order is
        measured: the 8-bit kernels of the scene classifier only match the system runtime this way."""
        p = u["Params"]
        g = p.get("BiasScaleGroupData", {})
        c = x.shape[0]
        y = x
        if "BiasScalar" in p:
            y = y + np.float32(half_bits(p["BiasScalar"]))
        if "BiasCount" in g:
            if int(g["BiasCount"]) not in (1, c):
                raise Unsupported(f"bias count {g['BiasCount']} for {c} channels")
            b = self._blob(int(g["BiasIndex"]), int(g["BiasOffset"]), int(g["BiasCount"]), g["BiasType"])
            y = y + b[:, None, None]
        if "ScaleScalar" in p:
            y = y * np.float32(half_bits(p["ScaleScalar"]))
        if "ScaleCount" in g:
            if int(g["ScaleCount"]) not in (1, c):
                raise Unsupported(f"scale count {g['ScaleCount']} for {c} channels")
            s = self._blob(int(g["ScaleIndex"]), int(g["ScaleOffset"]), int(g["ScaleCount"]), g["ScaleType"])
            y = y * s[:, None, None]
        return y

    def _constant(self, name: str) -> np.ndarray:
        d = self.net.get(name)
        if not isinstance(d, dict) or d.get("ConstantInterleave", 1) != 1:
            raise Unsupported(f"constant {name!r}")
        c, h, w = (int(d[k]) for k in ("ConstantChannels", "ConstantHeight", "ConstantWidth"))
        kind = d["ConstantType"]
        if kind not in ("Float16", "Float32") or min(c, h, w) < 1 or c * h * w > _MAX_ELEMS:
            raise Unsupported(f"constant {name!r} type/shape")
        item = _DTYPES[kind].itemsize
        row = _integer(d.get("ConstantRowStride", w * item))
        plane = _integer(d.get("ConstantPlaneStride", h * row))
        if row < w * item or plane < h * row:
            raise Unsupported(f"constant {name!r} strides")
        base, index = int(d["ConstantByteOffset"]), int(d["ConstantIndex"])
        if row == w * item and plane == h * row:
            return self._blob(index, base, c * h * w, kind).reshape(c, h, w)
        out = np.empty((c, h, w), dtype=np.float32)
        for i in range(c):
            for j in range(h):
                out[i, j] = self._blob(index, base + i * plane + j * row, w, kind)
        return out

    @staticmethod
    def _pool(p: dict[str, Any], x: np.ndarray) -> np.ndarray:
        c, h, w = x.shape
        kh, kw, sy, sx, dy, dx, pt, pb, pl, pr, oh, ow = _window(p, h, w)
        _shape(c, oh, ow)
        if (kh > 1 and dy != 1) or (kw > 1 and dx != 1):
            raise Unsupported("dilated pooling")
        is_max = p["Type"] == "Max"
        fill = -np.inf if is_max else 0.0
        acc = np.full((c, oh, ow), fill, dtype=np.float64)
        cnt = np.zeros((1, oh, ow), dtype=np.float64)
        for i in range(kh):
            for j in range(kw):
                tap, region = _tap(x, i - pt, j - pl, sy, sx, oh, ow, fill)
                acc = np.maximum(acc, tap) if is_max else acc + tap
                cnt[0][region] += 1
        if is_max:
            return acc.astype(np.float32)
        div = np.maximum(cnt, 1) if p.get("AverageCountExcludePadding", False) else float(kh * kw)
        return (acc / div).astype(np.float32)

    @staticmethod
    def _resize(p: dict[str, Any], x: np.ndarray) -> np.ndarray:
        """Linear resampling, pixel centres aligned: src = (dst + 0.5) / scale - 0.5, clamped to the edge."""
        fy, fx = float(p["ScaleFactorY"]), float(p["ScaleFactorX"])
        if not (0.01 <= fy <= 64 and 0.01 <= fx <= 64):
            raise Unsupported(f"Resize factors {fy} {fx}")
        c, h, w = x.shape
        oh, ow = int(np.floor(h * fy + 1e-3)), int(np.floor(w * fx + 1e-3))
        if oh < 1 or ow < 1 or c * oh * ow > _MAX_ELEMS:
            raise Unsupported(f"Resize output {oh}x{ow}")

        if p["SamplingMethodInfo"][0]["SamplingMethod"] == "NearestNeighbor":
            # The sample under the output pixel's centre.
            yi = np.clip(np.floor((np.arange(oh) + 0.5) / fy).astype(np.int64), 0, h - 1)
            xi = np.clip(np.floor((np.arange(ow) + 0.5) / fx).astype(np.int64), 0, w - 1)
            return x[:, yi, :][:, :, xi]

        def taps(n_in: int, n_out: int, f: float):
            src = np.clip((np.arange(n_out, dtype=np.float64) + 0.5) / f - 0.5, 0, n_in - 1)
            i0 = np.floor(src).astype(np.int64)
            i1 = np.minimum(i0 + 1, n_in - 1)
            return i0, i1, (src - i0).astype(np.float32)

        y0, y1, wy = taps(h, oh, fy)
        x0, x1, wx = taps(w, ow, fx)
        rows = x[:, y0, :] * (1 - wy)[None, :, None] + x[:, y1, :] * wy[None, :, None]
        return rows[:, :, x0] * (1 - wx)[None, None, :] + rows[:, :, x1] * wx[None, None, :]

    @staticmethod
    def _permutation(p: dict[str, Any]) -> list[int]:
        """perm[destination axis] = source axis; axes not named stay."""
        perm = [0, 1, 2]
        for d in p["TransposeDimensions"]:
            perm[_AXES[d["TransposeDestinationDimension"]]] = _AXES[d["TransposeSourceDimension"]]
        return perm

    def _unit(self, u: dict[str, Any], env: dict[str, np.ndarray]) -> np.ndarray:
        names = u["Bottom"] if isinstance(u["Bottom"], list) else [u["Bottom"]]
        if not names or any(b not in env for b in names):
            raise Unsupported("unknown input")
        ins = [env[b] for b in names]
        p = u.get("Params") or {}
        if u["Type"] == "Reshape":
            shape = _shape(*(_integer(p["Reshaped" + k]) for k in ("Batch", "Channel", "Depth", "Height", "Width")))
            if len(ins) != 1 or math.prod(shape) != ins[0].size:
                raise Unsupported(f"Reshape {ins[0].shape} to {shape}")
            return ins[0].reshape(shape)
        if u["Type"] in ("Conv", "Pooling"):
            b, c, d, h, w = ins[0].shape
            oh, ow = _window(p, h, w)[-2:]
            _shape(b, _integer(u["OutputChannels"]) if u["Type"] == "Conv" else c, d, oh, ow)
        if u["Type"] == "ScaledElementWise" and len(ins) == 2:
            try:
                shape = _shape(*np.broadcast_shapes(*(x.shape for x in ins)))
            except ValueError as e:
                raise Unsupported("elementwise shapes") from e
            ins = [np.broadcast_to(x, shape) for x in ins]
        batch, _, depth, _, _ = ins[0].shape
        if any(x.shape[0] != batch or x.shape[2] != depth for x in ins):
            raise Unsupported("batch/depth mismatch")
        out = None
        for b in range(batch):
            for d in range(depth):
                plane = self._image(u, [x[b, :, d] for x in ins])
                if out is None:
                    c, h, w = plane.shape
                    out = np.empty(_shape(batch, c, depth, h, w), dtype=np.float32)
                out[b, :, d] = plane
        return out

    def _image(self, u: dict[str, Any], ins: list[np.ndarray]) -> np.ndarray:
        t = u["Type"]
        p = u.get("Params") or {}
        if t == "Concat":
            axis = _AXES[p["Dimension"]]
            if len(ins) < 2 or any(a.shape[:axis] + a.shape[axis + 1:] != ins[0].shape[:axis] + ins[0].shape[axis + 1:]
                                   for a in ins):
                raise Unsupported(f"Concat shapes {[a.shape for a in ins]}")
            return np.concatenate(ins, axis=axis)
        if t == "ScaledElementWise":
            if len(ins) != 2:
                raise Unsupported(f"{len(ins)} operands")
            a, b = ins
            for d, e in zip(a.shape, b.shape):
                if d != e and 1 not in (d, e):
                    raise Unsupported(f"shapes {a.shape} {b.shape}")
            op = p["Type"]
            y = a + b if op == "Add" else a * b if op == "Mult" else np.maximum(a, b) if op == "Max" else np.minimum(a, b)
            return y * np.float32(half_bits(p["Scale"])) if "Scale" in p else y
        if t == "MatrixMultiplication":
            # Matrices are [channel x width], one per row (height): out[c, h, w] = sum over k of a[c, h, k] * b[k, h, w].
            if len(ins) != 2:
                raise Unsupported(f"{len(ins)} operands")
            a, b = ins
            if a.shape[2] != b.shape[0] or a.shape[1] != b.shape[1] or a.shape[0] * a.shape[1] * b.shape[2] > _MAX_ELEMS \
                    or int(u.get("OutputChannels", a.shape[0])) != a.shape[0]:
                raise Unsupported(f"MatrixMultiplication shapes {a.shape} {b.shape}")
            return np.einsum("chk,khw->chw", a.astype(np.float64), b.astype(np.float64)).astype(np.float32)
        if len(ins) != 1:
            raise Unsupported(f"{t} with {len(ins)} inputs")
        x = ins[0]
        if t == "Conv":
            return self._conv(u, x)
        if t == "GOC":
            return self._goc(u, x)
        if t == "Neuron":
            k = p["Type"]
            if k == "ReLU":
                return np.maximum(x, 0)
            if k == "ClampedReLU":
                lo, hi = half_bits(p["ReluMin"]), half_bits(p["ReluMax"])
                if not lo <= hi:
                    raise Unsupported(f"clamp range {lo} {hi}")
                return np.clip(x, np.float32(lo), np.float32(hi))
            if k == "Rsqrt":
                with np.errstate(divide="ignore", invalid="ignore"):
                    return (1.0 / np.sqrt(x.astype(np.float64))).astype(np.float32)
            if k == "Tanh":
                return np.tanh(x.astype(np.float64)).astype(np.float32)
            return (1.0 / (1.0 + np.exp(-x.astype(np.float64)))).astype(np.float32)
        if t == "Reduction":
            axes = tuple(sorted(_AXES[d] for d in p["Dimension"]))
            f = np.mean if p["Type"] == "Avg" else np.sum
            return f(x, axis=axes, keepdims=True, dtype=np.float64).astype(np.float32)
        if t == "InputView":
            axis, off, size = _AXES[p["Dimension"]], int(p["Offset"]), int(p["Size"])
            if off < 0 or size < 1 or off + size > x.shape[axis]:
                raise Unsupported(f"view [{off}, +{size}) of {x.shape[axis]}")
            sl = [slice(None)] * 3
            sl[axis] = slice(off, off + size)
            return x[tuple(sl)]
        if t == "Pooling":
            return self._pool(p, x)
        if t == "Resize":
            return self._resize(p, x)
        if t == "Softmax":
            axis = _AXES[p["Dimension"]]
            e = np.exp(x.astype(np.float64) - x.max(axis=axis, keepdims=True))
            return (e / e.sum(axis=axis, keepdims=True)).astype(np.float32)
        if t == "Padding":
            pads = [(int(p.get(a, 0)), int(p.get(b, 0))) for a, b in
                    (("PadChannelFront", "PadChannelBack"), ("PadTop", "PadBot"), ("PadLeft", "PadRight"))]
            if (x.shape[0] + sum(pads[0])) * (x.shape[1] + sum(pads[1])) * (x.shape[2] + sum(pads[2])) > _MAX_ELEMS:
                raise Unsupported("Padding result size")
            return np.pad(x, pads, constant_values=np.float32(p.get("BackgroundValue", 0)))
        if t == "Transpose":
            return np.transpose(x, self._permutation(p))
        raise Unsupported(f"unit kind {t}")

    def run(self, feeds: dict[str, np.ndarray], fp16: bool = True, keep: bool = False) -> dict[str, np.ndarray]:
        """Packed [B,C,D,H,W], with [C,H,W] for singleton batch and depth.
        Return the outputs, or every named tensor with keep=True."""
        env: dict[str, np.ndarray] = {}
        for n in self.inputs:
            x = np.asarray(feeds[n], dtype=np.float32)
            if x.shape != self.input_shape(n):
                raise ValueError(f"input {n}: shape {x.shape}, expected {self.input_shape(n)}")
            if x.ndim == 3:
                x = x[None, :, None]
            env[n] = x.astype(np.float16).astype(np.float32) if fp16 else x
        for n in self.constants:
            env[n] = self._constant(n)[None, :, None]
        last: dict[str, int] = {}
        for i, n in enumerate(self.units):
            b = self.net[n]["Bottom"]
            for s in (b if isinstance(b, list) else [b]):
                last[s] = i
        outs = {self.net[o]["Bottom"] for o in self.outputs}
        for i, n in enumerate(self.units):
            u = self.net[n]
            self._check_unit(n, u)
            y = np.ascontiguousarray(self._unit(u, env), dtype=np.float32)
            if y.ndim != 5 or y.size > _MAX_ELEMS:
                raise Unsupported(f"{n}: result shape {y.shape}")
            if fp16:
                with np.errstate(over="ignore"):
                    y = y.astype(np.float16).astype(np.float32)
            env[n] = y
            if not keep:
                b = u["Bottom"]
                for s in (b if isinstance(b, list) else [b]):
                    if last.get(s) == i and s not in outs and s not in self.constants:
                        env.pop(s, None)
        if keep:
            return {n: _public(x) for n, x in env.items()}
        return {o: _public(env[self.net[o]["Bottom"]]) for o in self.outputs}
