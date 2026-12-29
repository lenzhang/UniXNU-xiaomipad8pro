#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for anegraph.graph on synthetic graphs (no vendor model files)."""
import plistlib
import sys
import tempfile
import unittest
from pathlib import Path

try:
    import numpy as np
except ModuleNotFoundError as exc:
    if __name__ == "__main__":
        class _MissingNumpy(unittest.TestCase):
            def test_numpy(self):
                self.skipTest(str(exc))
        unittest.main()
    raise unittest.SkipTest(str(exc)) from exc

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from anegraph.graph import Graph, Unsupported  # noqa: E402


def unit(kind, bottom, params=None, **extra):
    d = {"Type": kind, "Bottom": bottom, "OutputType": "Float16", "Name": "n", "EspressoLayerName": "l",
         "UnescapedName": "n", "UnescapedBottom": bottom}
    if params is not None:
        d["Params"] = params
    d.update(extra)
    return d


class Builder:
    def __init__(self, c, h, w):
        self.blob = bytearray(b"\0" * 8)   # a non-zero first offset
        self.net = {"Inputs": ["x"], "Outputs": [], "Units": [], "Weights": ["unused.weights", "net.additional.weights"],
                    "x": {"BatchSize": 1, "InputChannels": c, "InputHeight": h, "InputWidth": w, "InputInterleave": 1,
                          "InputType": "Float16", "InputPlaneStride": 64, "InputRowStride": 64}}

    def weights(self, a, dtype="<f2"):
        off = len(self.blob)
        self.blob += np.asarray(a, dtype=dtype).tobytes()
        return off

    def add(self, name, u):
        self.net[name] = u
        self.net["Units"].append(name)

    def out(self, name):
        self.net[name + "@output"] = {"Bottom": name, "OutputType": "Float16"}
        self.net["Outputs"].append(name + "@output")

    def graph(self, d):
        with open(Path(d) / "net.plist", "wb") as f:
            plistlib.dump({"Networks": ["net"], "Version": "1.0.9", "net": self.net}, f, fmt=plistlib.FMT_BINARY)
        (Path(d) / "net.additional.weights").write_bytes(bytes(self.blob))
        return Graph(d)


def conv_ref(x, k, stride, pad, groups):
    cout, cg, kh, kw = k.shape
    xp = np.pad(x, ((0, 0), (pad, pad), (pad, pad)))
    oh = (x.shape[1] + 2 * pad - kh) // stride + 1
    ow = (x.shape[2] + 2 * pad - kw) // stride + 1
    y = np.zeros((cout, oh, ow), np.float64)
    og = cout // groups
    for o in range(cout):
        g = o // og
        for i in range(oh):
            for j in range(ow):
                y[o, i, j] = (xp[g * cg:(g + 1) * cg, i * stride:i * stride + kh, j * stride:j * stride + kw] * k[o]).sum()
    return y


class GraphTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.rng = np.random.default_rng(7)

    def tearDown(self):
        self.tmp.cleanup()

    def f16(self, *shape):
        return self.rng.standard_normal(shape).astype(np.float16).astype(np.float32)

    def conv_params(self, b, k, stride=1, pad=0, kind="Conv"):
        p = {"KernelGroupReuse": False, "KernelHeight": k.shape[2], "KernelWidth": k.shape[3], "KernelIndex": 1,
             "KernelMode": "Dense", "KernelOffset": b.weights(k), "KernelType": "Float16", "Step": [stride, stride],
             "Type": kind}
        if pad:
            p.update(PadTop=pad, PadBot=pad, PadLeft=pad, PadRight=pad, PaddingMode="Zero")
        return p

    def test_batch_depth_dilation(self):
        b = Builder(2, 6, 37)
        b.net["x"].update(BatchSize=2, InputDepth=3)
        k = self.f16(3, 2, 2, 17)
        p = self.conv_params(b, k)
        p.update(Dilation=[2, 2], DebugName="spatial")
        b.add("y", unit("Conv", "x", p, OutputChannels=3, SourceLine=7))
        b.add("s", unit("Reshape", "y", {"ReshapedBatch": 3, "ReshapedDepth": 2, "ReshapedChannel": 3,
                                         "ReshapedHeight": 5, "ReshapedWidth": 4, "Comment": "flat order"}))
        b.out("s")
        graph = b.graph(self.tmp.name)
        self.assertEqual(graph.input_shape("x"), (2, 2, 3, 6, 37))
        x = self.f16(*graph.input_shape("x"))
        result = graph.run({"x": x}, fp16=False, keep=True)
        taps = np.lib.stride_tricks.sliding_window_view(x, (3, 33), axis=(3, 4))
        y = np.einsum("bcdhwrs,ocrs->bodhw", taps[..., ::2, ::2], k, dtype=np.float64)
        np.testing.assert_allclose(result["y"], y, atol=2e-5, rtol=1e-5)
        np.testing.assert_array_equal(result["s"], result["y"].reshape(3, 3, 2, 5, 4))
        self.assertEqual(graph.net["y"]["Params"]["DebugName"], "spatial")
        self.assertEqual(graph.net["y"]["SourceLine"], 7)
        self.assertEqual(graph.net["s"]["Params"]["Comment"], "flat order")

    def test_volume_axes(self):
        b = Builder(2, 1, 2)
        b.net["x"].update(BatchSize=2, InputDepth=3)
        b.add("hi", unit("Reduction", "x", {"Type": "Max", "Dimension": ["Depth", "Batch"]}))
        b.add("lo", unit("Reduction", "x", {"Type": "Min", "Dimension": ["Channel", "Width"]}))
        b.add("t", unit("Transpose", "x", {"TransposeDimensions": [
            {"TransposeSourceDimension": "Batch", "TransposeDestinationDimension": "Depth", "Comment": "in"},
            {"TransposeSourceDimension": "Depth", "TransposeDestinationDimension": "Batch"}]}))
        b.add("p", unit("Padding", "t", {"PadBatchFront": 1, "PadBack": 1, "PadLeft": 1}))
        b.add("v", unit("InputView", "p", {"Dimension": "Batch", "Offset": 1, "Size": 3}))
        b.add("join", unit("Concat", ["v", "v"], {"Dimension": "Depth"}))
        b.out("join")
        x = self.f16(2, 2, 3, 1, 2)
        y = b.graph(self.tmp.name).run({"x": x}, keep=True)
        np.testing.assert_array_equal(y["hi"], x.max(axis=(0, 2)))
        np.testing.assert_array_equal(y["lo"], x.min(axis=(1, 4), keepdims=True))
        v = np.pad(x.swapaxes(0, 2), ((0, 0), (0, 0), (0, 1), (0, 0), (1, 0)))
        np.testing.assert_array_equal(y["join"], np.concatenate([v, v], axis=2))

    def test_window_and_volume_overflow(self):
        b = Builder(1, 2, 3)
        p = self.conv_params(b, np.ones((1, 1, 1, 2)))
        b.add("y", unit("Conv", "x", p, OutputChannels=1))
        b.out("y")
        for attrs in ({"Dilation": [1, 0]}, {"KernelDepth": 3}, {"PadLeft": 1 << 32}, {"Step": [1, "2"]}):
            b.net["y"]["Params"] = dict(p, **attrs)
            with self.assertRaises(Unsupported):
                b.graph(self.tmp.name).run({"x": np.ones((1, 2, 3))})
        b.net["x"].update(BatchSize=16384, InputDepth=16384)
        with self.assertRaises(Unsupported):
            b.graph(self.tmp.name).input_shape("x")

    def test_conv_stride_pad_bias(self):
        x, k, bias = self.f16(3, 10, 12), self.f16(5, 3, 3, 3), self.f16(5)
        b = Builder(3, 10, 12)
        b.add("c_tmp", unit("Conv", "x", self.conv_params(b, k, stride=2, pad=1), OutputChannels=5))
        b.add("c", unit("GOC", "c_tmp", {"BiasScaleGroupData": {"BiasOffset": b.weights(bias), "BiasIndex": 1,
                                                                "BiasCount": 5, "BiasType": "Float16"}}))
        b.out("c")
        y = b.graph(self.tmp.name).run({"x": x}, fp16=False)["c@output"]
        ref = conv_ref(x, k, 2, 1, 1) + bias[:, None, None]
        self.assertEqual(y.shape, (5, 5, 6))
        np.testing.assert_allclose(y, ref, rtol=1e-5, atol=1e-5)

    def test_channelwise_and_grouped(self):
        x = self.f16(4, 6, 6)
        kd, kg = self.f16(4, 1, 3, 3), self.f16(6, 2, 1, 1)
        b = Builder(4, 6, 6)
        b.add("d", unit("Conv", "x", self.conv_params(b, kd, pad=1, kind="ChannelWiseConv"), OutputChannels=4, NumGroups=4))
        b.add("g", unit("Conv", "d", self.conv_params(b, kg), OutputChannels=6, NumGroups=2))
        b.out("g")
        y = b.graph(self.tmp.name).run({"x": x}, fp16=False)["g@output"]
        ref = conv_ref(conv_ref(x, kd, 1, 1, 4), kg, 1, 0, 2)
        np.testing.assert_allclose(y, ref, rtol=1e-4, atol=1e-4)

    def test_squeeze_excite_shape(self):
        x = self.f16(3, 4, 5)
        b = Builder(3, 4, 5)
        b.add("p", unit("Reduction", "x", {"Type": "Avg", "Dimension": ["Width", "Height"]}))
        b.add("s", unit("Neuron", "p", {"Type": "SigmoidHighPrecision"}))
        b.add("m", unit("ScaledElementWise", ["x", "s"], {"Type": "Mult"}))
        b.add("a", unit("ScaledElementWise", ["m", "x"], {"Type": "Add"}))
        b.out("a")
        y = b.graph(self.tmp.name).run({"x": x}, fp16=False)["a@output"]
        s = 1 / (1 + np.exp(-x.mean(axis=(1, 2), keepdims=True)))
        np.testing.assert_allclose(y, x * s + x, rtol=1e-5, atol=1e-6)

    def test_fp16_rounding_applied(self):
        x = np.full((1, 1, 1), 1.0, np.float32)
        b = Builder(1, 1, 1)
        b.add("c", unit("Conv", "x", self.conv_params(b, np.full((1, 1, 1, 1), 1 / 3)), OutputChannels=1))
        b.out("c")
        y = b.graph(self.tmp.name).run({"x": x})["c@output"]
        self.assertEqual(float(y[0, 0, 0]), float(np.float16(np.float16(1 / 3))))

    def test_refusals(self):
        b = Builder(1, 2, 2)
        b.add("u", unit("Resize", "x", {"Type": "Bilinear"}))
        b.out("u")
        g = b.graph(self.tmp.name)
        self.assertEqual(len(g.check()), 1)
        with self.assertRaises(Unsupported):
            g.run({"x": np.zeros((1, 2, 2), np.float32)})

    def test_weights_out_of_file(self):
        b = Builder(1, 2, 2)
        p = self.conv_params(b, np.ones((1, 1, 1, 1)))
        p["KernelOffset"] = 1 << 20
        b.add("c", unit("Conv", "x", p, OutputChannels=1))
        b.out("c")
        with self.assertRaises(Unsupported):
            b.graph(self.tmp.name).run({"x": np.zeros((1, 2, 2), np.float32)})

    def test_extra_compiler_annotations(self):
        net = Builder(1, 2, 2)
        net.add("r", unit("Neuron", "x", {"Type": "ReLU", "DebugName": "hidden"}, SourceLine=7))
        net.add("s", unit("ScaledElementWise", ["r", "x"], {"Type": "Add", "Scale": 14336, "Annotation": 1}))
        net.add("v", unit("InputView", "s", {"Dimension": "Width", "Offset": 1, "Size": 1, "Comment": "right"}))
        net.out("v")
        x = np.array([[[1., -2.], [3., 4.]]], dtype=np.float32)
        y = net.graph(self.tmp.name).run({"x": x})["v@output"]
        np.testing.assert_array_equal(y, [[[-1.], [4.]]])

    def test_unknown_param_refused(self):
        b = Builder(1, 2, 2)
        p = self.conv_params(b, np.ones((1, 1, 1, 1)))
        p["KernelMode"] = "Sparse"
        b.add("c", unit("Conv", "x", p, OutputChannels=1))
        b.out("c")
        self.assertTrue(b.graph(self.tmp.name).check())

    def test_gain_offset_order_and_8bit_kernel(self):
        # y = (conv(x, int8 kernel) + bias) * scale: the order the system runtime was measured to use
        x = self.f16(2, 3, 3)
        k = self.rng.integers(-128, 128, size=(3, 2, 1, 1)).astype(np.int8)
        bias = np.array([10, -20, 5], np.float16)
        scale = np.array([0.5, 0.25, 2], np.float16)
        b = Builder(2, 3, 3)
        b.add("t", unit("Conv", "x", {"KernelGroupReuse": False, "KernelHeight": 1, "KernelWidth": 1, "KernelIndex": 1,
                                      "KernelMode": "Dense", "KernelOffset": b.weights(k, "i1"), "KernelType": "Int8",
                                      "Step": [1, 1], "Type": "Conv"}, OutputChannels=3))
        b.add("g", unit("GOC", "t", {"BiasScaleGroupData": {
            "BiasOffset": b.weights(bias), "BiasIndex": 1, "BiasCount": 3, "BiasType": "Float16",
            "ScaleOffset": b.weights(scale.astype("<f4"), "<f4"), "ScaleIndex": 1, "ScaleCount": 3, "ScaleType": "Float32"}}))
        b.add("s", unit("GOC", "g", {"BiasScalar": 16896, "ScaleScalar": 12629}))   # (v + 3) * float16(1/6)
        b.out("s")
        y = b.graph(self.tmp.name).run({"x": x}, fp16=False)["s@output"]
        want = (conv_ref(x, k.astype(np.float64), 1, 0, 1) + bias[:, None, None].astype(np.float64)) * scale[:, None, None]
        want = (want + 3.0) * float(np.float16(1 / 6))
        np.testing.assert_allclose(y, want, rtol=1e-5, atol=1e-5)

    def test_neurons(self):
        x = np.array([-5, -1, 0, 0.25, 2, 7], np.float16).reshape(1, 2, 3)
        b = Builder(1, 2, 3)
        b.add("c", unit("Neuron", "x", {"Type": "ClampedReLU", "ReluMin": -15360, "ReluMax": 17408}))   # [-4, 4]
        b.add("e", unit("GOC", "c", {"BiasScalar": 17920}))                                          # + 6
        b.add("r", unit("Neuron", "e", {"Type": "Rsqrt"}))
        b.add("t", unit("Neuron", "x", {"Type": "Tanh"}))
        for n in ("c", "r", "t"):
            b.out(n)
        out = b.graph(self.tmp.name).run({"x": x}, fp16=False)
        xf = x.astype(np.float64)
        np.testing.assert_allclose(out["c@output"], np.clip(xf, -4, 4))
        np.testing.assert_allclose(out["r@output"], 1 / np.sqrt(np.clip(xf, -4, 4) + 6), rtol=1e-6)
        np.testing.assert_allclose(out["t@output"], np.tanh(xf), rtol=1e-6)

    def test_view_concat_reduce_max_constant(self):
        x = self.f16(4, 3, 5)
        const = self.f16(2, 1, 1)
        b = Builder(4, 3, 5)
        off = b.weights(const)
        b.net["Constants"] = ["k"]
        b.net["k"] = {"ConstantByteOffset": off, "ConstantChannels": 2, "ConstantHeight": 1, "ConstantWidth": 1,
                      "ConstantIndex": 1, "ConstantInterleave": 1, "ConstantName": "k", "ConstantPlaneStride": 2,
                      "ConstantRowStride": 2, "ConstantType": "Float16"}
        b.add("a", unit("InputView", "x", {"Dimension": "Channel", "Offset": 1, "Size": 2}))
        b.add("w", unit("InputView", "a", {"Dimension": "Width", "Offset": 2, "Size": 3}))
        b.add("m", unit("ScaledElementWise", ["w", "k"], {"Type": "Max"}))
        b.add("cat", unit("Concat", ["m", "w", "m"], {"Dimension": "Channel"}))
        b.add("sum", unit("Reduction", "cat", {"Type": "Sum", "Dimension": ["Channel"]}))
        b.add("avg", unit("Reduction", "cat", {"Type": "Avg", "Dimension": ["Width", "Height"]}))
        for n in ("cat", "sum", "avg"):
            b.out(n)
        out = b.graph(self.tmp.name).run({"x": x}, fp16=False)
        w = x[1:3, :, 2:5].astype(np.float64)
        m = np.maximum(w, const.astype(np.float64))
        cat = np.concatenate([m, w, m], axis=0)
        np.testing.assert_allclose(out["cat@output"], cat, rtol=1e-6)
        np.testing.assert_allclose(out["sum@output"], cat.sum(axis=0, keepdims=True), rtol=1e-5, atol=1e-6)
        np.testing.assert_allclose(out["avg@output"], cat.mean(axis=(1, 2), keepdims=True), rtol=1e-5, atol=1e-6)

    def test_pooling_and_resize(self):
        x = self.f16(2, 4, 6)
        grid = [{"Coordinate": "Height", "SamplingGridMode": "UnalignedCorners"},
                {"Coordinate": "Width", "SamplingGridMode": "UnalignedCorners"}]
        meth = [{"Coordinate": "Height", "SamplingMethod": "Linear"}, {"Coordinate": "Width", "SamplingMethod": "Linear"}]
        b = Builder(2, 4, 6)
        b.add("avg", unit("Pooling", "x", {"AverageCountExcludePadding": False, "KernelHeight": 2, "KernelWidth": 2,
                                           "Step": [2, 2], "Type": "Avg"}))
        b.add("max", unit("Pooling", "x", {"KernelHeight": 3, "KernelWidth": 3, "Step": [1, 1], "Type": "Max",
                                           "PadTop": 1, "PadBot": 1, "PadLeft": 1, "PadRight": 1, "PaddingMode": "Zero"}))
        b.add("up", unit("Resize", "x", {"SamplingGridInfo": grid, "SamplingMethodInfo": meth, "ScaleFactorX": 2.0,
                                         "ScaleFactorY": 2.0}))
        b.add("down", unit("Resize", "x", {"SamplingGridInfo": grid, "SamplingMethodInfo": meth,
                                           "ScaleFactorX": 0.5000001, "ScaleFactorY": 0.5000001}))
        for n in ("avg", "max", "up", "down"):
            b.out(n)
        out = b.graph(self.tmp.name).run({"x": x}, fp16=False)
        xf = x.astype(np.float64)
        np.testing.assert_allclose(out["avg@output"], xf.reshape(2, 2, 2, 3, 2).mean(axis=(2, 4)), rtol=1e-6, atol=1e-7)
        xp = np.pad(xf, ((0, 0), (1, 1), (1, 1)), constant_values=-np.inf)
        want = np.stack([[[xp[c, i:i + 3, j:j + 3].max() for j in range(6)] for i in range(4)] for c in range(2)])
        np.testing.assert_allclose(out["max@output"], want)
        up = out["up@output"]
        self.assertEqual(up.shape, (2, 8, 12))
        # pixel centres aligned: output 0 is the edge, output 1 = 0.75 * in[0] + 0.25 * in[1]
        np.testing.assert_allclose(up[:, 0, 0], xf[:, 0, 0], rtol=1e-6)
        np.testing.assert_allclose(up[:, 0, 1], 0.75 * xf[:, 0, 0] + 0.25 * xf[:, 0, 1], rtol=1e-5, atol=1e-6)
        np.testing.assert_allclose(up[:, 3, 0], 0.75 * xf[:, 1, 0] + 0.25 * xf[:, 2, 0], rtol=1e-5, atol=1e-6)
        # exact halving averages each 2x2 block
        np.testing.assert_allclose(out["down@output"], xf.reshape(2, 2, 2, 3, 2).mean(axis=(2, 4)), rtol=1e-4, atol=1e-5)

    def test_pad_reshape_transpose_nearest_and_pixel_input(self):
        x = np.arange(1, 13, dtype=np.float32).reshape(2, 2, 3)
        grid = [{"Coordinate": "Height", "SamplingGridMode": "UnalignedCorners"},
                {"Coordinate": "Width", "SamplingGridMode": "UnalignedCorners"}]
        near = [{"Coordinate": "Height", "SamplingMethod": "NearestNeighbor"},
                {"Coordinate": "Width", "SamplingMethod": "NearestNeighbor"}]
        b = Builder(2, 2, 3)
        b.net["x"].update({"InputType": "UInt8", "InputInterleave": 2})
        b.add("pad", unit("Padding", "x", {"BackgroundValue": 0, "PadBot": 1, "PadLeft": 2, "PadChannelFront": 1,
                                           "PaddingInfo": [{"PaddingMode": "Background", "Coordinate": "Width"}]}))
        b.add("flat", unit("Reshape", "x", {"ReshapedBatch": 1, "ReshapedChannel": 2, "ReshapedDepth": 1,
                                            "ReshapedHeight": 1, "ReshapedWidth": 6}))
        b.add("swap", unit("Transpose", "flat", {"TransposeDimensions": [
            {"TransposeDestinationDimension": "Width", "TransposeSourceDimension": "Channel"},
            {"TransposeDestinationDimension": "Channel", "TransposeSourceDimension": "Width"}]}))
        b.add("up", unit("Resize", "x", {"SamplingGridInfo": grid, "SamplingMethodInfo": near, "ScaleFactorX": 2.0,
                                         "ScaleFactorY": 2.0}))
        for n in ("pad", "flat", "swap", "up"):
            b.out(n)
        with tempfile.TemporaryDirectory() as d:
            g = b.graph(d)
            self.assertEqual(g.check(), [])
            self.assertEqual(g.input_layout("x"), ("UInt8", 2))
            out = g.run({"x": x})
        np.testing.assert_array_equal(out["pad@output"], np.pad(x, ((1, 0), (0, 1), (2, 0))))
        np.testing.assert_array_equal(out["flat@output"], x.reshape(2, 1, 6))
        np.testing.assert_array_equal(out["swap@output"], x.reshape(2, 1, 6).transpose(2, 1, 0))
        np.testing.assert_array_equal(out["up@output"], x.repeat(2, axis=1).repeat(2, axis=2))
        for kind, params in (("Padding", {"PadLeft": 1, "PaddingInfo": [{"PaddingMode": "Replication", "Coordinate": "Width"}]}),
                             ("Reshape", {"ReshapedBatch": 1, "ReshapedChannel": 5, "ReshapedDepth": 1, "ReshapedHeight": 1,
                                          "ReshapedWidth": 3}),
                             ("Transpose", {"TransposeDimensions": [{"TransposeDestinationDimension": "Width",
                                                                     "TransposeSourceDimension": "Channel"}]})):
            b = Builder(2, 2, 3)
            b.add("u", unit(kind, "x", params))
            b.out("u")
            with tempfile.TemporaryDirectory() as d:
                with self.assertRaises(Unsupported):
                    b.graph(d).run({"x": x})

    def test_matmul_softmax_scaled_add(self):
        import struct
        x = self.f16(2, 2, 3)
        b = Builder(2, 2, 3)
        b.add("t", unit("Transpose", "x", {"TransposeDimensions": [
            {"TransposeDestinationDimension": "Width", "TransposeSourceDimension": "Channel"},
            {"TransposeDestinationDimension": "Channel", "TransposeSourceDimension": "Width"}]}))
        b.add("mm", unit("MatrixMultiplication", ["x", "t"], OutputChannels=2))
        b.add("sm", unit("Softmax", "x", {"SubtractMax": True, "Dimension": "Channel"}))
        b.add("half", unit("ScaledElementWise", ["x", "x"], {"Type": "Add", "Scale": struct.unpack("<h", struct.pack("<e", 0.25))[0]}))
        for n in ("mm", "sm", "half"):
            b.out(n)
        with tempfile.TemporaryDirectory() as d:
            g = b.graph(d)
            self.assertEqual(g.check(), [])
            out = g.run({"x": x}, fp16=False)
        np.testing.assert_allclose(out["mm@output"], np.einsum("chk,jhk->chj", x, x), rtol=1e-6, atol=1e-6)
        e = np.exp(x - x.max(axis=0, keepdims=True))
        np.testing.assert_allclose(out["sm@output"], e / e.sum(axis=0, keepdims=True), rtol=1e-6)
        np.testing.assert_array_equal(out["half@output"], x * 0.5)
        bad = Builder(2, 2, 3)
        bad.add("mm", unit("MatrixMultiplication", ["x", "x"], OutputChannels=2))
        bad.out("mm")
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(Unsupported):
                bad.graph(d).run({"x": x})

    def test_new_refusals(self):
        for u, text in ((unit("Neuron", "x", {"Type": "ClampedReLU", "ReluMin": 0}), "Neuron params"),
                        (unit("GOC", "x", {"BiasScalar": 70000}), "scalar"),
                        (unit("InputView", "x", {"Dimension": "Channel", "Offset": 1, "Size": 9, "Comment": "outside"}), "view"),
                        (unit("Reduction", "x", {"Type": "UnknownReduction", "Dimension": ["Channel"]}), "Reduction params"),
                        (unit("Resize", "x", {"SamplingGridInfo": [], "SamplingMethodInfo": [], "ScaleFactorX": 2.0,
                                              "ScaleFactorY": 2.0}), "Resize sampling"),
                        (unit("Concat", ["x", "nope"], {"Dimension": "Channel"}), "unknown input")):
            b = Builder(2, 2, 2)
            b.add("u", u)
            b.out("u")
            with tempfile.TemporaryDirectory() as d:
                with self.assertRaisesRegex(Unsupported, text):
                    b.graph(d).run({"x": np.zeros((2, 2, 2), np.float32)})


if __name__ == "__main__":
    unittest.main()
