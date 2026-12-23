#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Load and execute (CPU reference) the op-level graph the neural-engine compiler takes as input.

The graph is a property list (`net.plist`) next to a weights file. Every unit names its inputs
("Bottom"), its kind ("Type") and its parameters; "Units" is the execution order. This module is the
reference the NPU executor is checked against: plain numpy, float32 arithmetic with an optional
round-to-float16 after every unit (the hardware's tensor format).

Unknown unit kinds, parameter keys or values raise Unsupported: a caller must refuse the model rather
than guess.
"""
from __future__ import annotations

import plistlib
from pathlib import Path
from typing import Any

import numpy as np


class Unsupported(ValueError):
    """The graph uses something this reference does not implement."""


_UNIT_KEYS = {"Bottom", "Params", "EspressoLayerName", "OutputType", "UnescapedName", "Type", "Name",
              "UnescapedBottom", "OutputChannels", "NumGroups"}
_CONV_KEYS = {"KernelGroupReuse", "KernelHeight", "KernelIndex", "KernelMode", "KernelOffset", "KernelType",
              "KernelWidth", "Step", "Type", "PadBot", "PadLeft", "PadRight", "PadTop", "PaddingMode"}
_DTYPES = {"Float16": np.dtype("<f2"), "Float32": np.dtype("<f4"), "Int8": np.dtype("i1"), "UInt8": np.dtype("u1")}
_GOC_DATA_KEYS = {"BiasOffset", "BiasIndex", "BiasCount", "BiasType", "ScaleOffset", "ScaleIndex", "ScaleCount", "ScaleType"}
_AXES = {"Channel": 0, "Height": 1, "Width": 2}
_PAD_KEYS = {"BackgroundValue", "PaddingInfo", "PadBatchFront", "PadBatchBack", "PadFront", "PadBack", "PadChannelFront",
             "PadChannelBack", "PadTop", "PadBot", "PadLeft", "PadRight"}
_NEURONS = {"SigmoidHighPrecision", "Sigmoid", "ReLU", "ClampedReLU", "Rsqrt", "Tanh"}
_MAX_ELEMS = 1 << 28


def half_bits(v: Any) -> float:
    """A scalar parameter stored as the bit pattern of a float16 in a signed 16-bit integer."""
    if isinstance(v, bool) or not isinstance(v, int) or not -32768 <= v <= 32767:
        raise Unsupported(f"scalar {v!r}")
    return float(np.array([v], dtype="<i2").view("<f2")[0])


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
    def input_shape(self, name: str) -> tuple[int, int, int]:
        d = self.net[name]
        kind, il, c = d.get("InputType", "Float16"), int(d.get("InputInterleave", 1)), int(d["InputChannels"])
        # Float16 planes, or 8-bit pixels with the channels side by side (a pixel buffer). The tensor is [C, H, W]
        # either way; the difference is only how a surface holds it (input_layout).
        if d.get("BatchSize", 1) != 1 or not ((kind == "Float16" and il == 1) or (kind == "UInt8" and il in (1, c))):
            raise Unsupported(f"input {name}: batch/interleave/type {d.get('BatchSize')}/{il}/{kind}")
        return c, int(d["InputHeight"]), int(d["InputWidth"])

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
        if offset < 0 or count < 0 or end > buf.size:
            raise Unsupported(f"weights [{offset}, {end}) outside file of {buf.size} bytes")
        return np.frombuffer(buf, dtype=dt, count=count, offset=offset).astype(np.float32)

    # ---- units -------------------------------------------------------------------------------
    def _check_unit(self, name: str, u: dict[str, Any]) -> None:
        extra = set(u) - _UNIT_KEYS
        if extra:
            raise Unsupported(f"unit keys {sorted(extra)}")
        if u.get("OutputType") != "Float16":
            raise Unsupported(f"output type {u.get('OutputType')}")
        p = u.get("Params") or {}
        t = u["Type"]
        if t == "Conv":
            extra = set(p) - _CONV_KEYS
            if extra:
                raise Unsupported(f"Conv params {sorted(extra)}")
            if p.get("Type") not in ("Conv", "ChannelWiseConv"):
                raise Unsupported(f"Conv type {p.get('Type')}")
            if p.get("KernelMode") != "Dense" or p.get("KernelGroupReuse"):
                raise Unsupported(f"kernel mode {p.get('KernelMode')} reuse {p.get('KernelGroupReuse')}")
            if p.get("PaddingMode", "Zero") != "Zero":
                raise Unsupported(f"padding mode {p.get('PaddingMode')}")
        elif t == "GOC":
            extra = set(p) - {"BiasScaleGroupData", "BiasScalar", "ScaleScalar"}
            if extra or not p:
                raise Unsupported(f"GOC params {sorted(p)}")
            g = p.get("BiasScaleGroupData", {})
            if not isinstance(g, dict) or set(g) - _GOC_DATA_KEYS:
                raise Unsupported(f"GOC data {sorted(g) if isinstance(g, dict) else g!r}")
            if ("BiasScalar" in p and "BiasCount" in g) or ("ScaleScalar" in p and "ScaleCount" in g):
                raise Unsupported("GOC scalar and table for the same term")
        elif t == "ScaledElementWise":
            if set(p) - {"Type", "Scale"} or p.get("Type") not in ("Add", "Mult", "Max", "Min"):
                raise Unsupported(f"ScaledElementWise params {p}")
        elif t == "Neuron":
            if p.get("Type") not in _NEURONS:
                raise Unsupported(f"Neuron params {p}")
            want = {"Type", "ReluMin", "ReluMax"} if p["Type"] == "ClampedReLU" else {"Type"}
            if set(p) != want:
                raise Unsupported(f"Neuron params {p}")
        elif t == "Reduction":
            dims = p.get("Dimension")
            if set(p) != {"Type", "Dimension"} or p["Type"] not in ("Avg", "Sum") or not isinstance(dims, list) \
                    or not dims or len(set(dims)) != len(dims) or any(d not in _AXES for d in dims):
                raise Unsupported(f"Reduction params {p}")
        elif t == "InputView":
            if set(p) != {"Dimension", "Offset", "Size"} or p["Dimension"] not in _AXES:
                raise Unsupported(f"InputView params {p}")
        elif t == "Concat":
            if set(p) != {"Dimension"} or p["Dimension"] not in _AXES:
                raise Unsupported(f"Concat params {p}")
        elif t == "Pooling":
            extra = set(p) - {"AverageCountExcludePadding", "KernelHeight", "KernelWidth", "Step", "Type", "PadBot",
                              "PadLeft", "PadRight", "PadTop", "PaddingMode"}
            if extra or p.get("Type") not in ("Avg", "Max") or p.get("PaddingMode", "Zero") != "Zero":
                raise Unsupported(f"Pooling params {p}")
        elif t == "Resize":
            if set(p) != {"SamplingGridInfo", "SamplingMethodInfo", "ScaleFactorX", "ScaleFactorY"}:
                raise Unsupported(f"Resize params {sorted(p)}")
            grid = sorted((d.get("Coordinate"), d.get("SamplingGridMode")) for d in p["SamplingGridInfo"])
            meth = sorted((d.get("Coordinate"), d.get("SamplingMethod")) for d in p["SamplingMethodInfo"])
            if grid != [("Height", "UnalignedCorners"), ("Width", "UnalignedCorners")] or \
                    meth not in ([("Height", "Linear"), ("Width", "Linear")],
                                 [("Height", "NearestNeighbor"), ("Width", "NearestNeighbor")]):
                raise Unsupported(f"Resize sampling {grid} {meth}")
        elif t == "MatrixMultiplication":
            if p:
                raise Unsupported(f"MatrixMultiplication params {p}")
        elif t == "Softmax":
            if set(p) - {"Dimension", "SubtractMax"} or p.get("Dimension") not in _AXES:
                raise Unsupported(f"Softmax params {p}")
        elif t == "Padding":
            if set(p) - _PAD_KEYS:
                raise Unsupported(f"Padding params {sorted(set(p) - _PAD_KEYS)}")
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
            if set(p) != {"ReshapedBatch", "ReshapedChannel", "ReshapedDepth", "ReshapedHeight", "ReshapedWidth"} \
                    or int(p["ReshapedBatch"]) != 1 or int(p["ReshapedDepth"]) != 1:
                raise Unsupported(f"Reshape params {p}")
        elif t == "Transpose":
            dims = p.get("TransposeDimensions")
            if set(p) != {"TransposeDimensions"} or not isinstance(dims, list) or not dims or any(
                    set(d) != {"TransposeDestinationDimension", "TransposeSourceDimension"}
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
        cout = int(u["OutputChannels"])
        kh, kw = int(p["KernelHeight"]), int(p["KernelWidth"])
        sy, sx = (int(v) for v in p.get("Step", [1, 1]))   # order checked against the reference (square so far)
        pt, pb = int(p.get("PadTop", 0)), int(p.get("PadBot", 0))
        pl, pr = int(p.get("PadLeft", 0)), int(p.get("PadRight", 0))
        groups = int(u.get("NumGroups", 1))
        if cin % groups or cout % groups:
            raise Unsupported(f"groups {groups} for {cin}->{cout}")
        cg = cin // groups
        k = self._blob(int(p["KernelIndex"]), int(p["KernelOffset"]), cout * cg * kh * kw, p["KernelType"])
        k = k.reshape(cout, cg, kh, kw)
        xp = np.pad(x, ((0, 0), (pt, pb), (pl, pr))) if (pt or pb or pl or pr) else x
        oh = (h + pt + pb - kh) // sy + 1
        ow = (w + pl + pr - kw) // sx + 1
        y = np.zeros((cout, oh * ow), dtype=np.float32)
        og = cout // groups
        for i in range(kh):
            for j in range(kw):
                tap = xp[:, i:i + (oh - 1) * sy + 1:sy, j:j + (ow - 1) * sx + 1:sx].reshape(cin, oh * ow)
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
        row, plane = int(d.get("ConstantRowStride", w * item)), int(d.get("ConstantPlaneStride", h * w * item))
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
        kh, kw = int(p["KernelHeight"]), int(p["KernelWidth"])
        sy, sx = (int(v) for v in p.get("Step", [1, 1]))
        pt, pb, pl, pr = (int(p.get(k, 0)) for k in ("PadTop", "PadBot", "PadLeft", "PadRight"))
        if min(kh, kw, sy, sx) < 1 or min(pt, pb, pl, pr) < 0 or h + pt + pb < kh or w + pl + pr < kw:
            raise Unsupported(f"Pooling geometry {p}")
        oh, ow = (h + pt + pb - kh) // sy + 1, (w + pl + pr - kw) // sx + 1
        is_max = p["Type"] == "Max"
        fill = -np.inf if is_max else 0.0
        xp = np.pad(x, ((0, 0), (pt, pb), (pl, pr)), constant_values=fill)
        ones = np.pad(np.ones((1, h, w), dtype=np.float32), ((0, 0), (pt, pb), (pl, pr)))
        acc = np.full((c, oh, ow), fill, dtype=np.float64)
        cnt = np.zeros((1, oh, ow), dtype=np.float64)
        for i in range(kh):
            for j in range(kw):
                tap = xp[:, i:i + (oh - 1) * sy + 1:sy, j:j + (ow - 1) * sx + 1:sx]
                acc = np.maximum(acc, tap) if is_max else acc + tap
                cnt += ones[:, i:i + (oh - 1) * sy + 1:sy, j:j + (ow - 1) * sx + 1:sx]
        if is_max:
            return acc.astype(np.float32)
        div = cnt if p.get("AverageCountExcludePadding", False) else float(kh * kw)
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
        t = u["Type"]
        bottom = u["Bottom"]
        names = bottom if isinstance(bottom, list) else [bottom]
        for b in names:
            if b not in env:
                raise Unsupported(f"unknown input {b!r}")
        ins = [env[b] for b in names]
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
        if t == "Reshape":
            shape = (int(p["ReshapedChannel"]), int(p["ReshapedHeight"]), int(p["ReshapedWidth"]))
            if min(shape) < 1 or shape[0] * shape[1] * shape[2] != x.size:
                raise Unsupported(f"Reshape {x.shape} to {shape}")
            return x.reshape(shape)
        if t == "Transpose":
            return np.transpose(x, self._permutation(p))
        raise Unsupported(f"unit kind {t}")

    def run(self, feeds: dict[str, np.ndarray], fp16: bool = True, keep: bool = False) -> dict[str, np.ndarray]:
        """feeds: input name -> float array [C, H, W]. Returns output name -> float32 [C, H, W]
        (every unit's tensor when keep is set)."""
        env: dict[str, np.ndarray] = {}
        for n in self.inputs:
            x = np.asarray(feeds[n], dtype=np.float32)
            if x.shape != self.input_shape(n):
                raise ValueError(f"input {n}: shape {x.shape}, expected {self.input_shape(n)}")
            env[n] = x.astype(np.float16).astype(np.float32) if fp16 else x
        for n in self.constants:
            env[n] = self._constant(n)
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
            if y.ndim != 3 or y.size > _MAX_ELEMS:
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
            return env
        return {o: env[self.net[o]["Bottom"]] for o in self.outputs}
