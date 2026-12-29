#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Core ML "ML Program" models built from their model.mil against the outputs a Mac's engine gave for the same inputs.

ANEMIL_REFERENCE_DIR names a private folder (Apple model files, never in the repository):
  <dir>/models/<model>/compiled/<name>.mlmodelc/model.mil      the compiled model
  <dir>/models/<model>/.../<arch>/model.hwx                    its compiled program
  <dir>/models/<model>/run*/{inputs/<tensor>__<pattern>.npy, outputs/<pattern>/<tensor>.npy}
Every case is computed twice: by the plain executor (which checks the reader the DSP translation uses) and by the product,
a request to the helper's core with the system's runtime in the CPU child. The optimized builds run every case; the rand1
pattern of each model runs in the ASan + UBSan builds instead. Without the folder the cases are skipped. Every program
either agrees (cosine at least 0.995 for every output) or is refused with the name of an operation; anything else fails.
"""
import ast
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from array import array
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hostbuild  # noqa: E402

REF = Path(os.environ.get("ANEMIL_REFERENCE_DIR", "/nonexistent")) / "models"
PATTERNS = ["zeros", "ones", "ramp", "rand1", "rand2"]
# model folder, compiled model name fragment, program folder, run folder
MODELS = [("conv_c64s64", "conv_c64s64", "programs", "run_cpu_ne"), ("g1_iphone_gaze", "iphone", "program", "run"),
          ("g2_ipad_gaze", "ipad", "program", "run")] + \
         [("t_vmtracker", f, "program/" + f, "run_" + f) for f in ("initialFrame", "regularFrame", "updateFrame")]

# Outputs below the limit, each with its own floor. Measured 2026-12-22: these models are sensitive to rounding on flat
# inputs. Our float32 run agrees with Core ML's own GPU run (0.9994 or more), and for the ipad model that GPU run is as
# far from the engine as we are (0.988 and 0.989 on the same two outputs), so the translation is not what differs.
SENSITIVE = {("ipad", "zeros", "devicegaze_probs@output"): 0.98, ("ipad", "ones", "devicegaze_probs@output"): 0.99,
             ("updateFrame", "ones", "update_h@output"): 0.99, ("updateFrame", "ones", "update_v@output"): 0.99}
# The product computes in half precision, as the system's runtime does on the CPU. Measured 2026-12-23: Core ML's own
# CPU-only run of the ipad and tracker models has the same cosines to the engine, all six digits of every output.
PRODUCT = {("ipad", "zeros", "devicegaze_probs@output"): 0.986, ("ipad", "ones", "devicegaze_probs@output"): 0.965,
           ("ipad", "rand1", "devicegaze_probs@output"): 0.993, ("ipad", "rand2", "devicegaze_probs@output"): 0.991,
           ("regularFrame", "zeros", "regular_h@output"): 0.993, ("regularFrame", "ones", "regular_prob@output"): 0.991,
           ("updateFrame", "ones", "update_h@output"): 0.982, ("updateFrame", "ones", "update_prob@output"): 0.991,
           ("updateFrame", "ones", "update_v@output"): 0.983}


def npy(path):
    data = Path(path).read_bytes()
    size = struct.unpack("<H", data[8:10])[0]
    head = ast.literal_eval(data[10:10 + size].decode())
    kind = {"<f4": "f", "<f2": "e"}[head["descr"]]
    if head["fortran_order"]:
        raise ValueError(path)
    body = data[10 + size:]
    return array("f", struct.unpack("<%d%s" % (len(body) // struct.calcsize(kind), kind), body))


def cosine(a, b):
    na, nb = math.sqrt(math.fsum(x * x for x in a)), math.sqrt(math.fsum(x * x for x in b))
    if na == 0 or nb == 0:
        return 1.0 if na == nb else 0.0
    return math.fsum(x * y for x, y in zip(a, b)) / (na * nb)


@unittest.skipUnless(REF.is_dir(), "ANEMIL_REFERENCE_DIR has no models")
class Reference(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.table, cls.fast, cls.checked = (str(Path(cls.tmp.name) / n) for n in ("anehwx_table", "run", "run_checked"))
        hostbuild.build(cls.table, ("tests/anehwx_table.c",) + hostbuild.GRAPH)
        hostbuild.build(cls.checked, ("tests/anegraph_run.c",) + hostbuild.EXECUTOR)
        hostbuild.build(cls.fast, ("tests/anegraph_run.c",) + hostbuild.EXECUTOR, mode=hostbuild.FAST)
        for name, mode in (("product", hostbuild.FAST), ("product_checked", hostbuild.CHECKED)):
            (Path(cls.tmp.name) / name).mkdir()
            hostbuild.build(Path(cls.tmp.name) / name / "anecore_sim", ("tests/anecore_sim.c",) + hostbuild.CORE, mode=mode)
            hostbuild.build(Path(cls.tmp.name) / name / "piano-ane-cpu", hostbuild.CPU_CHILD, mode=mode)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def one(self, model, name, program, run, pattern, work):
        folder = REF / model
        compiled = next(p for p in sorted((folder / "compiled").glob("*.mlmodelc")) if name in p.name)
        hwx = sorted((folder / program).glob("h1*/**/*.hwx"))
        self.assertTrue(hwx, program)
        cid = ("%064x" % 1) + "_" + ("%064x" % 2)
        entry = Path(work) / pattern / "store" / cid                              # as an earlier load left it
        for out in ("out", "product"):
            (entry / out).mkdir(parents=True)
        subprocess.run([self.table, str(hwx[0]), str(compiled / "model.mil"), str(entry / "mil-source")], check=True)
        lines = (entry / "mil-source").read_text().splitlines()[5:]
        ports = [(ln.split()[0] == "1", ln.split(" ", 10)[10]) for ln in lines]
        inputs = folder / run / "inputs"
        files = []
        for output, port in ports:
            if output:
                continue
            stored = inputs / ("%s__%s.npy" % (port, pattern))
            if not stored.is_file():          # the program starts behind the cast and the added batch dimension
                stored = next(inputs.glob("*__%s.npy" % pattern))
            files.append(entry / (port + ".f32"))
            files[-1].write_bytes(npy(stored).tobytes())
        r = subprocess.run([self.checked if pattern == "rand1" else self.fast, str(entry), str(entry / "out")] + [str(f) for f in files], capture_output=True, text=True)
        if r.returncode:
            return pattern, r.stderr.strip()[-300:], {}
        exe = Path(self.tmp.name) / ("product_checked" if pattern == "rand1" else "product") / "anecore_sim"
        r = subprocess.run([str(exe), "/nonexistent", str(entry.parent), cid, str(entry / "product"), "ok"] +
                           [str(entry / (p + ".f32")) for p in sorted((p for output, p in ports if not output), key=str.encode)],
                           capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-1000:])
        self.assertRegex(r.stdout, r"route=mil-source creates=1 requests=1 failed=0 .* ran=cpu ")
        result = {}
        for i, port in enumerate(p for output, p in ports if output):
            plain = port.replace("@output", "")
            want = folder / run / "outputs" / pattern / (plain + ".npy")
            want = npy(want) if want.is_file() else None
            for who, file in (("executor", "out/%d.f32" % i), ("product", "product/%s.f32" % plain.replace("/", "_"))):
                ours = array("f", (entry / file).read_bytes())
                if want:
                    self.assertEqual(len(want), len(ours), port)
                result[who, port] = want and (cosine(ours, want), max(abs(a - b) for a, b in zip(ours, want)))
        return pattern, "", result

    def test_reference_programs(self):
        jobs = [(m, p) for m in MODELS for p in PATTERNS]
        with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(4) as pool:
            done = list(pool.map(lambda j: (j[0], self.one(*j[0], j[1], str(Path(work) / (j[0][0] + j[0][1])))), jobs))
        compared, below = 0, 0
        for (model, name, _, _), (pattern, refused, result) in done:
            with self.subTest(model=model, name=name, pattern=pattern):
                print("%-16s %-14s %-6s %s" % (model, name, pattern, refused or "  ".join(
                    "%s:%s=%s" % (*k, "not kept" if v is None else "%.6f(max diff %.4g)" % v) for k, v in result.items())))
                if refused:
                    self.assertRegex(refused, r"operation \w+ is not served")
                    continue
                self.assertTrue(any(result.values()))
                for (who, port), v in result.items():
                    if v:
                        compared += 1
                        below += v[0] < 0.995
                        with self.subTest(who=who, port=port):
                            self.assertGreaterEqual(v[0], (PRODUCT if who == "product" else SENSITIVE).get((name, pattern, port), 0.995))
        print("outputs compared: %d, below 0.995 (listed as sensitive to rounding): %d" % (compared, below))


if __name__ == "__main__":
    unittest.main()
