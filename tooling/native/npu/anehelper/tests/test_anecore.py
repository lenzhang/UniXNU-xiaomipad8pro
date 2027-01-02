#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the helper's request handling behind a fake transport (ASan + UBSan): the folder naming rule, import
into the store, create / open / request, surface layout with strides, and the refusals. Requests are computed by the real
piano-ane-cpu in the system's runtime, from small networks in the older format and from ML Programs."""
import contextlib
import hashlib
import io
import json
import math
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hostbuild  # noqa: E402
from test_anegraph_c import Net, unit, f16  # noqa: E402
import test_anemil as mil  # noqa: E402
import test_anemil_reference as reference  # noqa: E402
import judge_sweep as judge  # noqa: E402

HERE = Path(__file__).resolve().parent
SRC = HERE.parent
KEY = '{"isegment":0,"inputs":{"x":{"shape":[4,3,1,2,1]}},"outputs":{}}'


def sha(s):
    return hashlib.sha256(s.encode()).hexdigest().upper()


def half_bits(v):
    return struct.unpack("<h", struct.pack("<e", v))[0]


def scalar(op, bottom, top, v):
    """A layer of the older format: bottom * v or bottom + v."""
    return {"type": "elementwise", "name": top, "top": top, "bottom": bottom, "operation": {"*": 3, "+": 2}[op], "alpha": v, "beta": 0, "fused_relu": 0,
            "weights": {}, "debug_info": top}


def act(mode, bottom, top):
    return {"type": "activation", "name": top, "top": top, "bottom": bottom, "mode": mode, "weights": {}, "debug_info": top}


class Espresso:
    """A network file in the older format, with its shape and weight files."""

    def __init__(self, layers, shapes, configurations=None, blobs=(), parameters=None):
        self.layers, self.shapes, self.configurations, self.blobs, self.parameters = layers, shapes, configurations, blobs, parameters

    @staticmethod
    def shape(s):
        n, c, h, w = s
        return {"n": n, "k": c, "h": h, "w": w, "_rank": 4}

    def write(self, folder, stem="model.espresso", mode=0o644):
        folder = Path(folder)
        folder.mkdir(parents=True, exist_ok=True)
        net = {"storage": stem + ".weights", "analyses": {}, "properties": {}, "format_version": 200, "metadata_in_weights": [], "layers": self.layers}
        if self.parameters is not None:
            net["numerical_parameters"] = self.parameters
        if self.configurations:
            net["configurations"] = {k: {"input_shapes": {b: self.shape(s) for b, s in v.items()}} for k, v in self.configurations.items()}
        text = json.dumps(net, indent=1).replace("\n ]", ",\n ]")                   # the system's own files have commas before a closing bracket
        (folder / (stem + ".net")).write_text(text)
        (folder / (stem + ".shape")).write_text(json.dumps({"layer_shapes": {k: self.shape(s) for k, s in self.shapes.items()}}))
        # The weight file: how many blobs, then the number and size of each (the first is an empty one), then their bytes.
        data = [b"\0" * 24] + list(self.blobs)
        head = struct.pack("<Q", len(data)) + b"".join(struct.pack("<QQ", i, len(b)) for i, b in enumerate(data))
        (folder / (stem + ".weights")).write_bytes(head + b"".join(data))
        for q in ("net", "shape", "weights"):
            os.chmod(folder / (stem + "." + q), mode)


def two_outputs(shape=(1, 2, 3, 4), scale=2.0, bias=1.0, **more):
    """picture -> x -> (out_9 = x * scale, out_10 = x + bias) -> tail. The program covers the middle: x is an inner value."""
    names = ("picture", "x", "out_9", "out_10", "tail")
    return Espresso([scalar("*", "picture", "x", 7.0), scalar("*", "x", "out_9", scale), scalar("+", "x", "out_10", bias), scalar("*", "out_9", "tail", 3.0)],
                    {k: shape for k in names}, **more)


