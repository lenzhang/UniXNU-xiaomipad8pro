#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the C graph executor: synthetic graphs, expected values in pure Python, ASan + UBSan build."""
import math
import os
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE.parent


def f16(v):
    return struct.unpack("<e", struct.pack("<e", v))[0]


def half_bits(v):
    return struct.unpack("<h", struct.pack("<e", v))[0]


def unit(kind, bottom, params=None, **extra):
    d = {"Type": kind, "Bottom": bottom, "OutputType": "Float16", "Name": "n", "EspressoLayerName": "l",
         "UnescapedName": "n", "UnescapedBottom": bottom}
    if params is not None:
        d["Params"] = params
    d.update(extra)
    return d


class Net:
    def __init__(self, c, h, w):
        self.blob = bytearray(8)
        self.net = {"Inputs": ["x"], "Outputs": [], "Units": [], "Weights": ["/nowhere/src.weights", "net.additional.weights"],
                    "x": {"BatchSize": 1, "InputChannels": c, "InputHeight": h, "InputWidth": w, "InputInterleave": 1,
                          "InputType": "Float16"}}

    def weights(self, values, fmt="e"):
        off = len(self.blob)
        self.blob += struct.pack("<%d%s" % (len(values), fmt), *values)
        return off

    def constant(self, name, values, c, h, w):
        off = self.weights(values)
        self.net.setdefault("Constants", []).append(name)
        self.net[name] = {"ConstantByteOffset": off, "ConstantChannels": c, "ConstantHeight": h, "ConstantWidth": w,
                          "ConstantIndex": 1, "ConstantInterleave": 1, "ConstantName": name, "ConstantType": "Float16",
                          "ConstantRowStride": 2 * w, "ConstantPlaneStride": 2 * w * h}

    def add(self, name, u, out=False):
        self.net[name] = u
        self.net["Units"].append(name)
        if out:
            self.net[name + "@output"] = {"Bottom": name, "OutputType": "Float16"}
            self.net["Outputs"].append(name + "@output")

    def write(self, d):
        with open(Path(d) / "net.plist", "wb") as f:
            plistlib.dump({"Networks": ["net"], "net": self.net}, f, fmt=plistlib.FMT_BINARY)
        (Path(d) / "net.additional.weights").write_bytes(bytes(self.blob))


