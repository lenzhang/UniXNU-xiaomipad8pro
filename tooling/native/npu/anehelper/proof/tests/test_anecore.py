#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the helper's request handling behind a fake transport (ASan + UBSan): the folder naming rule, import
into the store, create / open / request, surface layout with strides, and the refusals."""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_anegraph_c import Net, unit, f16  # noqa: E402

HERE = Path(__file__).resolve().parent
SRC = HERE.parent
KEY = '{"isegment":0,"inputs":{"x":{"shape":[4,3,1,2,1]}},"outputs":{}}'


def sha(s):
    return hashlib.sha256(s.encode()).hexdigest().upper()


def half_bits(v):
    return struct.unpack("<h", struct.pack("<e", v))[0]


class Core(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = str(Path(cls.tmp.name) / "anecore_sim")
        subprocess.run(["xcrun", "clang", "-g", "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall",
                        "-Wextra", "-Werror", "-DACCELERATE_NEW_LAPACK", "-o", cls.exe, str(HERE / "anecore_sim.c"),
                        str(SRC / "anecore.c"), str(SRC / "anestore.c"), str(SRC / "anegraph.c"), "-framework", "Accelerate",
                        "-framework", "CoreFoundation"], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def layout(self, root, model="/models/two.mlmodelc", net_file=None, with_graph=True, strides=True, src_text=None, extra=None):
        """A daemon-shaped cache and compiler-input folder for a two-output graph: a = x * 2, b = x + 1 (b sorts
        after a_10 and before a_9-style names, so the outputs are named to make byte order differ from graph order)."""
        root = Path(root)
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
        h1, h2 = sha(model), sha(KEY)
        cache = root / "aned" / "27X1" / "ModelAssetsCache" / "com.example.models" / h1 / h2
        cache.mkdir(parents=True)
        (cache / "model.src").write_text(model if src_text is None else src_text)
        (cache / "model.hwx").write_bytes(b"\0" * 64)
        if with_graph:
            netpath = net_file or (model if model.endswith(".espresso.net") else model + "/model.espresso.net")
            g = root / "aned" / "tmp" / "some.client_platform" / sha(netpath) / h2
            g.mkdir(parents=True)
            net.write(g)
        (root / "aned" / "tmp").mkdir(exist_ok=True)
        (root / "out").mkdir()
        return h1 + "_" + h2

    def sim(self, root, cid, case, x=None):
        root = Path(root)
        args = [self.exe, str(root / "aned"), str(root / "store"), cid, str(root / "out"), case]
        if x is not None:
            (root / "x.f32").write_bytes(struct.pack("<%df" % len(x), *x))
            args.append(str(root / "x.f32"))
        r = subprocess.run(args, capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout

    def read(self, root, i, n):
        return list(struct.unpack("<%df" % n, (Path(root) / "out" / ("%d.f32" % i)).read_bytes()))

    def test_create_open_request(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            x = [0.25 * i - 2 for i in range(24)]
            out = self.sim(d, cid, "ok", x)
            self.assertIn("create status=0x0 handle=set inputs=1 outputs=2 completes=1", out)
            self.assertIn("open status=0x0 reply=136", out)
            self.assertIn("request status=0x0 reply=64 completes=1 echo=1 state=4", out)
            self.assertIn("surfaces still_mapped=0 outputs_untouched=0 of 2", out)
            self.assertEqual(self.read(d, 0, 24), [f16(v * 2) for v in x])       # out_9
            self.assertEqual(self.read(d, 1, 24), [f16(v + 1) for v in x])       # out_10, symbol 0 by byte order
            self.assertIn("route=input-graph creates=1 requests=1 failed=0", out)
            self.assertIn("source=/models/two.mlmodelc", out)
            # The store holds the graph under the cache identifier, and a second create needs no compiler input folder.
            self.assertTrue((Path(d) / "store" / cid / "net.plist").is_file())
            for p in (Path(d) / "aned" / "tmp").rglob("net.plist"):
                p.unlink()
            (Path(d) / "out" / "0.f32").unlink()
            self.assertIn("request status=0x0", self.sim(d, cid, "ok", x))

    def test_recompiled_model_replaces_the_store_entry(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            x = [1.0] * 24
            self.sim(d, cid, "ok", x)
            self.assertEqual(self.read(d, 0, 24), [2.0] * 24)
            # The compiler writes a new input graph for the same model path: out_9 = x * 4 now.
            g = next((Path(d) / "aned" / "tmp").rglob("net.plist"))
            import plistlib
            p = plistlib.loads(g.read_bytes())
            p["net"]["out_9"]["Params"]["ScaleScalar"] = half_bits(4.0)
            g.write_bytes(plistlib.dumps(p, fmt=plistlib.FMT_BINARY))
            os.utime(g, (2_000_000_000, 2_000_000_000))
            self.sim(d, cid, "ok", x)
            self.assertEqual(self.read(d, 0, 24), [4.0] * 24)
            self.assertEqual(sorted(q.name for q in (Path(d) / "store").iterdir()), [cid])

    def test_model_weight_file_by_path(self):
        """A kernel in the model's own weight file (index 0, named by absolute path): read through the helper's rule;
        a writable volume means the file is copied into the store entry first. A file others cannot read is refused."""
        for mode, ok in ((0o644, True), (0o600, False)):
            with tempfile.TemporaryDirectory() as d:
                w = Path(d) / "model" / "m.espresso.weights"
                w.parent.mkdir()
                w.write_bytes(struct.pack("<4e", 0.0, 0.0, 3.0, 5.0))      # kernel at byte 4: [3.0, 5.0], cout=2 cin=1 (2 groups)
                os.chmod(w, mode)
                cid = self.layout(d, extra=lambda net: (
                    net.net.__setitem__("Weights", [str(w), "net.additional.weights"]),
                    net.net["out_9"].update({"Type": "Conv", "NumGroups": 2, "Params": {
                        "KernelWidth": 1, "KernelHeight": 1, "KernelIndex": 0, "KernelOffset": 4, "KernelType": "Float16",
                        "KernelGroupReuse": False, "KernelMode": "Dense", "Type": "Conv"}})))
                out = self.sim(d, cid, "ok", [1.0] * 24)
                if not ok:
                    if os.geteuid() == 0:
                        continue          # the mode test is the non-root stand-in for "opened as an unprivileged user"
                    self.assertIn("create status=0xe00002c7", out)
                    self.assertFalse((Path(d) / "store" / cid / w.name).exists())
                    continue
                self.assertIn("request status=0x0", out, out)
                self.assertEqual(self.read(d, 0, 24), [3.0] * 12 + [5.0] * 12)
                self.assertTrue((Path(d) / "store" / cid / w.name).is_file())
                # The copy is independent: truncating the model's file does not disturb a later load.
                w.write_bytes(b"")
                self.assertIn("request status=0x0", self.sim(d, cid, "ok", [1.0] * 24))

    def test_pixel_buffer_input(self):
        """An 8-bit input with its 4 channels side by side in a row (a pixel buffer): [C, H, W] for the graph."""
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, extra=lambda net: (
                net.net["x"].update({"InputChannels": 4, "InputHeight": 3, "InputWidth": 4, "InputType": "UInt8",
                                     "InputInterleave": 4, "InputRowStride": 64, "InputPlaneStride": 192}),
                net.net["out_9"].update({"OutputChannels": 4}), net.net["out_10"].update({"OutputChannels": 4})))
            x = [float((7 * i) % 256) for i in range(48)]
            out = self.sim(d, cid, "ok", x)
            self.assertIn("request status=0x0", out, out)
            self.assertEqual(self.read(d, 0, 48), [v * 2 for v in x])
            self.assertEqual(self.read(d, 1, 48), [v + 1 for v in x])
            self.assertIn("outputs_untouched=2 of 2", self.sim(d, cid, "short-surface", x))

    def test_trace_keeps_the_first_calls(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            (Path(d) / "trace").mkdir()
            os.environ["ANECORE_SIM_TRACE"] = str(Path(d) / "trace")
            try:
                out = self.sim(d, cid, "repeat", [1.0] * 24)
            finally:
                del os.environ["ANECORE_SIM_TRACE"]
            names = sorted(q.name for q in (Path(d) / "trace").iterdir())
            self.assertEqual(names, ["0001-p0-s2-args.bin", "0001-p0-s2-in.bin", "0001-p0-s2-out.bin", "0002-p0-s0-in.bin", "0002-p0-s0-reply.bin"])
            self.assertEqual((Path(d) / "trace" / "0001-p0-s2-args.bin").stat().st_size, 0xd88)
            self.assertEqual(out.count("trace 000"), 2)

    def test_network_file_model_and_repeat(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, model="/sys/vision/thing.espresso.net")
            out = self.sim(d, cid, "repeat", [1.0] * 24)
            self.assertEqual(out.count("request status=0x0 reply=64 completes=1 echo=1 state=4"), 3)
            self.assertIn("requests=3 failed=0", out)

    def test_subset_of_outputs(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.sim(d, cid, "subset", [3.0] * 24)
            self.assertIn("request status=0x0", out)
            self.assertEqual(self.read(d, 0, 24), [6.0] * 24)

    def test_request_refusals_write_nothing(self):
        for case, text in (("short-surface", "tensor needs"), ("dup-symbol", "named twice"), ("sym-range", "symbol index 4000")):
            with tempfile.TemporaryDirectory() as d:
                cid = self.layout(d)
                out = self.sim(d, cid, case, [1.0] * 24)
                self.assertIn("request status=0xe00002c2 reply=0 completes=1", out, case)
                self.assertIn(text, out, case)
                self.assertIn("surfaces still_mapped=0 outputs_untouched=2 of 2", out, case)
                self.assertIn("requests=1 failed=1", out, case)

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
            self.assertNotIn("unhandled", out)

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
            self.assertEqual(self.read(d, 0, 24), [f16(v * 2) for v in x])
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
            ("ok", {"strides": False}, "graph states no usable surface strides"),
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


if __name__ == "__main__":
    unittest.main()