class Core(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = str(Path(cls.tmp.name) / "anecore_sim")
        hostbuild.build(cls.exe, ("tests/anecore_sim.c",) + hostbuild.CORE)
        hostbuild.build(Path(cls.tmp.name) / "piano-ane-cpu", hostbuild.CPU_CHILD, include=hostbuild.INJECT)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def layout(self, root, model="two.mlmodelc", net_file=None, with_graph=True, strides=True, src_text=None, extra=None, network=None, source=None, key=KEY):
        """A model with a two-output network (out_9 = x * 2, out_10 = x + 1: byte order differs from the network's), and a
        daemon-shaped cache and compiler-input folder for the program made of its middle."""
        root = Path(root)
        model = source or str(root / "models" / model)
        source = model if model.endswith(".espresso.net") else model + "/model.espresso.net"
        (network or two_outputs()).write(Path(source).parent, Path(source).name[:-4])
        net = Net(2, 3, 4)
        if strides:
            net.net["x"].update({"InputRowStride": 64, "InputPlaneStride": 192})
        net.add("out_9", unit("GOC", "x", {"BiasScalar": half_bits(0.0), "ScaleScalar": half_bits(2.0)}, OutputChannels=2), out=True)
        net.add("out_10", unit("GOC", "x", {"BiasScalar": half_bits(1.0), "ScaleScalar": half_bits(1.0)}, OutputChannels=2), out=True)
        for name in ("out_9@output", "out_10@output"):
            net.net[name].update({"OutputInterleave": 1})
            if strides:
                net.net[name].update({"OutputRowStride": 64, "OutputPlaneStride": 192})
        if extra:
            extra(net)
        h1, h2 = sha(model), sha(key)
        cache = root / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / h1 / h2
        cache.mkdir(parents=True)
        (cache / "model.src").write_text(model if src_text is None else src_text)
        (cache / "model.hwx").write_bytes(b"\0" * 64)
        if with_graph:
            netpath = net_file or source
            g = root / "aned" / "tmp" / "some.client_platform" / sha(netpath) / h2
            g.mkdir(parents=True)
            net.write(g)
        (root / "aned" / "tmp").mkdir(exist_ok=True)
        (root / "out").mkdir(exist_ok=True)
        return h1 + "_" + h2

    def compiled(self, root, hwx="thing.H16.espresso.hwx", descriptors=None, network=None, net_stem="thing.espresso", weights=True, key=KEY):
        """A framework's network (net_stem.net / .shape / .weights) with a program compiled ahead of time beside it (hwx,
        made of descriptors: x -> out_9, out_10 of 1 x 2 x 3 x 4 by default), as 27.3 ships its frame enhancers, and the
        daemon's cache folder named after the compiled file's path, without a record. net_stem None: no network.
        Returns the cache identifier and the compiled file's path."""
        root = Path(root)
        folder = root / "System" / "Library" / "PrivateFrameworks" / "Thing.framework" / "Versions" / "A" / "Resources"
        folder.mkdir(parents=True)
        if net_stem:
            (network or two_outputs()).write(folder, net_stem)
            if not weights:
                (folder / (net_stem + ".weights")).unlink()
        if descriptors is None:
            descriptors = [mil.descriptor("x", (1, 2, 3, 4), False, procedure="0@default")] + [
                mil.descriptor(o + "@output", (1, 2, 3, 4), True, procedure="0@default") for o in ("out_9", "out_10")]
        path = folder / hwx
        path.write_bytes(mil.program(descriptors, subtype=7))
        h1, h2 = sha(str(path)), sha(key)
        (root / "aned" / "27X1" / "ModelAssetsCache" / "com.apple.thing" / h1 / h2).mkdir(parents=True)
        (root / "aned" / "tmp").mkdir(exist_ok=True)
        (root / "out").mkdir(exist_ok=True)
        return h1 + "_" + h2, str(path)

    def sim(self, root, cid, case, x=None, **env):
        """x: the values of the program's input, or a tuple with those of each input."""
        root = Path(root)
        args = [self.exe, str(root / "aned"), str(root / "store"), cid, str(root / "out"), case]
        if x is not None:
            for i, v in enumerate(x if isinstance(x, tuple) else (x,)):
                (root / ("%d.f32" % i)).write_bytes(struct.pack("<%df" % len(v), *v))
                args.append(str(root / ("%d.f32" % i)))
        r = subprocess.run(args, capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0", **env))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout

    def read(self, root, name, n):
        return list(struct.unpack("<%df" % n, (Path(root) / "out" / (name + ".f32")).read_bytes()))

    def test_create_open_request(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            x = [0.25 * i - 2 for i in range(24)]
            out = self.sim(d, cid, "ok", x)
            self.assertIn("create status=0x0 handle=set inputs=1 outputs=2 completes=1", out)
            self.assertIn("open status=0x0 reply=136", out)
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out)
            self.assertIn("surfaces still_mapped=0 outputs_untouched=0 of 2", out)
            self.assertEqual(self.read(d, "out_9", 24), [f16(v * 2) for v in x])
            self.assertEqual(self.read(d, "out_10", 24), [f16(v + 1) for v in x])       # symbol 0 by byte order
            self.assertIn("route=input-graph creates=1 requests=1 failed=0", out)
            self.assertIn("source=%s/models/two.mlmodelc" % d, out)
            self.assertRegex(out, r"request pid=200 process=app handle=0x\w+ id=\w+ ran=cpu procedure=0 ")
            # The store holds the graph under the cache identifier, and a second create needs no compiler input folder.
            self.assertTrue((Path(d) / "store" / cid / "net.plist").is_file())
            for p in (Path(d) / "aned" / "tmp").rglob("net.plist"):
                p.unlink()
            (Path(d) / "out" / "out_9.f32").unlink()
            out = self.sim(d, cid, "ok", x)
            self.assertIn("request status=0x0", out)
            self.assertIn("cpu-proof state=resting starts=0", out)                    # what the runtime said the first time stands

    def test_recompiled_model_replaces_the_store_entry(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            x = [1.0] * 24
            self.sim(d, cid, "ok", x)
            self.assertEqual(self.read(d, "out_9", 24), [2.0] * 24)
            # The compiler writes a new input graph for the same model path: out_9 = x * 4 now.
            g = next((Path(d) / "aned" / "tmp").rglob("net.plist"))
            p = plistlib.loads(g.read_bytes())
            p["net"]["out_9"]["Params"]["ScaleScalar"] = half_bits(4.0)
            g.write_bytes(plistlib.dumps(p, fmt=plistlib.FMT_BINARY))
            two_outputs(scale=4.0).write(Path(d) / "models" / "two.mlmodelc")
            os.utime(g, (2_000_000_000, 2_000_000_000))
            self.sim(d, cid, "ok", x)
            self.assertEqual(self.read(d, "out_9", 24), [4.0] * 24)
            self.assertEqual(sorted(q.name for q in (Path(d) / "store").iterdir()), sorted([cid, "run", "cache"]))

    KERNEL = struct.pack("<8f", 3.0, 0.0, 0.0, 5.0, 0.0, 0.0, 0.0, 0.0)

    def convolution(self):
        """out_9 = [3, 5] per channel times x, the kernel (2 x 2 x 1 x 1) in the model's weight file."""
        n = two_outputs(blobs=(self.KERNEL[:16],))
        n.layers[1] = {"type": "convolution", "name": "out_9", "top": "out_9", "bottom": "x", "K": 2, "C": 2, "Nx": 1, "Ny": 1, "n_groups": 1, "n_parallel": 1, "has_biases": 0,
                       "blob_weights": 1, "pad_l": 0, "pad_r": 0, "pad_t": 0, "pad_b": 0, "pad_mode": 0, "pad_value": 0, "pad_fill_mode": 0, "fused_relu": 0, "fused_tanh": 0,
                       "has_batch_norm": 0, "weights": {}, "debug_info": "out_9"}
        return n

    def test_model_weight_file(self):
        """The network's own weight file. It is read with the client's rights and cloned: a later change does not reach a program in use."""
        x = [1.0] * 24
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, network=self.convolution())
            out = self.sim(d, cid, "ok", x)
            self.assertIn("request status=0x0", out, out)
            self.assertEqual(self.read(d, "out_9", 24), [3.0] * 12 + [5.0] * 12)
            run = next((Path(d) / "store" / "run").iterdir())
            self.assertFalse((run / "net" / "model.espresso.weights").is_symlink())
            weights = Path(d) / "models" / "two.mlmodelc" / "model.espresso.weights"
            data = weights.read_bytes()
            weights.write_bytes(b"")
            self.assertEqual((run / "net" / "model.espresso.weights").read_bytes(), data)
            # A changed file is another program: proven anew, from the new content.
            weights.write_bytes(data.replace(struct.pack("<f", 3.0), struct.pack("<f", 9.0)))
            self.assertIn("request status=0x0", self.sim(d, cid, "ok", x))
            self.assertEqual(self.read(d, "out_9", 24), [9.0] * 12 + [5.0] * 12)
            self.assertEqual(len(list((Path(d) / "store" / "run").iterdir())), 2)

    def test_files_the_client_may_not_read(self):
        if os.geteuid() == 0:
            self.skipTest("root reads every file")
        for name, why in (("net", "the network model.espresso.net is not readable for the program's client"), ("weights", "the network's weight file model.espresso.weights is not readable")):
            with tempfile.TemporaryDirectory() as d:
                cid = self.layout(d, network=self.convolution())
                os.chmod(Path(d) / "models" / "two.mlmodelc" / ("model.espresso." + name), 0)
                out = self.sim(d, cid, "ok")
                self.assertIn("create status=0xe00002c7", out)
                self.assertIn("reason=" + why, out)

    def test_model_files_are_never_links(self):
        for name in ("net", "weights"):
            with tempfile.TemporaryDirectory() as d:
                cid = self.layout(d, network=self.convolution())
                f = Path(d) / "models" / "two.mlmodelc" / ("model.espresso." + name)
                f.rename(Path(d) / "elsewhere")
                f.symlink_to(Path(d) / "elsewhere")
                self.assertIn("is not readable", self.sim(d, cid, "ok"))

    def pixels(self, net, weights, mode="Dense"):
        """x is a picture of 4 bytes per pixel (B, G, R, A); the program turns it into the network's 3 channels."""
        matrix = [0, 0, 0.5, 0, 0, 0.25, 0, 0, 2, 0, 0, 0]                            # R, G, B with a factor each
        kernel = [v for v in matrix if v] if mode == "Sparse" else matrix
        params = {"KernelWidth": 1, "KernelHeight": 1, "KernelIndex": 0, "KernelOffset": 4, "KernelType": "Float16", "KernelMode": mode, "Type": "Conv", "KernelGroupReuse": False}
        if mode == "Sparse":
            params.update({"KernelMaskIndex": 1, "KernelMaskByteOffset": len(net.blob), "KernelCoeffCount": len(kernel)})
            net.blob += bytes([sum((matrix[i + k] != 0) << k for k in range(8) if i + k < 12) for i in (0, 8)])
        Path(weights).write_bytes(struct.pack("<2e%de" % len(kernel), 0, 0, *kernel))
        net.net["Weights"] = [str(weights), "net.additional.weights"]
        net.net["x"].update({"InputChannels": 4, "InputHeight": 3, "InputWidth": 4, "InputType": "UInt8", "InputInterleave": 4, "InputRowStride": 64, "InputPlaneStride": 192})
        net.add("x_rgb", unit("Conv", "x", params, OutputChannels=3))
        bias = {"BiasScaleGroupData": {"BiasOffset": net.weights([10.0, 20.0, 30.0]), "BiasIndex": 1, "BiasCount": 3, "BiasType": "Float16"}}
        net.add("x_net", unit("GOC", "x_rgb", bias, OutputChannels=3))
        for out in ("out_9", "out_10"):
            net.net[out].update({"Bottom": "x_net", "OutputChannels": 3})

    def test_pixel_buffer_input(self):
        """An 8-bit input with its 4 channels side by side in a row: the colour matrix in front of the network belongs to
        the program. It is read by the rule for weight files the compiler names by path: with an unprivileged user's rights,
        and cloned into the store first on a volume that can change."""
        x = [float((7 * i) % 256) for i in range(48)]
        want = [v * f + b for (k, f, b) in ((2, 0.5, 10), (1, 0.25, 20), (0, 2, 30)) for v in x[12 * k:12 * k + 12]]
        for mode in ("Dense", "Sparse"):
            with tempfile.TemporaryDirectory() as d:
                w = Path(d) / "m.weights"
                cid = self.layout(d, network=two_outputs(shape=(1, 3, 3, 4)), extra=lambda net: self.pixels(net, w, mode))
                out = self.sim(d, cid, "ok", x)
                self.assertIn("request status=0x0", out, out)
                self.assertEqual(self.read(d, "out_9", 36), [f16(v * 2) for v in want])
                self.assertEqual(self.read(d, "out_10", 36), [f16(v + 1) for v in want])
                self.assertIn("outputs_untouched=2 of 2", self.sim(d, cid, "short-surface", x))
                self.assertEqual(len(list((Path(d) / "store" / cid).glob("weights-*"))), 1)
                w.write_bytes(b"")                                                    # the copy is independent
                self.assertIn("request status=0x0", self.sim(d, cid, "ok", x))
        if os.geteuid():
            with tempfile.TemporaryDirectory() as d:
                w = Path(d) / "m.weights"
                cid = self.layout(d, network=two_outputs(shape=(1, 3, 3, 4)), extra=lambda net: self.pixels(net, w))
                os.chmod(w, 0o600)                                                    # readable for us, not for everyone
                out = self.sim(d, cid, "ok", x)
                self.assertIn("reason=input x: colour matrix not readable", out)
                self.assertEqual(list((Path(d) / "store" / cid).glob("weights-*")), [])

    # ---- the cut: a program of inner values

    def test_outputs_in_whole_numbers(self):
        """An 8-bit output holds the network's value times the network's own number, halves up, clamped to the type; its
        channels may lie side by side. Without that number, or with one that cannot be right, the program is refused."""
        def graph(net):
            net.net["out_9@output"].update({"OutputType": "Int8"})
            net.net["out_10@output"].update({"OutputType": "UInt8", "OutputInterleave": 2})
        def steps(ratio, signed, **more):
            return dict({"qspec.is_signed": signed, "qspec.ratio_to_float_model": ratio, "qspec.compute_path": 2}, **more)
        good = {"x": steps(3.0, 1), "out_10": steps(0.5, 0), "out_9": steps(10.0, 1, interleave_factor=1)}
        x = [0.05 * i * (-1) ** i for i in range(8)] + [-7.0, -6.45, -6.4, 6.3, 6.35, 6.4, 600.0, 509.0, 508.0, -1.0, -2.0, 0.0, 1.0, 2.0, 3.0, 4.0]
        byte = lambda v, ratio, least: float(min(max(math.floor(f16(v * ratio) + 0.5), least), least + 255))  # noqa: E731
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, network=two_outputs(parameters=good), extra=graph)
            out = self.sim(d, cid, "ok", x)
            self.assertIn("request status=0x0", out, out)
            self.assertEqual(self.read(d, "out_9", 24), [byte(v * 2, 10.0, -128) for v in x])
            self.assertEqual(self.read(d, "out_10", 24), [byte(v + 1, 0.5, 0) for v in x])
            self.assertIn("outputs_untouched=2 of 2", self.sim(d, cid, "short-surface", x))
            out = self.sim(d, cid, "ok", [float("nan")] + x[1:])
            self.assertIn("has values that are no numbers", out)
            self.assertIn("outputs_untouched=2 of 2", out)
        bad = [None, {}, {"out_9": good["out_9"]}, dict(good, out_9={}), dict(good, out_9=steps(10.0, 0)), dict(good, out_10=steps(0.5, 1))]
        bad += [dict(good, out_9=steps(v, 1)) for v in (0, -1.0, 1e9, float("nan"), float("inf"))]
        for parameters in bad:
            with self.subTest(parameters), tempfile.TemporaryDirectory() as d:
                out = self.sim(d, self.layout(d, network=two_outputs(parameters=parameters), extra=graph), "ok")
                self.assertIn("create status=0xe00002c7 handle=0", out)
                self.assertRegex(out, "reason=output out_(9|10)@output: the network has no scale for its 8-bit values")
        for value, text in ([1], "numerical parameters has another form"), ({"out_9": 3}, "numerical parameters has another form"), (dict(good, out_9=steps("10", 1)), "number"), (dict(good, out_9=steps(True, 1)), "number"):
            with self.subTest(value), tempfile.TemporaryDirectory() as d:
                out = self.sim(d, self.layout(d, network=two_outputs(parameters=value), extra=graph), "ok")
                self.assertIn("create status=0xe00002c7 handle=0", out)
                self.assertRegex(out, "reason=network: " + text)

    def test_outputs_in_whole_numbers_by_procedure(self):
        """Each procedure's outputs have types of their own: what one gives as float16 another may give in 8 bits, with the
        network's number for it. Every 8-bit output of every procedure needs that number, for its own type."""
        def graph(*types):                                                            # of out_9, procedure by procedure
            def change(net):
                self.configured(net)
                for p, kind in zip(net.procedures, types):
                    p["OutputList"][0]["OutputType"] = kind
            return change
        def network(ratio=None, signed=0):
            number = {"qspec.is_signed": signed, "qspec.ratio_to_float_model": ratio}
            return two_outputs(configurations={k: {"picture": s} for k, s in self.CONFIGURATIONS.items()}, parameters=None if ratio is None else {"out_9": number})
        as_float = lambda v, ratio: f16(v * 2)  # noqa: E731
        as_byte = lambda v, ratio: float(min(max(math.floor(f16(f16(v * 2) * ratio) + 0.5), 0), 255))  # noqa: E731
        for types in (("Float16", "UInt8", "Float16"), ("Float16", "Float16", "UInt8"), ("UInt8", "Float16", "UInt8")):
            with self.subTest(served=types), tempfile.TemporaryDirectory() as d:
                cid = self.layout(d, network=network(10.0), extra=graph(*types))
                for number, count in enumerate((24, 8, 36)):
                    x = [0.5 * i - 1 for i in range(count)]
                    out = self.sim(d, cid, "ok", x, ANECORE_SIM_PROCEDURE=str(number))
                    self.assertIn("create status=0x0 handle=set inputs=3 outputs=6 completes=1", out)
                    self.assertIn("request status=0x0", out, out)
                    self.assertRegex(out, r"ran=cpu procedure=%d " % number)
                    self.assertEqual(self.read(d, "out_9", count), [(as_byte if types[number] == "UInt8" else as_float)(v, 10.0) for v in x])
                    self.assertEqual(self.read(d, "out_10", count), [f16(v + 1) for v in x])
        for types, parameters in ((("Float16", "UInt8", "Float16"), ()), (("Float16", "Float16", "UInt8"), ()), (("Float16", "Int8", "Float16"), (10.0, 0)),
                                  (("Int8", "UInt8", "Float16"), (10.0, 1)), (("Int8", "UInt8", "Float16"), (10.0, 0)), (("Float16", "Int8", "UInt8"), (10.0, 1))):
            with self.subTest(refused=types, parameters=parameters), tempfile.TemporaryDirectory() as d:
                out = self.sim(d, self.layout(d, network=network(*parameters), extra=graph(*types)), "ok")
                self.assertIn("create status=0xe00002c7 handle=0", out)
                self.assertIn("reason=output out_9@output: the network has no scale for its 8-bit values", out)

    def test_a_chain_of_operations(self):
        """One procedure, two networks of the list: the second reads a value of the first (BindingList), and each gives an
        output. The compiler cut one network in pieces; one cut of ours between the client's tensors computes both. What
        does not run from an earlier piece to a later one, under one name, is refused."""
        network = Espresso([scalar("*", "picture", "x", 7.0), scalar("*", "x", "middle", 2.0), scalar("+", "middle", "last", 1.0)], {k: (1, 2, 3, 4) for k in ("picture", "x", "middle", "last")})
        side = lambda o: {"%sName" % o: "x", "%sNameUnescaped" % o: "x", "%sType" % o: "Float16", "%sRowStride" % o: 64, "%sPlaneStride" % o: 192, "%sInterleave" % o: 1}  # noqa: E731
        def binding(a="S0", z="S1", value="middle", read="middle", unit="last"):
            return {"BindingBottom": {"OperationName": a, "Name": value}, "BindingTop": {"OperationName": z, "Name": unit, "Bottom": read}}
        def program():
            goc = {"BiasScalar": half_bits(0.0), "ScaleScalar": half_bits(2.0)}
            first = {"Units": ["middle"], "Weights": [], "middle": dict(unit("GOC", "x", goc, OutputChannels=2), Name="middle", UnescapedName="middle")}
            then = {"Units": ["last"], "Weights": [], "last": dict(unit("GOC", "middle", {"BiasScalar": half_bits(1.0)}, OutputChannels=2), Name="last", UnescapedName="last")}
            out = lambda name, op: dict(side("Output"), OutputName=name + "@output", OutputNameUnescaped=name, Name=name, OperationName=op)  # noqa: E731
            return {"Networks": ["net", "net", "net_1"], "net": first, "net_1": then, "ProcedureList": [{
                "Name": "C0,1,@default", "InputList": [dict(side("Input"), InputChannels=2, InputHeight=3, InputWidth=4, BatchSize=1, OperationName="S0", Name="middle")],
                "OutputList": [out("last", "S1"), out("middle", "S0")],
                "OperationList": [{"OperationName": "S0", "NetworkName": "net"}, {"OperationName": "S1", "NetworkName": "net_1"}], "BindingList": [binding()]}]}
        def run(d, change=None):
            cid, top = self.layout(d, network=network), program()
            if change:
                change(top, top["ProcedureList"][0])
            next((Path(d) / "aned" / "tmp").rglob("net.plist")).write_bytes(plistlib.dumps(top, fmt=plistlib.FMT_BINARY))
            return self.sim(d, cid, "ok", x)
        x = [0.25 * i - 2 for i in range(24)]
        for change in (None, lambda top, p: p["BindingList"].append(binding()), lambda top, p: top["net_1"]["last"].update(Bottom=["other", "middle"])):
            with tempfile.TemporaryDirectory() as d:
                out = run(d, change)
                self.assertIn("create status=0x0 handle=set inputs=1 outputs=2 completes=1", out)
                self.assertIn("request status=0x0", out, out)
                self.assertEqual(self.read(d, "middle", 24), [f16(v * 2) for v in x])
                self.assertEqual(self.read(d, "last", 24), [f16(v * 2 + 1) for v in x])
        steps = lambda n: [{"OperationName": "S%d" % i, "NetworkName": "net_1" if i else "net"} for i in range(n)]  # noqa: E731
        cases = (
            (lambda top, p: p.update(BindingList=[binding("S1", "S0")]), "binding 0 is not from an earlier operation to a later one"),            # a cycle
            (lambda top, p: p.update(BindingList=[binding("S0", "S0")]), "binding 0 is not from an earlier operation to a later one"),
            (lambda top, p: p["BindingList"].append(binding("S1", "S0")), "binding 1 is not from an earlier operation to a later one"),
            (lambda top, p: p.update(BindingList=[binding(z="S9")]), "binding 0 is not from an earlier operation to a later one"),
            (lambda top, p: p.update(BindingList=[7]), "binding 0 is not from an earlier operation to a later one"),
            (lambda top, p: p.update(BindingList=[binding(read="x")]), "binding 0 hands over a value under another name"),
            (lambda top, p: p.update(BindingList=[binding(value="x", read="x")]), "binding 0 hands over a value under another name"),
            (lambda top, p: p.update(BindingList=[binding(unit="none")]), "binding 0 hands over a value under another name"),
            (lambda top, p: top["net_1"]["last"].update(Bottom="other"), "binding 0 hands over a value under another name"),
            (lambda top, p: p.update(BindingList=[]), "an operation that reads nothing of an earlier one"),
            (lambda top, p: p.pop("BindingList"), "an operation that reads nothing of an earlier one"),
            (lambda top, p: p.update(BindingList=[binding()] * 4097), "a chain of 4097 bindings"),
            (lambda top, p: p.update(OperationList=steps(3)), "an operation that reads nothing of an earlier one"),
            (lambda top, p: p.update(OperationList=steps(17)), "a chain of 17 operations"),
            (lambda top, p: p["OperationList"][1].update(OperationName="S0"), "a chain: operation 1"),
            (lambda top, p: p["OperationList"][1].update(OperationName="S" * 200), "a chain: operation 1"),
            (lambda top, p: p["OperationList"][1].update(NetworkName="none"), "a chain: operation 1"),
            (lambda top, p: p["OperationList"][0].update(NetworkName=["net"]), "a chain: operation 0"),
            (lambda top, p: p.update(OperationList=[1, 2]), "a chain: operation 0"),
            (lambda top, p: p["InputList"][0].update(OperationName="S1"), "input 0 belongs to a later operation"),
            (lambda top, p: p["OutputList"][0].update(OperationName="S7"), "output 0 belongs to no operation"),
            (lambda top, p: p["OutputList"].append(3), "output 2 belongs to no operation"),
            (lambda top, p: top["ProcedureList"].append(dict(p, Name="C0,1,@wide")), "a program of 3 networks"),                              # known of one procedure only
            (lambda top, p: (top.update(Networks=["net"]), top["ProcedureList"].append(dict(p, Name="C0,1,@wide"))), "procedure 0"),
            (lambda top, p: p.update(OperationList=steps(1)), "a program of 3 networks"),
        )
        for i, (change, text) in enumerate(cases):
            with self.subTest(i, text=text), tempfile.TemporaryDirectory() as d:
                out = run(d, change)
                self.assertIn("create status=0xe00002c7 handle=0", out)
                self.assertRegex(out, "reason=.*" + re.escape(text))

    def test_judge_of_the_vision_list(self):
        line = 'vision %s revision=%s group=engine-only rc=%s result="%s"%s on_refusal="an NSError" compiles=0/0 loads=1/1 evals=2/2 networks=a ms=1/1\n'
        mac = line % ("A", "1", "ok", "1 [box 0.45,0.71 0.06x0.08]", "") + line % ("B", "1", "ok", "1 [print 9 sum 5000.0]", "") + line % ("C", "1", "revision-not-offered", "", "")
        with tempfile.TemporaryDirectory() as d:
            ours, there = Path(d) / "ours.txt", Path(d) / "mac.txt"
            there.write_text(mac)
            for change, wrong in (((), 0), (("0.45", "0.47"), 0), (("0.45", "0.49"), 1), (("5000.0", "5099.0"), 0), (("5000.0", "5200.0"), 1), (("1 [box", "2 [box"), 1), (("[box", "[face"), 1), (("vision A", "vision Z"), 1),
                                  (('rc=ok result="1 [box 0.45,0.71 0.06x0.08]"', 'rc=error result="" error="9 no plan"'), 1), (("vision", "nothing"), 1)):
                ours.write_text(mac.replace(*change) if change else mac)
                with self.subTest(change), contextlib.redirect_stdout(io.StringIO()) as said:
                    self.assertEqual(judge.vision(str(ours), str(there)), wrong)
                self.assertIn("judged=2", said.getvalue())

    def test_inner_inputs_are_taken(self):
        """The runtime ignores what is given to a value that is not an input of its network, without a word. So: change
        each input of a program and see its outputs change; and the whole network, not cut, is the negative."""
        shape = (1, 2, 3, 4)
        two = Espresso([scalar("*", "picture", "a", 2.0), scalar("*", "picture", "b", 3.0), dict(scalar("*", "a", "s", 1.0), bottom="a,b", operation=1), scalar("+", "s", "t", 1.0)],
                       {k: shape for k in ("picture", "a", "b", "s", "t")})

        def graph(net):
            net.net["Inputs"] = ["a", "b"]
            for k in ("a", "b"):
                net.net[k] = dict(net.net["x"], InputRowStride=64, InputPlaneStride=192)
            del net.net["x"]
            net.net["Units"].clear()
            net.net["Outputs"] = ["t@output"]
            net.net["s"] = unit("ElementWise", ["a", "b"], {"Type": "Mult"}, OutputChannels=2)
            net.net["t"] = unit("GOC", "s", {"BiasScalar": half_bits(1.0)}, OutputChannels=2)
            net.net["Units"] += ["s", "t"]
            net.net["t@output"] = {"Bottom": "t", "OutputType": "Float16", "OutputInterleave": 1, "OutputRowStride": 64, "OutputPlaneStride": 192}
        a, b = [0.5 * i for i in range(24)], [float(i % 5) for i in range(24)]
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, network=two, extra=graph)
            for u, v in ((a, b), (b, b), (a, a)):
                out = self.sim(d, cid, "ok", (u, v))
                self.assertIn("request status=0x0", out, out)
                self.assertEqual(self.read(d, "t", 24), [f16(p * q + 1) for p, q in zip(u, v)])
            # The same folder with the whole network in place of the cut one: the child must see it.
            run = next((Path(d) / "store" / "run").iterdir())
            cut = json.loads((run / "net" / "model.espresso.net").read_text())
            self.assertEqual([q["name"] for q in cut["layers"]], ["s", "t"])
            (run / "net" / "model.espresso.net").write_bytes((Path(d) / "models" / "two.mlmodelc" / "model.espresso.net").read_bytes())
            (run / "proof").unlink()
            self.assertIn("reason=the system runtime: picture: an input of the network that the program does not have", self.sim(d, cid, "ok", (a, b)))

    CONFIGURATIONS = {"small": (1, 2, 2, 2), "wide": (1, 2, 3, 6)}

    def configured(self, net):
        """Three procedures of one network: its default shape and two configurations, each with its own strides."""
        shapes = dict({"default": (1, 2, 3, 4)}, **self.CONFIGURATIONS)
        net.procedures = [{"Name": "0@" + k, "OperationList": [{"Name": "net", "Operation": "net"}],
                           "InputList": [{"BatchSize": 1, "InputName": "x", "InputNameUnescaped": "x", "InputChannels": c, "InputHeight": h, "InputWidth": w, "InputInterleave": 1,
                                          "InputType": "Float16", "InputRowStride": 64, "InputPlaneStride": 64 * h}],
                           "OutputList": [{"OutputName": o + "@output", "OutputNameUnescaped": o, "OutputInterleave": 1, "OutputType": "Float16", "OutputRowStride": 64, "OutputPlaneStride": 64 * h}
                                          for o in ("out_9", "out_10")]} for k, (_, c, h, w) in sorted(shapes.items())]

    def test_configurations_are_procedures(self):
        # The network's own input is "picture": its configurations name that one, not the program's inner input.
        network = two_outputs(configurations={k: {"picture": s} for k, s in self.CONFIGURATIONS.items()})
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, network=network, extra=self.configured)
            for number, (name, count) in enumerate((("0@default", 24), ("0@small", 8), ("0@wide", 36))):
                x = [0.5 * i - 3 for i in range(count)]
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_PROCEDURE=str(number))
                self.assertIn("create status=0x0 handle=set inputs=3 outputs=6 completes=1", out)
                self.assertIn("described procedure name=%s id=%d inputs=1 outputs=2 last_output_index=%d" % (name, number, 2 * number + 1), out)
                self.assertIn("request status=0x0", out, out)
                self.assertRegex(out, r"ran=cpu procedure=%d " % number)
                self.assertEqual(self.read(d, "out_9", count), [f16(v * 2) for v in x])
                self.assertEqual(self.read(d, "out_10", count), [f16(v + 1) for v in x])
                if not number:
                    self.assertRegex(out, r"cpu-proof state=\w+ starts=1 lost=0 builds=3 runs=0")
            proof = next((Path(d) / "store" / "run").iterdir()) / "proof"
            self.assertEqual(proof.read_text().split("\n")[0], "ran 3")
        with tempfile.TemporaryDirectory() as d:                                      # a procedure the network has no configuration for
            cid = self.layout(d, network=two_outputs(configurations={"small": {"picture": (1, 2, 2, 2)}}), extra=self.configured)
            self.assertIn("reason=the network has 1 of the program's 2 configurations", self.sim(d, cid, "ok"))

    def test_packed_network_files(self):
        """The system's larger network files are packed (a "pbz" container of LZFSE blocks)."""
        import ctypes
        lib = ctypes.CDLL("/usr/lib/libcompression.dylib")
        lib.compression_encode_buffer.restype = ctypes.c_size_t
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            f = Path(d) / "models" / "two.mlmodelc" / "model.espresso.net"
            text = f.read_bytes() + b" " * 70000
            block, parts = 1 << 16, []
            for i in range(0, len(text), block):
                piece = text[i:i + block]
                room = ctypes.create_string_buffer(len(piece) + 4096)
                n = lib.compression_encode_buffer(room, len(room), piece, len(piece), None, 0x801)
                self.assertGreater(n, 0)
                parts.append(struct.pack(">QQ", len(piece), n) + room.raw[:n])
            packed = b"pbze" + struct.pack(">Q", block) + b"".join(parts)
            f.write_bytes(packed)
            x = [0.5 * i for i in range(24)]
            out = self.sim(d, cid, "ok", x)
            self.assertIn("request status=0x0", out, out)
            self.assertEqual(self.read(d, "out_9", 24), [v * 2 for v in x])
            for bad in (packed[:-9], packed[:12] + b"\xff" * 16 + packed[28:], packed[:40] + b"\0" * 100 + packed[140:]):
                f.write_bytes(bad)
                self.assertIn("create status=0xe00002c7", self.sim(d, cid, "ok"))

    def test_trace_keeps_the_first_calls(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            (Path(d) / "trace").mkdir()
            os.environ["ANECORE_SIM_TRACE"] = str(Path(d) / "trace")
            try:
                out = self.sim(d, cid, "ok", [1.0] * 24, ANECORE_SIM_ROUNDS="3")
            finally:
                del os.environ["ANECORE_SIM_TRACE"]
            names = sorted(q.name for q in (Path(d) / "trace").iterdir())
            self.assertEqual(names, ["0001-p0-s2-args.bin", "0001-p0-s2-in.bin", "0001-p0-s2-out.bin", "0002-p0-s0-in.bin", "0002-p0-s0-reply.bin"])
            self.assertEqual((Path(d) / "trace" / "0001-p0-s2-args.bin").stat().st_size, 0xd88)
            self.assertEqual(out.count("trace 000"), 2)

    def test_network_file_model_and_repeat(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, model="vision/thing.espresso.net")
            out = self.sim(d, cid, "ok", [1.0] * 24, ANECORE_SIM_ROUNDS="3")
            self.assertEqual(out.count("request status=0x0 reply=64 completes=1 echo=1 state=4"), 3)
            self.assertIn("requests=3 failed=0", out)

    def test_subset_of_outputs(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "subset", [3.0] * 24)
            self.assertIn("request status=0x0", out)
            self.assertEqual(self.read(d, "out_10", 24), [4.0] * 24)
            self.assertFalse((Path(d) / "out" / "out_9.f32").exists())

    def test_request_refusals_write_nothing(self):
        for case, text in (("short-surface", "tensor needs"), ("dup-symbol", "named twice"), ("sym-range", "symbol index 4000")):
            with tempfile.TemporaryDirectory() as d:
                cid = self.layout(d)
                out = self.sim(d, cid, case, [1.0] * 24)
                self.assertIn("request status=0xe00002c2 reply=0 completes=1", out, case)
                self.assertIn(text, out, case)
                self.assertIn("surfaces still_mapped=0 outputs_untouched=2 of 2", out, case)
                self.assertIn("requests=1 failed=1", out, case)

    def test_shared_events(self):
        """A request with shared events, which the kext answered and held until its waits were reached: announced first, when
        the helper sets its failure message (internal error, state not done, the client's target) as the abort completion;
        then computed, its list never read (the kext's), and its outcome, a failure too, only by the completion message."""
        x = [1.0] * 24
        failure = "failure message set=1 result=0xe00002c9 target=1 transaction=1 handle=1 state=0"
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "events-answered", x)
            self.assertIn("request status=0x0 reply=0 completes=1 message=1 target=1 transaction=1 handle=1 state=4 event=0 result=0x0 list_reads=0\n" + failure, out)
            self.assertEqual(self.read(d, "out_10", 24), [2.0] * 24)
            self.assertNotIn("shared events", out)
            out = self.sim(d, cid, "events-answered-fail", x)
            self.assertIn("request status=0x0 reply=0 completes=1 message=1 target=1 transaction=1 handle=1 state=0 event=0 result=0xe00002c2 list_reads=0\n" + failure, out)
            self.assertIn("tensor needs", out)
            self.assertIn("surfaces still_mapped=0", out)
            # No target to send to: no failure message could be set, and the error Complete ends the call with nothing
            # (the kext counts it lost).
            out = self.sim(d, cid, "events-answered-no-target", x)
            self.assertIn("request status=0xe00002c7 reply=0 completes=1 message=0", out)
            self.assertIn("failure message set=0", out)
            self.assertIn("no completion target from its open, no failure message set", out)

    def test_unknown_handle(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "bad-handle", [1.0] * 24)
            self.assertIn("open status=0xe00002c2 reply=0", out)
            self.assertIn("request status=0xe00002c2 reply=0 completes=1", out)
            self.assertIn("outputs_untouched=2 of 2", out)

    def test_regular_path_after_create(self):
        # What the client library does after create: device state, status, the description buffer, prepare.
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "ok", [1.0] * 24)
            self.assertIn("regular open status=0x0 state=1", out)
            self.assertIn("direct open state=0", out)
            self.assertIn("status status=0x0 reply=128", out)
            self.assertIn("populate status=0x0 procedures=1 bytes=%d" % (3 * 0x294 + 0xb40), out)
            self.assertIn("described input 0 name=x bytes=", out)
            self.assertIn("described output 0 name=out_10@output", out)         # byte order: "out_10" before "out_9"
            self.assertIn("described output 1 name=out_9@output", out)
            self.assertIn("described procedure name=net id=0 inputs=1 outputs=2 last_output_index=1", out)
            self.assertIn("prepare status=0x0 reply=56 buffer_handle=0", out)
            # What a client that runs ML Programs without Core ML does before its first request.
            self.assertIn("\nmap status=0x0 reply=3112 addresses=0\n", out)
            self.assertIn("\nunmap status=0x0 reply=0\n", out)
            self.assertNotIn("unhandled", out)
            for case in ("map-many", "bad-handle"):
                out = self.sim(d, cid, case, [1.0] * 24)
                self.assertIn("\nmap status=0xe00002c2 reply=0 addresses=0\n", out)
                self.assertIn("\nunmap status=0xe00002c2 reply=0\n", out)

    def test_description_buffer_too_small_is_refused_untouched(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "populate-short", [1.0] * 24)
            self.assertIn("populate status=0xe00002c2", out)
            self.assertIn("description buffer absent or short", out)
            self.assertIn("request status=0x0", out)                             # the program itself still serves

    def test_prepare_of_an_unknown_program(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "prepare-bad-handle", [1.0] * 24)
            self.assertIn("prepare status=0xe00002c2 reply=0", out)

    def test_transport_refusals(self):
        # A control connection that is being replaced, or a request cancelled under a map, refuses the helper's calls.
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "copyout-fail", [1.0] * 24)
            self.assertIn("create status=0xe00002c7", out)
            self.assertIn("cannot write the create output", out)
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "map-fail", [1.0] * 24)
            self.assertIn("create status=0x0", out)
            self.assertIn("request status=0xe00002c2 reply=0 completes=1", out)
            self.assertIn("not mapped", out)
            self.assertIn("surfaces still_mapped=0 outputs_untouched=2 of 2", out)

    def test_destroy_forgets_the_program(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "destroy", [1.0] * 24)
            self.assertIn("destroy status=0x0", out)
            self.assertIn("request status=0xe00002c2", out)

    def test_request_without_wait_gets_a_completion_message(self):
        # The caller's scalar 0: the call returns at once and the result is the 13-word message the 27.3 library reads
        # (state word 4 = done, transaction and handle split in halves), sent to the target its own open named.
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            x = [0.25 * i - 2 for i in range(24)]
            out = self.sim(d, cid, "no-wait", x)
            self.assertIn("request status=0x0 reply=0 completes=1 message=1 target=1 transaction=1 handle=1 state=4 event=0", out)
            self.assertEqual(self.read(d, "out_9", 24), [f16(v * 2) for v in x])
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "no-wait-no-target", [0.5] * 24)
            self.assertIn("request status=0xe00002c7 reply=0 completes=1 message=0", out)
            self.assertIn("no completion target from its open", out)
            self.assertIn("surfaces still_mapped=0 outputs_untouched=2 of 2", out)

    def test_identifier_from_the_program_path(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "id-in-path", [0.5] * 24)
            self.assertIn("create status=0x0 handle=set inputs=1 outputs=2 completes=1", out)
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out)
            self.assertTrue((Path(d) / "store" / cid / "net.plist").is_file())

    def test_create_refusals(self):
        cases = (
            ("no-id", {}, "no cache identifier in the create arguments"),
            ("copyin-fail", {}, "cannot read the create arguments"),
            ("ok", {"with_graph": False}, "no compiler input graph on disk"),
            ("ok", {"src_text": "/somewhere/else.mlmodelc"}, "source record does not hash to the program folder"),
            ("ok", {"strides": False}, "input x: no usable surface strides"),
        )
        for case, kw, text in cases:
            with tempfile.TemporaryDirectory() as d:
                cid = self.layout(d, **kw)
                out = self.sim(d, cid, case)
                self.assertIn("create status=0xe00002c7 handle=0 inputs=0 outputs=0 completes=1", out, text)
                self.assertIn(text, out)
                if case == "ok":
                    self.assertIn("route=refused creates=1 requests=0", out)
                    self.assertIn("reason=" + text, out)
                self.assertFalse((Path(d) / "store" / cid).exists() and kw.get("with_graph") is False)

    # ---- a program compiled ahead of time (no record, no compiler input: its compiled file and the network beside it)

    PREFIX = "compiled ahead of time, no compiler input (%s): "

    def test_compiled_ahead_is_served_from_the_network_beside_it(self):
        for hwx, stem in (("thing.H16.espresso.hwx", "thing.espresso"), ("thing.H18G.espresso.hwx", "thing.espresso"), ("model.espresso.hwx", "model.espresso")):
            with self.subTest(hwx=hwx), tempfile.TemporaryDirectory() as d:
                cid, path = self.compiled(d, hwx=hwx, net_stem=stem)
                x = [0.25 * i - 2 for i in range(24)]
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_FILE=path)
                self.assertIn("create status=0x0 handle=set inputs=1 outputs=2 completes=1", out)
                self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out)
                self.assertEqual(self.read(d, "out_9", 24), [f16(v * 2) for v in x])
                self.assertEqual(self.read(d, "out_10", 24), [f16(v + 1) for v in x])
                net = str(Path(path).parent / (stem + ".net"))
                self.assertIn("route=compiled creates=1 requests=1 failed=0", out)
                self.assertIn(" id=%s source=%s\n" % (cid[:16], net), out)            # the judge's key: the network
                self.assertFalse((Path(d) / "store" / cid).exists())                  # nothing of it is kept but the run folder

    def test_compiled_ahead_with_configurations(self):
        # 27.3's cnn_frame_enhancer_96p: "0@default" and one procedure for each configuration of the network beside it.
        shapes = dict({"default": (1, 2, 3, 4)}, **self.CONFIGURATIONS)
        descriptors = [mil.descriptor(name, shape, name != "x", procedure="0@" + k) for k, shape in sorted(shapes.items()) for name in ("x", "out_9@output", "out_10@output")]
        network = two_outputs(configurations={k: {"picture": s} for k, s in self.CONFIGURATIONS.items()})
        with tempfile.TemporaryDirectory() as d:
            cid, path = self.compiled(d, descriptors=descriptors, network=network)
            for number, (name, count) in enumerate((("0@default", 24), ("0@small", 8), ("0@wide", 36))):
                x = [0.5 * i - 3 for i in range(count)]
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_PROCEDURE=str(number), ANECORE_SIM_FILE=path)
                self.assertIn("create status=0x0 handle=set inputs=3 outputs=6 completes=1", out)
                self.assertIn("described procedure name=%s id=%d inputs=1 outputs=2 last_output_index=%d" % (name, number, 2 * number + 1), out)
                self.assertRegex(out, r"ran=cpu procedure=%d " % number)
                self.assertEqual(self.read(d, "out_9", count), [f16(v * 2) for v in x])
                self.assertEqual(self.read(d, "out_10", count), [f16(v + 1) for v in x])
                self.assertIn("route=compiled", out)

    def test_compiled_ahead_refusals(self):
        x, y, z = (mil.descriptor(n, (1, 2, 3, 4), n != "x", procedure="0@default") for n in ("x", "out_9@output", "out_10@output"))
        def one(name, shape, output=False, dtype="fp16", procedure="0@default", interleave=1):
            return mil.descriptor(name, shape, output, dtype, interleave, procedure)
        pixel = bytearray(x)
        struct.pack_into("<I", pixel, 0x24, 875704438)
        cases = (
            # AppleDepth's camera input: 8-bit pixels whose conversion only the compiled program knows
            ({"descriptors": [one("x", (1, 4, 3, 4), dtype="uint8", interleave=4), y, z]}, "input x: 8-bit picture input, its conversion is only in the compiled program"),
            ({"descriptors": [bytes(pixel), y, z]}, "tensor x: element type 875704438 ('420v')"),        # the frame enhancers' bi-planar pixels
            ({"weights": False}, "no weight file thing.espresso.weights beside the network"),  # FRC, AppleDepth: the weights are only in the compiled file
            ({"net_stem": None}, "no network beside it to read"),
            ({"net_stem": "other.espresso"}, "no network beside it to read"),
            ({"hwx": "thing.v2.espresso.hwx"}, "no network beside it to read"),          # only a class tag (H16, H18G) is left out of the name
            ({"hwx": "thing.H.espresso.hwx"}, "no network beside it to read"),
            ({"descriptors": [x, y, z, one("x", (1, 2, 3, 6), procedure="0@wide"), one("out_9@output", (1, 2, 3, 6), True, procedure="0@wide")]},
             "configurations with different tensors"),
            ({"descriptors": [x, y, z, one("x", (1, 2, 3, 6), procedure="0@wide"), one("out_9@output", (1, 2, 3, 6), True, procedure="0@wide"),
                              one("out_10@output", (1, 2, 3, 6), True, procedure="0@wide")]}, "the network has no configurations"),
            # the network beside is another one: the CPU child's proof finds it out
            ({"descriptors": [one("x", (1, 2, 3, 5)), one("out_9@output", (1, 2, 3, 5), True), one("out_10@output", (1, 2, 3, 5), True)]}, "the system runtime: "),
            ({"descriptors": [x, y, one("elsewhere@output", (1, 2, 3, 4), True)]}, ""),
        )
        for kw, text in cases:
            with self.subTest(text=text or kw), tempfile.TemporaryDirectory() as d:
                cid, path = self.compiled(d, **kw)
                out = self.sim(d, cid, "ok", ANECORE_SIM_FILE=path)
                self.assertIn("create status=0xe00002c7 handle=0 inputs=0 outputs=0 completes=1", out, out)
                said = re.search(r"^route=refused creates=1 requests=0 .* source=(\S*) reason=(.*)$", out, re.M)
                self.assertTrue(said, out)
                self.assertTrue(said.group(2).startswith(self.PREFIX % kw.get("hwx", "thing.H16.espresso.hwx") + text), out)
                self.assertEqual(said.group(1), path if "net_stem" in kw or "hwx" in kw else str(Path(path).parent / "thing.espresso.net"))
                # the sweep's judge files it under its existing class, by the network's name
                self.assertEqual(judge.named({"why": said.group(2)}), "compiled ahead of time, no network to read")

    def test_model_opens_line(self):
        """One line per create whose model files were opened: the identity the kernel reported for those opens. As a user:
        the helper's own. As root, through the seam (tests/ugid_seam.c: the process reads as root, the switch is
        pretended): the client's; when the thread reads as another identity than the one asked for, no file is opened and
        the create is refused with its own reason."""
        me, my_gid = os.geteuid(), os.getegid()
        x = [0.25 * i - 2 for i in range(24)]
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "ok", x)
            self.assertIn("create status=0x0 handle=set", out)
            self.assertEqual(re.findall(r"(?m)^model opens: .*$", out), ["model opens: helper uid=%d, files opened with its own identity" % me])
        seam = str(Path(self.tmp.name) / "anecore_sim_seam")
        hostbuild.build(seam, ("tests/anecore_sim.c", "tests/ugid_seam.c") + hostbuild.CORE, seam=True)
        self.exe = seam
        try:
            with tempfile.TemporaryDirectory() as d:
                cid, path = self.compiled(d)
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_FILE=path, ANECORE_SIM_IDENTITY="thing_main__Op1")
                self.assertIn("route=compiled creates=1 requests=1 failed=0", out)
                self.assertEqual(re.findall(r"(?m)^model opens: .*$", out), ["model opens: helper uid=0, files opened as uid=%d gid=%d (the client's)" % (me, my_gid)])
            with tempfile.TemporaryDirectory() as d:
                cid, path = self.compiled(d)
                out = self.sim(d, cid, "ok", ANECORE_SIM_FILE=path, ANECORE_SIM_IDENTITY="thing_main__Op1", ANESTORE_SEAM_KERNEL="0:0")
                self.assertIn("create status=0xe00002c7 handle=0", out)
                self.assertEqual(re.findall(r"(?m)^model opens: .*$", out), ["model opens: helper uid=0, the thread's identity was uid=0 gid=0, not the client's "
                                                                                  "uid=%d gid=%d: the create is refused" % (me, my_gid)])
                self.assertRegex(out, r"(?m)^route=refused creates=1 requests=0 .* reason=model opens: the thread's identity was uid=0 gid=0, "
                                      r"not the client's uid=%d gid=%d$" % (me, my_gid))
        finally:
            del self.exe

    def test_model_opens_root_client_needs_no_switch(self):
        """Helper and client both root (uid 0 gid 0), the helper's credential root with one group: a switch to uid 0 gid 0
        changes nothing and its restore fails (ANESTORE_SEAM_SAME_CRED=1: EPERM). A root client needs no switch: the files
        are opened with the helper's own identity, the create is served, the helper does not abort, and the log says so."""
        x = [0.25 * i - 2 for i in range(24)]
        seam = str(Path(self.tmp.name) / "anecore_sim_seam")
        hostbuild.build(seam, ("tests/anecore_sim.c", "tests/ugid_seam.c") + hostbuild.CORE, seam=True)
        self.exe = seam
        try:
            with tempfile.TemporaryDirectory() as d:
                cid, path = self.compiled(d)
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_FILE=path, ANECORE_SIM_IDENTITY="thing_main__Op1",
                               ANESTORE_SEAM_SAME_CRED="1")
                self.assertIn("create status=0x0 handle=set inputs=1 outputs=2 completes=1", out)
                self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out)
                self.assertIn("route=compiled creates=1 requests=1 failed=0", out)
                self.assertEqual(re.findall(r"(?m)^model opens: .*$", out),
                                 ["model opens: helper uid=0, the client is root too: files opened with its own identity"])
        finally:
            del self.exe

    def test_compiled_ahead_needs_the_path_of_the_program(self):
        """The compiled file is the program only when its path is the one the program's folder is named after, and the
        path is a text inside its field of the create arguments."""
        with tempfile.TemporaryDirectory() as d:
            cid, path = self.compiled(d)
            other = str(Path(path).parent / "thing.H17.espresso.hwx")
            Path(other).write_bytes(Path(path).read_bytes())
            for env in ({}, {"ANECORE_SIM_FILE": other}, {"ANECORE_SIM_FILE": path, "ANECORE_SIM_FILE_UNENDED": "1"},
                        {"ANECORE_SIM_FILE": path, "ANECORE_SIM_ARGS_LEN": str(0x984 + 0x3ff)}):
                with self.subTest(env=env):
                    out = self.sim(d, cid, "ok", **env)
                    self.assertIn("route=refused creates=1 requests=0 failed=0", out)
                    self.assertIn("source= reason=no source record for the program\n", out)
            self.assertIn("route=compiled", self.sim(d, cid, "ok", [0.5] * 24, ANECORE_SIM_FILE=path, ANECORE_SIM_ARGS_LEN=str(0x984 + 0x400)))

    def test_store_never_follows_a_link(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            g = next((Path(d) / "aned" / "tmp").rglob("net.plist"))
            secret = Path(d) / "secret"
            secret.write_bytes(b"not a graph")
            g.unlink()
            g.symlink_to(secret)
            out = self.sim(d, cid, "ok")
            self.assertIn("create status=0xe00002c7", out)
            self.assertIn("no compiler input graph on disk", out)

    def cached(self, root):
        """The programs in the daemon's cache, and what is left of any other."""
        found = Path(root).glob("aned/27X1/ModelAssetsCache/*/*/*")
        return sorted(p.parent.name + "_" + p.name for p in found)

    def test_program_without_its_compiler_input_is_compiled_again(self):
        """A program from before the store, whose compiler input is gone: refused, and taken out of the daemon's cache, so
        that the next load compiles it. Every other program stays."""
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, with_graph=False)
            h1, h2 = cid.split("_")
            cache = Path(d) / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models"
            other = cache / h1 / sha("another key")                                  # the same model, compiled another way
            shutil.copytree(cache / h1 / h2, other)
            out = self.sim(d, cid, "ok")
            self.assertIn("create status=0xe00002c7", out)
            self.assertIn("reason=no compiler input graph on disk: its old compiled program is removed, the next load compiles it again", out)
            self.assertEqual(self.cached(d), [h1 + "_" + other.name])
            # The daemon compiles it: the same folder, and the compiler's input this time.
            shutil.rmtree(Path(d) / "models")
            shutil.rmtree(cache)
            self.layout(d)
            self.assertIn("request status=0x0", self.sim(d, cid, "ok", [0.5] * 24))
            self.assertEqual(self.cached(d), [cid])

    def test_old_program_stays_when_it_cannot_be_compiled_again(self):
        """Not removed: its model is gone; the record is another program's; the record's folder is reached by a link."""
        for what in ("no model", "record", "link"):
            with self.subTest(what=what), tempfile.TemporaryDirectory() as d:
                cid = self.layout(d, with_graph=False, **({"src_text": str(Path(d) / "models" / "other.mlmodelc")} if what == "record" else {}))
                if what == "no model":
                    shutil.rmtree(Path(d) / "models")
                elif what == "record":
                    two_outputs().write(Path(d) / "models" / "other.mlmodelc")
                else:
                    cache = Path(d) / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models"
                    cache.rename(Path(d) / "elsewhere")
                    cache.symlink_to(Path(d) / "elsewhere")
                self.assertIn("create status=0xe00002c7", self.sim(d, cid, "ok"))
                self.assertEqual(self.cached(d), [cid])

    # ---- a Core ML "ML Program": no compiler input graph, the model's own model.mil

    E5 = "/clients/profile/Library/Caches/tool/com.apple.e5rt.e5bundlecache/27X1/" + "0A" * 32
    SHAPE = (1, 2, 3, 4)

    def ml_program(self, root, source=None, folder="models", op="mul(x = t, y = w)", hwx=None):
        """y = x * [3, 5] per channel, float32 at both ends; returns the cache identifier and the model folder."""
        root = Path(root)
        bundle = root / folder / "net-1.mlmodelc"
        (bundle / "weights").mkdir(parents=True)
        (bundle / "analytics").mkdir()
        (bundle / "coremldata.bin").write_bytes(b"x")
        (bundle / "analytics" / "coremldata.bin").write_bytes(b"x")
        w = mil.Weights()
        t = mil.tensor
        (bundle / "model.mil").write_text(mil.model([t(self.SHAPE, "x", "fp32")], [
            t(self.SHAPE, "t") + ' = cast(dtype = string("fp16"), x = x)',
            t((1, 2, 1, 1), "w") + ' = const()[name = string("w"), val = %s]' % mil.blob("fp16", (1, 2, 1, 1), w.add("fp16", [3.0, 5.0])),
            t(self.SHAPE, "r") + " = " + op, t(self.SHAPE, "y", "fp32") + ' = cast(dtype = string("fp32"), x = r)']))
        (bundle / "weights" / "weight.bin").write_bytes(bytes(w.data))
        src = source or str(bundle / "model.mil")
        h1, h2 = sha(src), sha(KEY)
        cache = root / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / h1 / h2
        if not cache.is_dir():
            cache.mkdir(parents=True)
            (cache / "model.src").write_text(src)
            (cache / "model.hwx").write_bytes(hwx or mil.program([mil.descriptor("x", self.SHAPE, False, "fp32", procedure="main_ane"),
                                                                  mil.descriptor("y@output", self.SHAPE, True, "fp32", procedure="main_ane")]))
            (root / "aned" / "tmp").mkdir()
            (root / "out").mkdir()
        return h1 + "_" + h2, bundle

    def flex_program(self, root, widths=(8, 16), **more):
        """An ML Program with one procedure main_ane_<w> per width (flexible [1, 2, 4, ?], x doubled); its model.mil
        has two functions, main (second) and helper (first)."""
        root = Path(root)
        bundle = root / "models" / "net-1.mlmodelc"
        (bundle / "weights").mkdir(parents=True)
        (bundle / "analytics").mkdir()
        (bundle / "coremldata.bin").write_bytes(b"x")
        (bundle / "model.mil").write_text(mil.flex_model(widths=widths, **more))
        ports = [mil.descriptor(n, (1, 2, 4, w), out, "fp16", procedure="main_ane_%d" % w) for w in widths for n, out in (("x", False), ("y@output", True))]
        src = str(bundle / "model.mil")
        h1, h2 = sha(src), sha(KEY)
        cache = root / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / h1 / h2
        cache.mkdir(parents=True)
        (cache / "model.src").write_text(src)
        (cache / "model.hwx").write_bytes(mil.program(ports))
        (root / "aned" / "tmp").mkdir()
        (root / "out").mkdir()
        return h1 + "_" + h2, bundle

    def served(self, root, out, x, label="mil-source"):
        self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out, out)
        self.assertIn("route=%s creates=1 requests=1 failed=0" % label, out)
        self.assertEqual(self.read(root, "y", 24), [3 * v for v in x[:12]] + [5 * v for v in x[12:]])

    def test_ml_program_by_its_own_path(self):
        x = [0.25 * i - 2 for i in range(24)]
        with tempfile.TemporaryDirectory() as d:
            cid, bundle = self.ml_program(d)
            out = self.sim(d, cid, "ok", x)
            self.served(d, out, x)
            self.assertIn("described procedure name=main_ane id=0 inputs=1 outputs=1", out)
            self.assertIn("described output 0 name=y@output bytes=384", out)
            # The entry is the table alone: no model text, no weights.
            self.assertEqual([q.name for q in (Path(d) / "store" / cid).iterdir()], ["mil-source"])
            self.assertLess((Path(d) / "store" / cid / "mil-source").stat().st_size, 2000)
            for case in ("short-surface",):
                self.assertIn("outputs_untouched=1 of 1", self.sim(d, cid, case, x))
            # The program file gone: the entry still serves. The weights gone: a refusal that says so.
            next(Path(d).rglob("model.hwx")).unlink()
            self.served(d, self.sim(d, cid, "ok", x), x)
            (bundle / "weights" / "weight.bin").unlink()
            self.assertIn("reason=weight file weights/weight.bin not readable", self.sim(d, cid, "ok", x))

    def test_ml_program_with_a_compiler_input_on_disk(self):
        """The older engine's create for the same model leaves an input graph, filed under the hash of the .mil path itself."""
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, model="two.mlmodelc/model.mil", net_file=str(Path(d) / "models/two.mlmodelc/model.mil"))
            out = self.sim(d, cid, "ok", [1.0] * 24)
            self.assertIn("route=refused creates=1 requests=0", out)
            self.assertIn("reason=no older-format network at the program's source", out)

    def test_ml_program_behind_a_client_cache_folder(self):
        x = [0.5 * i for i in range(24)]
        ident = {"ANECORE_SIM_IDENTITY": "net_1_main__Op0_AneInference"}
        with tempfile.TemporaryDirectory() as d:
            cid, bundle = self.ml_program(d, source=self.E5)
            cid2, other = self.ml_program(d, source=self.E5, folder="elsewhere")
            self.assertEqual(cid, cid2)
            files = lambda *b: ":".join(str(q) for f in b for q in (f / "analytics" / "coremldata.bin", f / "coremldata.bin"))  # noqa: E731
            refused = (({}, "the request names no client"), (ident, "holds no open model for net_1_main"),
                       (dict(ident, ANECORE_SIM_OPEN=files(bundle, other)), "holds more than one model for"),
                       (dict(ANECORE_SIM_IDENTITY="net_2_main__Op0_AneInference", ANECORE_SIM_OPEN=files(bundle)), "holds no open model for net_2"),
                       (dict(ident, ANECORE_SIM_OPEN=str(bundle / "analytics" / "coremldata.bin")), "holds no open model"))
            for env, why in refused:
                out = self.sim(d, cid, "ok", x, **env)
                self.assertIn("create status=0xe00002c7", out)
                self.assertIn(why, out)
                self.assertFalse((Path(d) / "store" / cid).exists())
            self.served(d, self.sim(d, cid, "ok", x, ANECORE_SIM_OPEN=files(bundle), **ident), x)
            self.served(d, self.sim(d, cid, "ok", x), x)              # a later load, the file no longer open: the entry knows the model

    def test_ml_program_found_by_the_function_its_client_names(self):
        """A function not named main (GitHub #70): only the model that defines it is the client's, whatever else is open."""
        x = [0.25 * i - 1 for i in range(64)]
        with tempfile.TemporaryDirectory() as d:
            cid, bundle = self.ml_program(d, source=self.E5, hwx=mil.program([
                mil.descriptor("x", (1, 2, 4, 8), False, "fp16", procedure="other_ane"), mil.descriptor("y@output", (1, 2, 4, 8), True, "fp16", procedure="other_ane")]))
            (bundle / "model.mil").write_text(mil.flex_model(extra="other"))
            short = bundle.parent / "net.mlmodelc"                                 # open too; its name is the start of the other's
            short.mkdir()
            (short / "coremldata.bin").write_bytes(b"x")
            (short / "model.mil").write_text(mil.flex_model(extra="other"))
            files = ":".join(str(q / "coremldata.bin") for q in (short, bundle))
            for name in ("net_1_othe", "net_1_other_", "net_1_another"):
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_OPEN=files, ANECORE_SIM_IDENTITY=name + "__Op0_AneInference")
                self.assertIn("holds no open model for " + name, out)
            out = self.sim(d, cid, "ok", x, ANECORE_SIM_OPEN=files, ANECORE_SIM_IDENTITY="net_1_other__Op0_AneInference")
            self.assertRegex(out, r"ran=cpu procedure=0 name=other_ane ")
            self.assertEqual(self.read(d, "y", 64), [f16(v + 1) for v in x])

    def test_ml_program_in_the_folder_the_record_names(self):
        """A client without Core ML: the record names the model's folder, and the client holds no file open."""
        x = [0.5 * i for i in range(24)]
        with tempfile.TemporaryDirectory() as d:
            folder = Path(d) / "models" / "net-1.mlmodelc"
            cid, _ = self.ml_program(d, source=str(folder))
            (folder / "model.mil").rename(folder / "net-1.E5.mil")
            env = {"ANECORE_SIM_IDENTITY": "main__Op0_AneInference"}
            (folder / "second.mil").write_text("")
            out = self.sim(d, cid, "ok", x, **env)
            self.assertIn("create status=0xe00002c7", out)
            self.assertIn("reason=more than one model in ", out)
            (folder / "second.mil").unlink()
            (folder / ".hidden.mil").write_text("")
            out = self.sim(d, cid, "ok", x, **env)
            self.served(d, out, x)
            self.assertIn("source=%s/net-1.E5.mil" % folder, out)

    def test_ml_program_with_a_picture(self):
        """The input is a picture, or its bytes as a tensor: the program describes both as four channels side by side."""
        x = [float((37 * i) % 256) for i in range(48)]
        t = mil.tensor
        first = t((4, 3, 4), "raw", "uint8") + " = pixel_buffer_to_tensor(input = x)"
        rest = [t((4, 3, 4), "f") + ' = cast(dtype = string("fp16"), x = raw)', t((4, 3, 4), "r") + " = mul(x = f, y = tensor<fp16, [4, 1, 1]>([[[1]], [[2]], [[4]], [[8]]]))",
                t((4, 3, 4), "y", "fp32") + ' = cast(dtype = string("fp32"), x = r)']
        picture = "pixel_buffer<%s, shape=[3, 4]> x"
        for head, body, why in ((picture % "FMT_32BGRA", [first] + rest, None), (t((4, 3, 4), "raw", "uint8"), rest, None),
                                (picture % "FMT_32RGBA", [first] + rest, "picture planes (pixel_buffer<FMT_32RGBA"),
                                (picture % "FMT_32BGRA", rest[1:], "picture planes")):
            with tempfile.TemporaryDirectory() as d:
                name = "raw" if head.startswith("tensor") else "x"
                cid, bundle = self.ml_program(d, hwx=mil.program([mil.descriptor(name, (4, 3, 4), False, "uint8", interleave=4, procedure="main_ane"),
                                                                  mil.descriptor("y@output", (4, 3, 4), True, "fp32", procedure="main_ane")]))
                (bundle / "model.mil").write_text(mil.model([head], body))
                out = self.sim(d, cid, "ok", x)
                if why:
                    self.assertIn("create status=0xe00002c7", out)
                    self.assertIn(why, out)
                else:
                    self.assertIn("route=mil-source creates=1 requests=1 failed=0", out)
                    self.assertEqual(self.read(d, "y", 48), [v * 2 ** (i // 12) for i, v in enumerate(x)])

    def test_ml_program_two_procedures(self):
        """Two procedures in the compiled file's order: created, populated, and procedure 1 runs with its own shape."""
        x = [0.25 * i - 1 for i in range(128)]                                       # 1 x 2 x 4 x 16: procedure 1's input
        with tempfile.TemporaryDirectory() as d:
            cid, _ = self.flex_program(d)
            out = self.sim(d, cid, "ok", x, ANECORE_SIM_PROCEDURE="1")
            self.assertIn("create status=0x0 handle=set inputs=2 outputs=2 completes=1", out, out)
            self.assertIn("populate status=0x0 procedures=2", out)
            self.assertIn("described procedure name=main_ane_8 id=0 inputs=1 outputs=1", out)
            self.assertIn("described procedure name=main_ane_16 id=1 inputs=1 outputs=1", out)
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out, out)
            self.assertRegex(out, r"ran=cpu procedure=1 name=main_ane_16 ")
            self.assertIn("route=mil-source creates=1 requests=1 failed=0", out)
            self.assertEqual((Path(d) / "out" / "y.f32").stat().st_size, 128 * 4)
            self.assertEqual(self.read(d, "y", 128), [f16(2 * v) for v in x])

    def test_ml_program_function_named_other(self):
        """A procedure that selects a function not named main: the cut writes it as main (e5rt compiles only main)."""
        x = [0.25 * i - 1 for i in range(64)]
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            bundle = root / "models" / "net-1.mlmodelc"
            (bundle / "weights").mkdir(parents=True)
            (bundle / "analytics").mkdir()
            (bundle / "coremldata.bin").write_bytes(b"x")
            (bundle / "model.mil").write_text(mil.flex_model(extra="other"))
            ports = [mil.descriptor("x", (1, 2, 4, 8), False, "fp16", procedure="other_ane"), mil.descriptor("y@output", (1, 2, 4, 8), True, "fp16", procedure="other_ane")]
            src = str(bundle / "model.mil")
            h1, h2 = sha(src), sha(KEY)
            cache = root / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / h1 / h2
            cache.mkdir(parents=True)
            (cache / "model.src").write_text(src)
            (cache / "model.hwx").write_bytes(mil.program(ports))
            (root / "aned" / "tmp").mkdir()
            (root / "out").mkdir()
            out = self.sim(d, h1 + "_" + h2, "ok", x)
            self.assertIn("create status=0x0 handle=set inputs=1 outputs=1 completes=1", out, out)
            self.assertIn("described procedure name=other_ane id=0 inputs=1 outputs=1", out)
            self.assertRegex(out, r"ran=cpu procedure=0 name=other_ane ")
            self.assertEqual(self.read(d, "y", 64), [f16(v + 1) for v in x])

    def split_program(self, root, source):
        """A Core ML model of two functions, neither named main (as the system's md10-text-encoder), whose compiled program has the two parts of
        ctx_8 that the engine computes: t = x * 2, r = t + 1 for the first; the CPU then makes k of r (not in the program); k and z = k * 3 for the second."""
        root = Path(root)
        bundle = root / "models" / "net-1.mlmodelc"
        bundle.mkdir(parents=True)
        (bundle / "coremldata.bin").write_bytes(b"x")
        t = mil.tensor
        one = lambda w, s: "    func main_ctx_%d<ios18>(%s) {\n%s    } -> (t, k, z);\n" % (w, t((1, 2, 4, w), "x"), "".join("        %s;\n" % q for q in (  # noqa: E731
            t((1, 2, 4, w), "t") + " = mul(x = x, y = fp16(0x1p+1))", t((1, 2, 4, w), "r" + s) + " = add(x = t, y = fp16(0x1p+0))",
            t((1, 2, 4, w), "k") + " = square(x = r%s)" % s, t((1, 2, 4, w), "z") + " = mul(x = k, y = fp16(0x1.8p+1))")))
        (bundle / "model.mil").write_text("program(1.3)\n{\n" + one(8, "") + one(16, "_1") + "}\n")
        port = lambda n, out, part: mil.descriptor(n, (1, 2, 4, 8), out, "fp16", procedure="main_ctx_8_ane" + part)  # noqa: E731
        h1, h2 = sha(source), sha(KEY)
        cache = root / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / h1 / h2
        cache.mkdir(parents=True)
        (cache / "model.src").write_text(source)
        (cache / "model.hwx").write_bytes(mil.program([port("x", False, ""), port("r_ane@output", True, ""), port("t@output", True, ""),
                                                       port("k_4D454D5F4F5054_bnns", False, "0"), port("k@output", True, "0"), port("z@output", True, "0")]))
        (root / "aned" / "tmp").mkdir()
        (root / "out").mkdir()
        return h1 + "_" + h2, bundle

    def test_ml_program_in_several_parts_of_a_function_with_another_name(self):
        """What the system's text encoder is (GitHub #70): found by the function its client names, both parts served, and a
        tensor that is an input and a result of the second part comes back as it went in."""
        x = [0.25 * i - 8 for i in range(64)]
        with tempfile.TemporaryDirectory() as d:
            cid, bundle = self.split_program(d, self.E5)
            other = Path(d) / "models" / "net.mlmodelc"                            # open too, and its name is the start of the other's
            other.mkdir()
            (other / "coremldata.bin").write_bytes(b"x")
            (other / "model.mil").write_text(mil.flex_model())
            files = ":".join(str(q / "coremldata.bin") for q in (other, bundle))
            for name in ("net_1_main__Op0_AneInference", "net_1_main_ctx__Op0_AneInference", "net_1_main_ctx_8", "net_1__Op0_AneInference"):
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_OPEN=files, ANECORE_SIM_IDENTITY=name)
                self.assertIn("create status=0xe00002c7", out, name)
                self.assertIn("holds no open model for net_1", out)
            for part, op, want in ((0, 0, {"t": [2 * v for v in x], "r_ane": [2 * v + 1 for v in x]}), (1, 2, {"k": x, "z": [3 * v for v in x]})):
                out = self.sim(d, cid, "ok", x, ANECORE_SIM_PROCEDURE=str(part), ANECORE_SIM_OPEN=files, ANECORE_SIM_IDENTITY="net_1_main_ctx_8__Op%d_AneInference" % op)
                self.assertIn("create status=0x0 handle=set inputs=2 outputs=4 completes=1", out, out)
                self.assertNotIn("the system runtime:", out)
                self.assertIn("described procedure name=main_ctx_8_ane0 id=1 inputs=1 outputs=2", out)
                self.assertRegex(out, r"ran=cpu procedure=%d name=main_ctx_8_ane%s " % (part, "0" if part else ""))
                for name, v in want.items():
                    self.assertEqual(self.read(d, name, 64), v, name)

    def test_ml_program_partial_failure(self):
        """A procedure whose proof build fails fails only its own requests; the create and the other procedure work."""
        x0 = [0.25 * i - 1 for i in range(64)]                                       # procedure 0 (width 8)
        x1 = [0.25 * i - 1 for i in range(128)]                                      # procedure 1 (width 16)
        with tempfile.TemporaryDirectory() as d:                                     # the least procedure (0) does not build
            cid, _ = self.flex_program(d)
            out = self.sim(d, cid, "ok", x0, ANECORE_SIM_PROCEDURE="0", ANE_CPU_INJECT="prove:1:error")
            self.assertIn("create status=0x0 handle=set inputs=2 outputs=2 completes=1", out, out)
            self.assertIn("request status=0xe00002c9 reply=0 completes=1", out, out)
            self.assertIn("procedure main_ane_8: the system runtime: prove: injected", out, out)
            out = self.sim(d, cid, "ok", x1, ANECORE_SIM_PROCEDURE="1")               # its proof came from the store
            self.assertIn("create status=0x0 handle=set inputs=2 outputs=2 completes=1", out, out)
            self.assertIn("cpu-proof state=resting starts=0", out)
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out, out)
            self.assertEqual(self.read(d, "y", 128), [f16(2 * v) for v in x1])
        with tempfile.TemporaryDirectory() as d:                                     # the second procedure does not build
            cid, _ = self.flex_program(d)
            out = self.sim(d, cid, "ok", x0, ANECORE_SIM_PROCEDURE="0", ANE_CPU_INJECT="build:1:error")
            self.assertIn("create status=0x0 handle=set inputs=2 outputs=2 completes=1", out, out)
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out, out)
            self.assertEqual(self.read(d, "y", 64), [f16(2 * v) for v in x0])
            out = self.sim(d, cid, "ok", x1, ANECORE_SIM_PROCEDURE="1")
            self.assertIn("create status=0x0 handle=set inputs=2 outputs=2 completes=1", out, out)
            self.assertIn("request status=0xe00002c9 reply=0 completes=1", out, out)
            self.assertIn("procedure main_ane_16: the system runtime: build: injected", out, out)

    def test_ml_program_surfaces_of_another_procedure(self):
        """Surfaces that fit procedure 0 sent to procedure 1: refused for that request, with both sizes."""
        x0 = [0.25 * i - 1 for i in range(64)]
        with tempfile.TemporaryDirectory() as d:
            cid, _ = self.flex_program(d)
            out = self.sim(d, cid, "ok", x0, ANECORE_SIM_PROCEDURE="1", ANECORE_SIM_SURF_PROCEDURE="0")
            self.assertIn("create status=0x0 handle=set inputs=2 outputs=2 completes=1", out, out)
            self.assertIn("request status=0xe00002c2 reply=0 completes=1", out, out)
            self.assertIn("surface for x holds 464 bytes, tensor needs 480", out)
            self.assertIn("outputs_untouched=1 of 1", out)
            self.assertIn("requests=1 failed=1", out)
            x1 = [0.25 * i - 1 for i in range(128)]
            out = self.sim(d, cid, "ok", x1, ANECORE_SIM_PROCEDURE="1")
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out, out)
            self.assertEqual(self.read(d, "y", 128), [f16(2 * v) for v in x1])

    def test_ml_program_old_store_table_is_imported_again(self):
        """An old-format table (mil-source 1) is taken as absent: the entry is imported again from the compiled file."""
        x = [0.25 * i - 2 for i in range(24)]
        with tempfile.TemporaryDirectory() as d:
            cid, bundle = self.ml_program(d)
            src = str(bundle / "model.mil")
            cache = Path(d) / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / sha(src) / sha(KEY)
            old = ("mil-source 1\n%s\nmain_ane\n2\n0 4 1 1 2 3 4 384 192 64 x\n1 4 1 1 2 3 4 384 192 64 y@output\n" % src)
            (cache / "mil-source").write_text(old)
            out = self.sim(d, cid, "ok", x)
            self.served(d, out, x)
            table = (Path(d) / "store" / cid / "mil-source").read_text().splitlines()
            self.assertEqual(table[:5], ["mil-source 2", src, "1", "main_ane", "2"], table[:5])
            # with the compiled file gone the old entry is not read either: it cannot serve the program
            next(Path(d).rglob("model.hwx")).unlink()
            (Path(d) / "store" / cid / "mil-source").write_text(old)
            out = self.sim(d, cid, "ok", x)
            self.assertIn("create status=0xe00002c7", out)
            self.assertIn("no compiled program on disk to read the tensors from", out)

    def test_ml_program_refusals(self):
        x = [1.0] * 24
        with tempfile.TemporaryDirectory() as d:                      # several procedures, none builds: refused as one is
            cid, _ = self.ml_program(d, op="no_such_operation(x = t)", hwx=mil.program([mil.descriptor("x", self.SHAPE, False, "fp32", procedure="main_ane"),
                                                                                         mil.descriptor("y@output", self.SHAPE, True, "fp32", procedure="main_ane"),
                                                                                         mil.descriptor("x", self.SHAPE, False, "fp32", procedure="main"),
                                                                                         mil.descriptor("y@output", self.SHAPE, True, "fp32", procedure="main")]))
            for starts in (1, 0):
                out = self.sim(d, cid, "ok", x)
                self.assertIn("create status=0xe00002c7 handle=0 inputs=0 outputs=0 completes=1", out)
                self.assertRegex(out, "reason=the system runtime: compile: at net.model.mil:6:0: Unknown operator .no_such_operation")
                self.assertRegex(out, r"cpu-proof state=\w+ starts=%d " % starts)
        with tempfile.TemporaryDirectory() as d:                      # not covered by our translation: the runtime computes it all the same
            cid, _ = self.ml_program(d, op="erf(x = t)")
            self.assertIn("route=mil-source creates=1 requests=1 failed=0", self.sim(d, cid, "ok", x))
            for got in self.read(d, "y", 24):
                self.assertAlmostEqual(got, math.erf(1), 2)
        with tempfile.TemporaryDirectory() as d:                      # the runtime's own refusal, kept: the second create does not ask again
            cid, _ = self.ml_program(d, op="no_such_operation(x = t)")
            for starts in (1, 0):
                out = self.sim(d, cid, "ok", x)
                self.assertIn("create status=0xe00002c7", out)
                self.assertRegex(out, "reason=the system runtime: compile: at net.model.mil:6:0: Unknown operator .no_such_operation")
                self.assertRegex(out, r"cpu-proof state=\w+ starts=%d " % starts)
        with tempfile.TemporaryDirectory() as d:
            cid, _ = self.ml_program(d, hwx=b"\0" * 64)
            self.assertIn("reason=compiled program: not the known container", self.sim(d, cid, "ok", x))
        with tempfile.TemporaryDirectory() as d:                      # two procedures, both of the function main
            cid, _ = self.ml_program(d, hwx=mil.program([mil.descriptor("x", self.SHAPE, False, "fp32", procedure="main_ane"),
                                                         mil.descriptor("y@output", self.SHAPE, True, "fp32", procedure="main_ane"),
                                                         mil.descriptor("x", self.SHAPE, False, "fp32", procedure="main"),
                                                         mil.descriptor("y@output", self.SHAPE, True, "fp32", procedure="main")]))
            out = self.sim(d, cid, "ok", x)
            self.assertIn("create status=0x0 handle=set inputs=2 outputs=2 completes=1", out)
            self.assertIn("populate status=0x0 procedures=2", out)
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out)
            self.assertEqual(self.read(d, "y", 24), [3 * v for v in x[:12]] + [5 * v for v in x[12:]])
        with tempfile.TemporaryDirectory() as d:                      # a link inside the model folder is not followed
            cid, bundle = self.ml_program(d)
            real = Path(d) / "outside.bin"
            (bundle / "weights" / "weight.bin").rename(real)
            (bundle / "weights" / "weight.bin").symlink_to(real)
            self.assertIn("weight file weights/weight.bin not readable", self.sim(d, cid, "ok", x))

    # The tablet's orientation model: its compiled file 3AD81B40 (extracted from the aned cache) and the Mac's copy of
    # its model.mil (host copy, another OS build). Optional: skipped where those paths are not there.
    ORIENT_NAMES = ["main_ane_%d" % w for w in (1024, 128, 1280, 1536, 1792, 192, 2048, 2304, 256, 2560, 2816, 320, 384, 448, 512, 576, 640,
                                                 704, 768, 832, 896, 960)]

    @unittest.skipUnless(mil.HWX_3AD is not None, "the tablet's 3AD81B40 compiled file or the Mac's orientation model.mil is not here")
    def test_ml_program_real_artifact_orientation(self):
        """22 procedures in the compiled file's order: created, populated, and one request per procedure width."""
        src = str(mil.ORIENT / "model.mil")
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            h1, h2 = sha(src), sha(KEY)
            cache = root / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / h1 / h2
            cache.mkdir(parents=True)
            (cache / "model.src").write_text(src)
            (cache / "model.hwx").write_bytes(mil.HWX_3AD.read_bytes())
            (root / "aned" / "tmp").mkdir()
            (root / "out").mkdir()
            cid = h1 + "_" + h2
            for i, name in enumerate(self.ORIENT_NAMES):
                w = int(name.rsplit("_", 1)[1])
                out = self.sim(d, cid, "ok", None, ANECORE_SIM_PROCEDURE=str(i), ANECORE_SIM_PATIENCE="300")
                self.assertIn("create status=0x0 handle=set inputs=44 outputs=22 completes=1", out, out[-1200:])
                self.assertIn("populate status=0x0 procedures=22", out)
                self.assertIn("described procedure name=%s id=%d inputs=2 outputs=1" % (name, i), out)
                self.assertRegex(out, r"ran=cpu procedure=%d name=%s " % (i, name))
                self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out, out[-1200:])
                self.assertEqual((root / "out" / "output_label_prob_map_ane.f32").stat().st_size, 34 * w * 4)
                if i == 0:
                    self.assertRegex(out, r"cpu-proof state=\w+ starts=1 lost=0 builds=22 runs=0 ")
                else:
                    self.assertRegex(out, r"cpu-proof state=\w+ starts=0 ")

    @unittest.skipUnless(reference.REF.is_dir(), "ANEMIL_REFERENCE_DIR has no models")
    def test_ml_program_against_the_engine(self):
        """The compiled convolution program of the reference set through the whole request path, against the engine's output."""
        folder = reference.REF / "conv_c64s64"
        for pattern in reference.PATTERNS:
            with tempfile.TemporaryDirectory() as d:
                src = str(next((folder / "compiled").glob("*.mlmodelc")) / "model.mil")
                cache = Path(d) / "aned" / "27X1" / "ModelAssetsCache" / "x" / sha(src) / sha(KEY)
                cache.mkdir(parents=True)
                (Path(d) / "out").mkdir()
                (cache / "model.src").write_text(src)
                (cache / "model.hwx").write_bytes(sorted((folder / "programs" / "h16").glob("**/*.hwx"))[0].read_bytes())
                x = reference.npy(folder / "run_cpu_ne" / "inputs" / ("x__%s.npy" % pattern))
                out = self.sim(d, sha(src) + "_" + sha(KEY), "ok", x)
                self.assertIn("route=mil-source creates=1 requests=1 failed=0", out)
                got = reference.cosine(self.read(d, "conv", len(x)), reference.npy(folder / "run_cpu_ne" / "outputs" / pattern / "conv.npy"))
                print("conv through the request path, %s: cosine %.6f" % (pattern, got))
                self.assertGreaterEqual(got, 0.995)


if __name__ == "__main__":
    unittest.main()