class CExecutor(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = str(Path(cls.tmp.name) / "anegraph_run")
        cmd = ["xcrun", "clang", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DACCELERATE_NEW_LAPACK",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-o", cls.exe,
               str(SRC / "anegraph.c"), str(SRC / "anegraph_run.c"), "-framework", "Accelerate", "-framework", "CoreFoundation"]
        subprocess.run(cmd, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_graph(self, net, x, fp32=True):
        d = tempfile.mkdtemp(dir=self.tmp.name)
        net.write(d)
        inp = Path(d) / "in.f32"
        inp.write_bytes(struct.pack("<%df" % len(x), *x))
        args = [self.exe, d, d] + (["--fp32"] if fp32 else []) + [str(inp)]
        r = subprocess.run(args, capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
        outs = []
        if r.returncode == 0:
            for i in range(len(net.net["Outputs"])):
                b = (Path(d) / f"{i}.f32").read_bytes()
                outs.append(list(struct.unpack("<%df" % (len(b) // 4), b)))
        return r, outs

    def conv_params(self, net, k, kh, kw, stride=1, pad=0, kind="Conv"):
        p = {"KernelGroupReuse": False, "KernelHeight": kh, "KernelWidth": kw, "KernelIndex": 1, "KernelMode": "Dense",
             "KernelOffset": net.weights(k), "KernelType": "Float16", "Step": [stride, stride], "Type": kind}
        if pad:
            p.update(PadTop=pad, PadBot=pad, PadLeft=pad, PadRight=pad, PaddingMode="Zero")
        return p

    def test_coreml_layers(self):
        sys.path.insert(0, str(SRC.parents[1] / "anegraph" / "tests"))
        try:
            import coreml_fixture
        finally:
            sys.path.pop(0)
        runner = coreml_fixture.build_reference(self.tmp.name)
        for shape, cout, kh, kw, dy, dx, groups in (([1, 1, 2, 6, 37], 3, 2, 17, 2, 2, 1),
                                                   ([2, 3, 2, 6, 37], 3, 2, 17, 2, 2, 1),
                                                   ([3, 2, 4, 20, 7], 4, 16, 3, 1, 2, 2)):
            with self.subTest(shape=shape):
                b, d, c, h, w = shape
                k = [(i * 13 % 17 - 8) / 16 for i in range(cout * (c // groups) * kh * kw)]
                with tempfile.TemporaryDirectory(dir=self.tmp.name) as folder:
                    x, ref = coreml_fixture.reference(folder, runner, shape, cout, k, kh, kw, dy, dx, groups)
                net = Net(c, h, w)
                net.net["x"].update(BatchSize=b, InputDepth=d)
                net.add("r", unit("Neuron", "x", {"Type": "ReLU"}), out=True)
                p = self.conv_params(net, k, kh, kw)
                p.update(Dilation=[dy, dx])
                net.add("c", unit("Conv", "r", p, OutputChannels=cout, NumGroups=groups), out=True)
                for annotated in (False, True):
                    if annotated:
                        net.net["r"]["Params"]["DebugName"] = "activation"
                        net.net["c"].update(SourceLine=123, UnrelatedMetadata={"key": "value"})
                        p["Comment"] = "anisotropic"
                    r, outs = self.run_graph(net, x)
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.check_coreml(outs, ref)

    def check_coreml(self, outs, ref):
        self.assertEqual(len(outs), 2)
        for got, expected in zip(outs, ref):
            self.close(got, expected)

    def test_coreml_fp16_overflow(self):
        # GGML accumulates/returns float32. This case specifically exercises
        # the CPU helper's half conversion with a finite Core ML oracle.
        sys.path.insert(0, str(SRC.parents[1] / "anegraph" / "tests"))
        try:
            import coreml_fixture
        finally:
            sys.path.pop(0)
        with tempfile.TemporaryDirectory(dir=self.tmp.name) as folder:
            runner = coreml_fixture.build_reference(folder)
            k = [8192.] * 17 + [-8192.] * 17
            x, ref = coreml_fixture.reference(folder, runner, [2, 3, 1, 1, 17], 2, k, 1, 17, 1, 1, 1)
        net = Net(1, 1, 17)
        net.net["x"].update(BatchSize=2, InputDepth=3)
        net.add("r", unit("Neuron", "x", {"Type": "ReLU"}), out=True)
        net.add("c", unit("Conv", "r", self.conv_params(net, k, 1, 17), OutputChannels=2), out=True)
        self.assertTrue(all(math.isfinite(v) for v in ref[1]))
        self.assertGreater(max(ref[1]), 65504)
        self.assertLess(min(ref[1]), -65504)
        for fp32 in (True, False):
            run, outs = CExecutor.run_graph(self, net, x, fp32)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(outs[0], ref[0])
            self.assertEqual(outs[1], [v if fp32 or abs(v) <= 65504 else math.copysign(math.inf, v) for v in ref[1]])

    def test_wide_dilated_layers(self):
        # Three independent regressions. Dilation used to be silently ignored.
        for w, width, dx in ((9, 3, 2), (20, 17, 1), (38, 17, 2)):
            with self.subTest(width=width, dx=dx):
                net = Net(1, 2, w)
                k = [float((i % 5) - 2) for i in range(width)]
                p = self.conv_params(net, k, 1, width)
                p.update(Dilation=[1, dx], DebugName="horizontal")
                net.add("c", unit("Conv", "x", p, OutputChannels=1, SourceLine=9), out=True)
                x = [float(i % 11 - 5) for i in range(w * 2)]
                r, outs = self.run_graph(net, x)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.close(outs[0], [sum(v * x[y*w + j + i*dx] for i, v in enumerate(k))
                                     for y in range(2) for j in range(w - (width-1)*dx)])

    def test_wide_windows_and_steps(self):
        net = Net(1, 1, 65)
        net.add("avg", unit("Pooling", "x", {"KernelWidth": 65, "KernelHeight": 1, "Type": "Avg"}), out=True)
        p = self.conv_params(net, [1], 1, 1)
        p.update(Step=[1, 16], PadLeft=16, PadRight=16)
        net.add("c", unit("Conv", "x", p, OutputChannels=1), out=True)
        r, outs = self.run_graph(net, list(range(1, 66)))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(outs, [[33.], [0., 1., 17., 33., 49., 65., 0.]])

    def test_geometry_is_data(self):
        for bad in ({"Step": ["2", 1]}, {"PadLeft": 1 << 32}, {"Dilation": [0, 1]},
                    {"Dilation": [1, 1 << 40]}, {"Dilation": [2]}, {"KernelDepth": 2},
                    {"KernelHeight": (1 << 63) - 1}, {"KernelWidth": 1 << 31}):
            with self.subTest(bad=bad):
                net = Net(1, 2, 2)
                p = self.conv_params(net, [1, 1], 1, 2)
                p.update(bad, Comment="a window")
                net.add("c", unit("Conv", "x", p, OutputChannels=1), out=True)
                self.refused(net, "Conv geometry")
        net = Net(1, 2, 2)
        p = self.conv_params(net, [1], 1, 1)
        p.update(KernelHeight=16384, KernelWidth=16384, PadBot=16382, PadRight=16382)
        net.add("c", unit("Conv", "x", p, OutputChannels=2), out=True)
        self.refused(net, "Conv kernel size")
        for key in ("ConstantByteOffset", "ConstantRowStride", "ConstantPlaneStride"):
            net = Net(1, 2, 2)
            net.constant("k", [1.] * 4, 1, 2, 2)
            net.net["k"][key] = (1 << 63) - 1
            net.add("s", unit("ScaledElementWise", ["x", "k"], {"Type": "Add"}), out=True)
            self.refused(net, "constant k")

    def test_batch_depth_planes(self):
        for batch, depth in ((2, 1), (1, 3), (2, 3)):
            with self.subTest(batch=batch, depth=depth):
                net = Net(2, 1, 2)
                net.net["x"].update(BatchSize=batch, InputDepth=depth)
                net.add("a", unit("Neuron", "x", {"Type": "ReLU", "Comment": "keep"}), out=True)
                net.add("c", unit("Conv", "a", self.conv_params(net, [2., -1.], 1, 1), OutputChannels=1), out=True)
                x = list(range(-1, batch * depth * 4 - 1))
                a = [max(0, v) for v in x]
                r, outs = self.run_graph(net, x)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.close(outs[0], a)
                self.close(outs[1], [2*a[i] - a[i + depth*2]
                                     for b in range(batch) for i in range(b*4*depth, b*4*depth + depth*2)])

    def test_reshape_depth_and_batch(self):
        net = Net(2, 3, 4)
        net.add("s", unit("Reshape", "x", {"ReshapedBatch": 2, "ReshapedDepth": 3, "ReshapedChannel": 2,
                                           "ReshapedHeight": 2, "ReshapedWidth": 1}), out=True)
        net.add("r", unit("Reduction", "s", {"Type": "Sum", "Dimension": ["Channel"]}), out=True)
        net.add("b", unit("ScaledElementWise", ["s", "r"], {"Type": "Add"}), out=True)
        net.add("v", unit("InputView", "b", {"Dimension": "Channel", "Offset": 1, "Size": 1}), out=True)
        net.add("t", unit("Transpose", "s", {"TransposeDimensions": [
            {"TransposeDestinationDimension": "Height", "TransposeSourceDimension": "Channel", "DebugName": "h"},
            {"TransposeDestinationDimension": "Channel", "TransposeSourceDimension": "Height", "Comment": "c"}]}), out=True)
        x = list(range(24))
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        sums = [x[i] + x[i+6] for i in range(24) if i % 12 < 6]
        added = [v + sums[i//12 * 6 + i%6] for i, v in enumerate(x)]
        self.assertEqual(outs, [x, sums, added, added[6:12] + added[18:],
                                [x[b*12 + c*6 + d*2 + h] for b in range(2) for h in range(2)
                                 for d in range(3) for c in range(2)]])

    def test_volume_axes(self):
        net = Net(2, 1, 2)
        net.net["x"].update(BatchSize=2, InputDepth=3)
        net.add("hi", unit("Reduction", "x", {"Type": "Max", "Dimension": ["Depth", "Batch"]}), out=True)
        net.add("lo", unit("Reduction", "x", {"Type": "Min", "Dimension": ["Channel", "Width"]}), out=True)
        net.add("sum", unit("Reduction", "x", {"Type": "Sum", "Dimension": ["Batch", "Channel"]}), out=True)
        net.add("t", unit("Transpose", "x", {"TransposeDimensions": [
            {"TransposeSourceDimension": "Batch", "TransposeDestinationDimension": "Depth", "SourceLine": 8},
            {"TransposeSourceDimension": "Depth", "TransposeDestinationDimension": "Batch"}]}), out=True)
        net.add("v", unit("InputView", "t", {"Dimension": "Batch", "Offset": 1, "Size": 2}), out=True)
        net.add("join", unit("Concat", ["x", "x"], {"Dimension": "Depth"}), out=True)
        net.add("s", unit("Softmax", "x", {"Dimension": "Depth"}), out=True)
        x = list(range(-12, 12))
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.close(outs[0], [4, 5, 10, 11])
        self.close(outs[1], [-12, -10, -8, 0, 2, 4])
        self.close(outs[2], [sum(x[j::6]) for j in range(6)])
        t = [x[b*12+c*6+d*2+w] for d in range(3) for c in range(2) for b in range(2) for w in range(2)]
        self.close(outs[3], t)
        self.close(outs[4], t[8:])
        self.close(outs[5], [v for j in range(0, 24, 6) for v in x[j:j+6]*2])
        e = [math.exp(2*i) for i in range(3)]
        self.close(outs[6], [v/sum(e) for v in e for _ in range(2)]*4)

    def test_volume_pad_and_channel_scale(self):
        net = Net(2, 1, 2)
        net.add("a", unit("GOC", "x", {"BiasScalar": half_bits(1), "BiasScaleGroupData": {
            "ScaleCount": 2, "ScaleIndex": 1, "ScaleType": "Float16", "ScaleOffset": net.weights([2, 3])}}), out=True)
        net.add("p", unit("Padding", "a", {"PadBatchFront": 1, "PadBack": 1, "PadChannelFront": 1,
                                           "PadLeft": 1, "PaddingInfo": [
                                               {"PaddingMode": "Background", "Coordinate": "Depth", "DebugName": "z"}]}), out=True)
        r, outs = self.run_graph(net, [1, 2, 3, 4])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(outs[0], [4, 6, 12, 15])
        self.assertEqual(outs[1], [0]*24 + [0, 4, 6, 0, 0, 0, 0, 12, 15, 0, 0, 0])

    def test_packed_strided_convolution(self):
        net = Net(2, 5, 4)
        net.net["x"].update(BatchSize=2, InputDepth=3)
        p = self.conv_params(net, [1, 2, 3, 4, 5, 6], 3, 1)
        p.update(Step=[3, 1], PadTop=1, PadBot=2, Dilation=[2, 1])
        net.add("c", unit("Conv", "x", p, OutputChannels=1), out=True)
        x = [i % 23 - 11 for i in range(240)]
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        expected = []
        for b in range(2):
            for d in range(3):
                for y in range(2):
                    for w in range(4):
                        value = 0
                        for c in range(2):
                            for tap in range(3):
                                row = y*3 - 1 + tap*2
                                if 0 <= row < 5:
                                    value += (c*3 + tap + 1) * x[(((b*2+c)*3+d)*5+row)*4+w]
                        expected.append(value)
        self.close(outs[0], expected)

    def test_volume_two_sided_broadcast(self):
        net = Net(2, 2, 1)
        net.net["x"].update(BatchSize=2, InputDepth=3)
        net.constant("k", [1., 2., 3., 4., 5.], 1, 1, 5)
        net.add("a", unit("ScaledElementWise", ["k", "x"], {"Type": "Mult"}), out=True)
        net.add("v", unit("InputView", "x", {"Dimension": "Depth", "Offset": 1, "Size": 1}))
        net.add("s", unit("ScaledElementWise", ["a", "v"], {"Type": "Add"}), out=True)
        x = list(range(-12, 12))
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.close(outs[0], [v*w for v in x for w in range(1, 6)])
        self.close(outs[1], [v*w + x[i//6*6 + 2 + i%2] for i, v in enumerate(x) for w in range(1, 6)])

    def test_volume_channel_tables_and_matmul(self):
        net = Net(2, 2, 2)
        net.net["x"].update(BatchSize=2, InputDepth=3)
        net.add("s", unit("GOC", "x", {"BiasScalar": half_bits(1), "BiasScaleGroupData": {
            "ScaleCount": 2, "ScaleIndex": 1, "ScaleType": "Float16", "ScaleOffset": net.weights([2, 3])}}), out=True)
        net.add("m", unit("MatrixMultiplication", ["s", "x"]), out=True)
        x = [i % 9 - 4 for i in range(48)]
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        scaled = [(v+1)*(2 + i//12%2) for i, v in enumerate(x)]
        self.close(outs[0], scaled)
        self.close(outs[1], [sum(scaled[i//2*2+k] * x[i//24*24+k*12+i%12] for k in range(2)) for i in range(48)])

    def test_wide_shape_overflow(self):
        for attrs in (dict(BatchSize=1 << 48), dict(InputDepth=-1), dict(InputDepth=0),
                      dict(BatchSize=16384, InputDepth=16384),
                      dict.fromkeys(("BatchSize", "InputChannels", "InputDepth", "InputHeight", "InputWidth"), 16384)):
            net = Net(1, 2, 2)
            net.net["x"].update(attrs)
            net.add("r", unit("Neuron", "x", {"Type": "ReLU"}), out=True)
            self.refused(net, "input 0 description")
        net = Net(1, 2, 2)
        net.add("r", unit("Reshape", "x", dict.fromkeys(
            ("ReshapedBatch", "ReshapedChannel", "ReshapedDepth", "ReshapedHeight", "ReshapedWidth"), 16384)), out=True)
        self.refused(net, "Reshape params")

    def test_conv_stride_pad_bias(self):
        cin, h, w, cout = 2, 5, 6, 3
        x = [f16(((i * 37) % 23 - 11) / 8) for i in range(cin * h * w)]
        k = [f16(((i * 13) % 17 - 8) / 16) for i in range(cout * cin * 9)]
        bias = [f16(v) for v in (0.5, -1.25, 2.0)]
        net = Net(cin, h, w)
        net.add("t", unit("Conv", "x", self.conv_params(net, k, 3, 3, stride=2, pad=1), OutputChannels=cout))
        net.add("c", unit("GOC", "t", {"BiasScaleGroupData": {"BiasOffset": net.weights(bias), "BiasIndex": 1,
                                                              "BiasCount": cout, "BiasType": "Float16"}}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        oh, ow = 3, 3
        exp = []
        for o in range(cout):
            for oy in range(oh):
                for ox in range(ow):
                    s = bias[o]
                    for c in range(cin):
                        for i in range(3):
                            for j in range(3):
                                iy, ix = oy * 2 + i - 1, ox * 2 + j - 1
                                if 0 <= iy < h and 0 <= ix < w:
                                    s += x[(c * h + iy) * w + ix] * k[((o * cin + c) * 3 + i) * 3 + j]
                    exp.append(s)
        self.assertEqual(len(outs[0]), len(exp))
        for a, b in zip(outs[0], exp):
            self.assertAlmostEqual(a, b, places=4)

    def test_channelwise_sigmoid_pool_broadcast(self):
        c, h, w = 3, 4, 4
        x = [f16(((i * 29) % 19 - 9) / 4) for i in range(c * h * w)]
        k = [f16(((i * 7) % 11 - 5) / 8) for i in range(c * 9)]
        net = Net(c, h, w)
        net.add("d", unit("Conv", "x", self.conv_params(net, k, 3, 3, pad=1, kind="ChannelWiseConv"), OutputChannels=c, NumGroups=c))
        net.add("p", unit("Reduction", "d", {"Type": "Avg", "Dimension": ["Width", "Height"]}))
        net.add("s", unit("Neuron", "p", {"Type": "SigmoidHighPrecision"}))
        net.add("m", unit("ScaledElementWise", ["d", "s"], {"Type": "Mult"}))
        net.add("a", unit("ScaledElementWise", ["m", "x"], {"Type": "Add"}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        d = []
        for ch in range(c):
            for oy in range(h):
                for ox in range(w):
                    s = 0.0
                    for i in range(3):
                        for j in range(3):
                            iy, ix = oy + i - 1, ox + j - 1
                            if 0 <= iy < h and 0 <= ix < w:
                                s += x[(ch * h + iy) * w + ix] * k[(ch * 3 + i) * 3 + j]
                    d.append(s)
        exp = []
        for ch in range(c):
            plane = d[ch * h * w:(ch + 1) * h * w]
            g = 1 / (1 + math.exp(-sum(plane) / len(plane)))
            exp += [v * g + x[ch * h * w + i] for i, v in enumerate(plane)]
        for a, b in zip(outs[0], exp):
            self.assertAlmostEqual(a, b, places=4)

    def test_fp16_rounding(self):
        net = Net(1, 1, 1)
        net.add("c", unit("Conv", "x", self.conv_params(net, [f16(1 / 3)], 1, 1), OutputChannels=1), out=True)
        r, outs = self.run_graph(net, [1.0], fp32=False)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(outs[0][0], f16(f16(1 / 3)))

    def refused(self, net, text):
        r, _ = self.run_graph(net, [0.0] * 4)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("refused", r.stderr)
        self.assertIn(text, r.stderr)

    def test_unknown_kind_refused(self):
        net = Net(1, 2, 2)
        net.add("u", unit("UnknownUnit", "x", {"Type": "Bilinear"}), out=True)
        self.refused(net, "unit kind")

    def test_weights_outside_file_refused(self):
        net = Net(1, 2, 2)
        p = self.conv_params(net, [1.0], 1, 1)
        p["KernelOffset"] = 1 << 30
        net.add("c", unit("Conv", "x", p, OutputChannels=1), out=True)
        self.refused(net, "outside file")

    def test_huge_kernel_count_refused(self):
        net = Net(1, 2, 2)
        net.add("c", unit("Conv", "x", self.conv_params(net, [1.0], 1, 1), OutputChannels=1 << 20), out=True)
        self.refused(net, "Conv geometry")

    def test_extra_compiler_annotations(self):
        net = Net(1, 2, 2)
        net.add("r", unit("Neuron", "x", {"Type": "ReLU", "DebugName": "hidden"}, SourceLine=7))
        net.add("s", unit("ScaledElementWise", ["r", "x"], {"Type": "Add", "Scale": 14336, "Annotation": 1}))
        net.add("v", unit("InputView", "s", {"Dimension": "Width", "Offset": 1, "Size": 1, "Comment": "right"}), out=True)
        r, outs = self.run_graph(net, [1.0, -2.0, 3.0, 4.0])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.close(outs[0], [-1., 4.])

    def test_unknown_param_and_bad_bottom_refused(self):
        net = Net(1, 2, 2)
        p = self.conv_params(net, [1.0], 1, 1)
        p["KernelMode"] = "Sparse"
        net.add("c", unit("Conv", "x", p, OutputChannels=1), out=True)
        self.refused(net, "kernel mode")
        net = Net(1, 2, 2)
        net.add("c", unit("Neuron", "nope", {"Type": "ReLU"}), out=True)
        self.refused(net, "unknown input")

    def test_shape_mismatch_refused(self):
        net = Net(2, 2, 2)
        net.add("p", unit("Conv", "x", self.conv_params(net, [1.0] * 6, 1, 1), OutputChannels=3))
        net.add("a", unit("ScaledElementWise", ["p", "x"], {"Type": "Add"}), out=True)
        r, _ = self.run_graph(net, [0.0] * 8)
        self.assertEqual(r.returncode, 1)
        self.assertIn("elementwise shapes", r.stderr)

    def close(self, got, want, places=4):
        self.assertEqual(len(got), len(want))
        for a, b in zip(got, want):
            self.assertAlmostEqual(a, b, places=places)

    def test_gain_offset_order_and_8bit_kernel(self):
        # (conv(x, int8 kernel) + bias) * scale, then (v + 3) * float16(1/6)
        x = [f16(v) for v in (0.5, -1.0, 2.0, 0.25)]                  # [2, 1, 2]
        k = [-128, 127, 3, -7, 0, 64]                                 # [3, 2, 1, 1]
        bias, scale = [10.0, -20.0, 5.0], [0.5, 0.25, 2.0]
        net = Net(2, 1, 2)
        net.add("t", unit("Conv", "x", {"KernelGroupReuse": False, "KernelHeight": 1, "KernelWidth": 1, "KernelIndex": 1,
                                        "KernelMode": "Dense", "KernelOffset": net.weights(k, "b"), "KernelType": "Int8",
                                        "Step": [1, 1], "Type": "Conv"}, OutputChannels=3))
        net.add("g", unit("GOC", "t", {"BiasScaleGroupData": {
            "BiasOffset": net.weights(bias), "BiasIndex": 1, "BiasCount": 3, "BiasType": "Float16",
            "ScaleOffset": net.weights(scale, "f"), "ScaleIndex": 1, "ScaleCount": 3, "ScaleType": "Float32"}}))
        net.add("s", unit("GOC", "g", {"BiasScalar": 16896, "ScaleScalar": 12629}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        sixth = f16(1 / 6)
        want = []
        for o in range(3):
            for j in range(2):
                v = (k[o * 2] * x[j] + k[o * 2 + 1] * x[2 + j] + bias[o]) * scale[o]
                want.append((v + 3.0) * sixth)
        self.close(outs[0], want, places=3)

    def test_neurons(self):
        x = [-5.0, -1.0, 0.0, 0.25, 2.0, 7.0]
        net = Net(1, 2, 3)
        net.add("c", unit("Neuron", "x", {"Type": "ClampedReLU", "ReluMin": -15360, "ReluMax": 17408}), out=True)   # [-4, 4]
        net.add("e", unit("GOC", "c", {"BiasScalar": 17920}))                                                    # + 6
        net.add("r", unit("Neuron", "e", {"Type": "Rsqrt"}), out=True)
        net.add("t", unit("Neuron", "x", {"Type": "Tanh"}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        clamp = [min(max(v, -4.0), 4.0) for v in x]
        self.close(outs[0], clamp)
        self.close(outs[1], [1 / math.sqrt(v + 6) for v in clamp])
        self.close(outs[2], [math.tanh(v) for v in x])

    def test_view_concat_reduce_max_constant(self):
        c, h, w = 4, 3, 5
        x = [f16(((i * 31) % 29 - 14) / 8) for i in range(c * h * w)]
        const = [f16(0.25), f16(-0.5)]
        net = Net(c, h, w)
        net.constant("k", const, 2, 1, 1)
        net.add("a", unit("InputView", "x", {"Dimension": "Channel", "Offset": 1, "Size": 2}))
        net.add("v", unit("InputView", "a", {"Dimension": "Width", "Offset": 2, "Size": 3}))
        net.add("m", unit("ScaledElementWise", ["v", "k"], {"Type": "Max"}))
        net.add("cat", unit("Concat", ["m", "v", "m"], {"Dimension": "Channel"}), out=True)
        net.add("sum", unit("Reduction", "cat", {"Type": "Sum", "Dimension": ["Channel"]}), out=True)
        net.add("avg", unit("Reduction", "cat", {"Type": "Avg", "Dimension": ["Width", "Height"]}), out=True)
        net.add("rows", unit("Concat", ["v", "v"], {"Dimension": "Height"}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        v = [[[x[((ch + 1) * h + i) * w + j + 2] for j in range(3)] for i in range(h)] for ch in range(2)]
        m = [[[max(v[ch][i][j], const[ch]) for j in range(3)] for i in range(h)] for ch in range(2)]
        cat = m + v + m
        flat = lambda t: [e for pl in t for row in pl for e in row]
        self.close(outs[0], flat(cat))
        self.close(outs[1], [sum(cat[ch][i][j] for ch in range(6)) for i in range(h) for j in range(3)])
        self.close(outs[2], [sum(sum(row) for row in pl) / (h * 3) for pl in cat])
        self.close(outs[3], flat([pl + pl for pl in v]))

    def test_pooling_and_resize(self):
        c, h, w = 2, 4, 6
        x = [f16(((i * 37) % 23 - 11) / 4) for i in range(c * h * w)]
        at = lambda ch, i, j: x[(ch * h + i) * w + j]
        grid = [{"Coordinate": "Height", "SamplingGridMode": "UnalignedCorners"},
                {"Coordinate": "Width", "SamplingGridMode": "UnalignedCorners"}]
        meth = [{"Coordinate": "Height", "SamplingMethod": "Linear"}, {"Coordinate": "Width", "SamplingMethod": "Linear"}]
        net = Net(c, h, w)
        net.add("avg", unit("Pooling", "x", {"AverageCountExcludePadding": False, "KernelHeight": 2, "KernelWidth": 2,
                                             "Step": [2, 2], "Type": "Avg"}), out=True)
        net.add("max", unit("Pooling", "x", {"KernelHeight": 3, "KernelWidth": 3, "Step": [1, 1], "Type": "Max", "PadTop": 1,
                                             "PadBot": 1, "PadLeft": 1, "PadRight": 1, "PaddingMode": "Zero"}), out=True)
        net.add("up", unit("Resize", "x", {"SamplingGridInfo": grid, "SamplingMethodInfo": meth, "ScaleFactorX": 2.0,
                                           "ScaleFactorY": 2.0}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.close(outs[0], [sum(at(ch, 2 * i + a, 2 * j + b) for a in (0, 1) for b in (0, 1)) / 4
                             for ch in range(c) for i in range(2) for j in range(3)])
        self.close(outs[1], [max(at(ch, i + a, j + b) for a in (-1, 0, 1) for b in (-1, 0, 1) if 0 <= i + a < h and 0 <= j + b < w)
                             for ch in range(c) for i in range(h) for j in range(w)])

        def lin(n_in, o):          # pixel centres aligned
            src = min(max((o + 0.5) / 2 - 0.5, 0), n_in - 1)
            lo = int(src)
            return lo, min(lo + 1, n_in - 1), src - lo
        want = []
        for ch in range(c):
            for oy in range(2 * h):
                y0, y1, wy = lin(h, oy)
                for ox in range(2 * w):
                    x0, x1, wx = lin(w, ox)
                    top = at(ch, y0, x0) * (1 - wx) + at(ch, y0, x1) * wx
                    bot = at(ch, y1, x0) * (1 - wx) + at(ch, y1, x1) * wx
                    want.append(top * (1 - wy) + bot * wy)
        self.close(outs[2], want)

    def test_pad_reshape_transpose_nearest(self):
        c, h, w = 2, 2, 3
        x = [float(i + 1) for i in range(c * h * w)]
        at = lambda ch, i, j: x[(ch * h + i) * w + j]
        grid = [{"Coordinate": "Height", "SamplingGridMode": "UnalignedCorners"},
                {"Coordinate": "Width", "SamplingGridMode": "UnalignedCorners"}]
        near = [{"Coordinate": "Height", "SamplingMethod": "NearestNeighbor"},
                {"Coordinate": "Width", "SamplingMethod": "NearestNeighbor"}]
        net = Net(c, h, w)
        net.add("pad", unit("Padding", "x", {"BackgroundValue": 0, "PadTop": 0, "PadBot": 1, "PadLeft": 2, "PadRight": 0,
                                             "PadChannelFront": 1, "PadChannelBack": 0, "PadFront": 0, "PadBack": 0,
                                             "PadBatchFront": 0, "PadBatchBack": 0,
                                             "PaddingInfo": [{"PaddingMode": "Background", "Coordinate": "Width"},
                                                             {"PaddingMode": "Background", "Coordinate": "Height"}]}), out=True)
        net.add("flat", unit("Reshape", "x", {"ReshapedBatch": 1, "ReshapedChannel": 2, "ReshapedDepth": 1,
                                              "ReshapedHeight": 1, "ReshapedWidth": 6}), out=True)
        net.add("swap", unit("Transpose", "flat", {"TransposeDimensions": [
            {"TransposeDestinationDimension": "Width", "TransposeSourceDimension": "Channel"},
            {"TransposeDestinationDimension": "Channel", "TransposeSourceDimension": "Width"}]}), out=True)
        net.add("up", unit("Resize", "x", {"SamplingGridInfo": grid, "SamplingMethodInfo": near, "ScaleFactorX": 2.0,
                                           "ScaleFactorY": 2.0}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        pad = [0.0] * (3 * 3 * 5)
        for ch in range(c):
            for i in range(h):
                for j in range(w):
                    pad[((ch + 1) * 3 + i) * 5 + j + 2] = at(ch, i, j)
        self.assertEqual(outs[0], pad)
        self.assertEqual(outs[1], x)
        self.assertEqual(outs[2], [x[ch * 6 + k] for k in range(6) for ch in range(2)])       # [6, 1, 2]
        self.assertEqual(outs[3], [at(ch, i // 2, j // 2) for ch in range(c) for i in range(2 * h) for j in range(2 * w)])

    def test_matmul_softmax_scaled_add(self):
        import math
        c, h, w = 2, 2, 3
        x = [f16(((i * 29) % 17 - 8) / 4) for i in range(c * h * w)]
        at = lambda ch, i, j: x[(ch * h + i) * w + j]
        net = Net(c, h, w)
        # t = x with channel and width swapped: [3, 2, 2]; mm[c, h, w] = sum_k x[c, h, k] * t[k, h, w]
        net.add("t", unit("Transpose", "x", {"TransposeDimensions": [
            {"TransposeDestinationDimension": "Width", "TransposeSourceDimension": "Channel"},
            {"TransposeDestinationDimension": "Channel", "TransposeSourceDimension": "Width"}]}))
        net.add("mm", unit("MatrixMultiplication", ["x", "t"], OutputChannels=2), out=True)
        net.add("sm", unit("Softmax", "x", {"SubtractMax": True, "Dimension": "Width"}), out=True)
        net.add("sc", unit("Softmax", "x", {"SubtractMax": True, "Dimension": "Channel"}), out=True)
        net.add("half", unit("ScaledElementWise", ["x", "x"], {"Type": "Add", "Scale": half_bits(0.25)}), out=True)
        r, outs = self.run_graph(net, x)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.close(outs[0], [sum(at(ch, i, k) * at(j, i, k) for k in range(w)) for ch in range(c) for i in range(h) for j in range(c)])
        def soft(v):
            e = [math.exp(a - max(v)) for a in v]
            return [a / sum(e) for a in e]
        self.close(outs[1], [s for ch in range(c) for i in range(h) for s in soft([at(ch, i, j) for j in range(w)])])
        sc = [[soft([at(ch, i, j) for ch in range(c)]) for j in range(w)] for i in range(h)]
        self.close(outs[2], [sc[i][j][ch] for ch in range(c) for i in range(h) for j in range(w)])
        self.assertEqual(outs[3], [v * 0.5 for v in x])
        bad = Net(c, h, w)
        bad.add("mm", unit("MatrixMultiplication", ["x", "x"], OutputChannels=2), out=True)     # width 3 against 2 channels
        r, _ = self.run_graph(bad, x)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("MatrixMultiplication shapes", r.stderr + r.stdout)

    def test_pad_reshape_transpose_refusals(self):
        def one(kind, params):
            net = Net(2, 2, 3)
            net.add("u", unit(kind, "x", params), out=True)
            r, _ = self.run_graph(net, [0.0] * 12)
            self.assertNotEqual(r.returncode, 0, (kind, params))
            self.assertIn("refused", r.stderr + r.stdout)
        one("Padding", {"PadLeft": 1, "PaddingInfo": [{"PaddingMode": "Replication", "Coordinate": "Width"}]})
        one("Padding", {"PadLeft": 100000})
        one("Padding", {"PadBatchFront": -1})
        one("Reshape", {"ReshapedBatch": 1, "ReshapedChannel": 5, "ReshapedDepth": 1, "ReshapedHeight": 1, "ReshapedWidth": 3})
        one("Transpose", {"TransposeDimensions": [{"TransposeDestinationDimension": "Width", "TransposeSourceDimension": "Channel"}]})

    def test_new_refusals(self):
        cases = ((unit("Neuron", "x", {"Type": "ClampedReLU", "ReluMin": 0}), "Neuron params"),
                 (unit("GOC", "x", {"BiasScalar": 70000}), "scalar"),
                 (unit("InputView", "x", {"Dimension": "Channel", "Offset": 1, "Size": 9, "Comment": "outside"}), "view"),
                 (unit("Reduction", "x", {"Type": "UnknownReduction", "Dimension": ["Channel"]}), "unit kind"),
                 (unit("Resize", "x", {"SamplingGridInfo": [], "SamplingMethodInfo": [], "ScaleFactorX": 2.0,
                                       "ScaleFactorY": 2.0}), "Resize sampling"),
                 (unit("Pooling", "x", {"KernelHeight": 9, "KernelWidth": 9, "Type": "Max"}), "Pooling geometry"),
                 (unit("Concat", ["x", "nope"], {"Dimension": "Channel"}), "unknown input"))
        for u, text in cases:
            net = Net(1, 2, 2)
            net.add("u", u, out=True)
            self.refused(net, text)
        net = Net(1, 2, 2)
        net.constant("k", [1.0], 1, 1, 1)
        net.net["k"]["ConstantByteOffset"] = 1 << 40
        net.add("u", unit("ScaledElementWise", ["x", "k"], {"Type": "Add"}), out=True)
        self.refused(net, "constant k")


if __name__ == "__main__":
    unittest.main()
