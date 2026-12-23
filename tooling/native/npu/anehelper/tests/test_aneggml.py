#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The translation of a compiler input graph into the graph library (aneggml.c), on the library's CPU backend.

Every synthetic graph of test_anegraph_c.py that our executor accepts is also run through the translation; the two
results must agree. Needs a built llama.cpp tree (the pinned revision, see LLAMA-HEXAGON.md of the fastrpc port):
ANEGGML_LLAMA_DIR=<tree with ggml/include and build/bin>; without it the cases are skipped.
"""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

import test_anegraph_c as base

LLAMA = os.environ.get("ANEGGML_LLAMA_DIR", "")
# Forms the translation refuses by design (our executor keeps serving them): unit name -> reason fragment.
NOT_TRANSLATED = {}


@unittest.skipUnless(LLAMA and (Path(LLAMA) / "build/bin").is_dir(), "ANEGGML_LLAMA_DIR is not a built llama.cpp tree")
class Translation(base.CExecutor):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.gg = str(Path(cls.tmp.name) / "anegraph_ggml_run")
        cls.bin = str(Path(LLAMA) / "build/bin")
        cmd = ["xcrun", "clang", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DACCELERATE_NEW_LAPACK",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-I", str(Path(LLAMA) / "ggml/include"),
               "-o", cls.gg, str(base.SRC / "anegraph_ggml_run.c"), str(base.SRC / "aneggml.c"), str(base.SRC / "anegraph.c"),
               "-L", cls.bin, "-lggml", "-lggml-base", "-Wl,-rpath," + cls.bin, "-framework", "Accelerate",
               "-framework", "CoreFoundation"]
        subprocess.run(cmd, check=True)
        cls.translated = 0

    @classmethod
    def tearDownClass(cls):
        print(f"\ntranslated and compared: {cls.translated} graphs")
        super().tearDownClass()

    def run_graph(self, net, x, fp32=True):
        r, outs = super().run_graph(net, x, fp32)
        if r.returncode == 0:
            d = tempfile.mkdtemp(dir=self.tmp.name)
            net.write(d)
            inp = Path(d) / "in.f32"
            inp.write_bytes(base.struct.pack("<%df" % len(x), *x))
            g = subprocess.run([self.gg, d, self.bin, d, "--runs", "1", "--max-relative", "0.004", str(inp)],
                               capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
            if g.returncode == 1 and "not translated:" in g.stderr:
                reason = g.stderr.split("not translated:")[1].strip()
                self.assertTrue(any(k in reason and v in reason for k, v in NOT_TRANSLATED.items()), reason)
            else:
                self.assertEqual(g.returncode, 0, g.stdout[-1500:] + g.stderr[-800:])
                self.assertIn("compare PASS", g.stdout)
                type(self).translated += 1
        return r, outs




if __name__ == "__main__":
    unittest.main()
