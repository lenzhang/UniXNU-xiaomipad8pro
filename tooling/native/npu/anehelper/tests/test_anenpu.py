#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The translation for the DSP (anenpu.c) and the skeleton's operators (../../dsp-skel/npu_skel.c, the code the DSP runs),
ASan + UBSan, on a model of the vector and matrix units, against the plain executor: 200 programs of random shape for every
unit kind (ANENPU_CASES: more), and what a session says when the DSP is absent, another one, wrong or gone.

Every input has patches of zeros, or is all zeros, or has its negative numbers cut off (np_check).
What the model cannot show: the vector unit's own float format rounds a little differently from IEEE, and time."""
import os
import re
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import hostbuild
import test_anemil as mil

COUNT = int(os.environ.get("ANENPU_CASES", "200"))
KINDS = "conv depthwise window groups pool elementwise neuron goc norm reduce view concat resize pad transpose matmul softmax network".split()
# Which kinds may be refused at all, and why.
REFUSED = {"pool": "an average without its uneven padding", "resize": "the nearest element at a factor of|linear .*|aligned corners of one element"}


class Translation(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = str(Path(cls.tmp.name) / "anenpu_cases")
        hostbuild.build(cls.exe, ("tests/anenpu_cases.c",) + hostbuild.NPU + hostbuild.GRAPH)
        cls.table = str(Path(cls.tmp.name) / "anehwx_table")
        hostbuild.build(cls.table, ("tests/anehwx_table.c",) + hostbuild.GRAPH)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_it(self, *args, **env):
        r = subprocess.run([self.exe, *map(str, args)], capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0", **env))
        return r.returncode, r.stdout + r.stderr

    def test_every_unit_kind(self):
        todo = [(k, 0, COUNT) for k in KINDS] + [("large", 8 * i, 8) for i in range(4)]
        with ThreadPoolExecutor(4) as pool:
            results = list(pool.map(lambda a: self.run_it(*a), todo))
        same = refused = 0
        worst = 0.0
        for (kind, _, count), (status, out) in zip(todo, results):
            with self.subTest(kind):
                self.assertEqual(status, 0, out[-3000:])
                m = re.search(r"(?m)^%s cases=(\d+) same=(\d+) refused=(\d+) wrong=0 worst=(\S+)$" % kind, out)
                self.assertTrue(m, out[-3000:])
                self.assertEqual(int(m.group(1)), count)
                reasons = re.findall(r"(?m)^\w+ \d+ refused: unit \w+: (.*?) \|", out)
                self.assertEqual(len(reasons), int(m.group(3)), out[-3000:])
                for why in reasons:
                    self.assertRegex(why, "^(%s)" % REFUSED.get(kind, "nothing$"))
                self.assertGreater(int(m.group(2)), 0.6 * count)
                same, refused, worst = same + int(m.group(2)), refused + int(m.group(3)), max(worst, float(m.group(4)))
        print("programs like the CPU's: %d, refused %d, largest difference %.2g of an output's size" % (same, refused, worst))

    def test_a_model_s_convolution_is_one_operation(self):
        """Convolution, bias and rectifier of a model.mil are one operation on the DSP, as those of a compiler's graph are;
        a value that something else reads too stays one of its own."""
        def conv(name, x, bias=True):
            return ('tensor<fp16, [1, 6, 9, 10]> %s = conv(pad = %s, pad_type = string("custom"), weight = %s, %sx = %s)[name = string("%s")]' % (
                    name, mil.ints(1, 1, 1, 1), mil.blob("fp16", (6, 6, 3, 3), weight), "bias = %s, " % mil.blob("fp16", (6,), offset) if bias else "", x, name))

        def relu(name, x):
            return 'tensor<fp16, [1, 6, 9, 10]> %s = relu(x = %s)[name = string("%s")]' % (name, x, name)
        f = mil.Weights()
        weight, offset = f.add("fp16", mil.small((6, 6, 3, 3)).v), f.add("fp16", mil.small((6,)).v)
        for body, operations in (([conv("a", "x"), relu("y", "a")], 1), ([conv("a", "x"), relu("c", "a"), conv("d", "c", False), relu("y", "d")], 2),
                                 ([conv("a", "x"), relu("c", "a"), 'tensor<fp16, [1, 6, 9, 10]> y = add(x = c, y = a)[name = string("y")]'], 3)):
            entry, r = mil.Mil.entry(self, mil.model([mil.tensor((1, 6, 9, 10), "x")], body), [mil.descriptor("x", (1, 6, 9, 10), False), mil.descriptor("y@output", (1, 6, 9, 10), True)], f)
            self.assertEqual(r.returncode, 0, r.stderr)
            status, out = self.run_it("entry", entry)
            self.assertEqual(status, 0, out)
            self.assertIn("entry: same, %d operations" % operations, out)

    def test_an_input_that_is_a_result_too(self):
        """A later part of a function can hand one of its inputs back as it is (anemil.c): like the CPU's, never zeros."""
        x = mil.tensor((1, 6, 9, 10), "x")
        entry, r = mil.Mil.entry(self, mil.model([x], ['tensor<fp16, [1, 6, 9, 10]> y = mul(x = x, y = fp16(3))[name = string("y")]']),
                                 [mil.descriptor("x", (1, 6, 9, 10), False), mil.descriptor("x@output", (1, 6, 9, 10), True), mil.descriptor("y@output", (1, 6, 9, 10), True)])
        self.assertEqual(r.returncode, 0, r.stderr)
        status, out = self.run_it("entry", entry)
        self.assertEqual(status, 0, out)
        self.assertIn("entry: same, ", out)

    def test_proof(self):
        status, out = self.run_it("probe")
        self.assertEqual(status, 0, out)
        self.assertEqual(re.findall(r"(?m)^pass (\d) of 4 ", out), ["1", "2", "3", "4"], out)

    def test_proof_fails(self):
        cases = {"wrong": "pass 1 of 4", "wrong@2": "pass 2 of 4", "wrong@3": "pass 3 of 4", "wrong@4": "pass 4 of 4", "fail@1": "pass 1 of 4", "fail@3": "pass 3 of 4", "abort@2": "pass 2 of 4", "nomemory": "pass 1 of 4"}
        for model, why in cases.items():
            with self.subTest(model):
                status, out = self.run_it("probe", NPU_MODEL=model)
                self.assertEqual(status, 1, out)
                self.assertRegex(out, r"(?m)^probe: " + why)
                self.assertNotIn("ERROR", out)

    def test_session_does_not_open(self):
        for model, why in {"nofile": "did not open: 0x", "nodriver": "did not open: 0x", "version": "not the version", "novtcm": "no matrix unit or no memory", "nohmx": "no matrix unit or no memory"}.items():
            with self.subTest(model):
                status, out = self.run_it("open", NPU_MODEL=model)
                self.assertEqual(status, 1, out)
                self.assertRegex(out, r"(?m)^open: .*" + why)


if __name__ == "__main__":
    unittest.main()
