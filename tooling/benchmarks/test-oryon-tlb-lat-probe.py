#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the complete arm64 Mac probe under optimization and instrumentation."""
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

SOURCE = Path(__file__).with_name("oryon_tlb_lat_probe.c")
MIB = 1024 * 1024


class Probe(unittest.TestCase):
    def build(self, *flags):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.binary = Path(tmp.name) / "tlb"
        subprocess.run(["clang", "-arch", "arm64", "-std=gnu11", "-Wall", "-Wextra",
                        "-Werror", *flags, SOURCE, "-o", self.binary], check=True)

    def run_probe(self, *args):
        start = time.monotonic()
        result = subprocess.run([self.binary, *args], capture_output=True, text=True,
                                timeout=60, env=dict(os.environ, UBSAN_OPTIONS="halt_on_error=1"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        print(f"{' '.join(args) or 'text'} took {time.monotonic() - start:.3f} s", flush=True)
        return result.stdout

    def coverage(self):
        checks = json.loads(self.run_probe("--json", "--self-test"))
        by_name = {r["name"]: r for r in checks if r["kind"] == "test"}
        self.assertEqual(by_name["rings"]["cases"], 30)
        self.assertEqual(by_name["edges"]["bzero_cases"], 128)
        self.assertTrue(all(r["failures"] == 0 for r in by_name.values()))

        density = [r for r in json.loads(self.run_probe("--density-sweep", "--json"))
                   if r["kind"] == "density"]
        slots = [1 << i for i in range(7)]
        self.assertEqual([(r["name"], r["slots_per_4k"]) for r in density],
                         [("contract", n) for n in slots] + [("expand", n) for n in reversed(slots)])
        for r in density:
            self.assertEqual(r["nodes"], 65536)
            self.assertEqual(r["loads"], r["nodes"] * 4)
            self.assertEqual(r["span_kib"] * 1024 * r["slots_per_4k"], 256 * MIB)
            self.assertEqual(r["pages"] * os.sysconf("SC_PAGE_SIZE"), r["span_kib"] * 1024)
            self.assertGreaterEqual(r["faults"], -1)
            self.assertGreater(r["ns_load"], 0)
            self.assertGreater(r["cycles_est"], 0)

        copies = [r for r in json.loads(self.run_probe("--json", "--copy-sweep"))
                  if r["kind"] == "copy"]
        expected = {(op, n, skew, trial)
                    for op in ("memcpy", "ldp_stp", "ldnp_stp", "ldp_stnp", "ldnp_stnp")
                    for n in (4096, 16352, 16384, 16416, 4 * MIB, 16 * MIB, 64 * MIB)
                    for skew in (0, 64) for trial in range(2)}
        self.assertCountEqual([(r["name"], r["bytes"], r["dst_skew"], r["trial"])
                               for r in copies], expected)
        for r in copies:
            self.assertEqual(r["verified"], 1)
            self.assertEqual(r["reps"], 64 * MIB // r["bytes"])
            self.assertGreater(r["payload_gbs"], 0)
            self.assertTrue(math.isclose(r["stream_gbs"], 2 * r["payload_gbs"], rel_tol=1e-8))

        rows = json.loads(self.run_probe("--json"))

        def select(kind, name=None):
            return [r for r in rows if r["kind"] == kind and (name is None or r["name"] == name)]

        for row in rows:
            for x in row.values():
                if isinstance(x, float):
                    self.assertTrue(math.isfinite(x))
        meta = select("system", "arm64")[0]
        self.assertEqual(meta["page_bytes"], os.sysconf("SC_PAGE_SIZE"))
        access = select("system", "access")[0]
        self.assertAlmostEqual(access["mach_hz"] * meta["ns_tick"] / 1e9, 1)
        if not access["cntfrq_signal"]:
            self.assertGreater(access["cntfrq_hz"], 0)
        primitives = {r["name"] for r in select("primitive") if r["ns_op"] > 0}
        self.assertTrue({"loop", "mach_absolute_time", "yield", "dsb_ish", "isb",
                         "unfair_lock_unlock"} <= primitives)
        for name, sig in [("cntvct_el0", "cntvct_signal"), ("sevl_wfe", "event_signal"),
                          ("cntvct_ordered_5_4", "cntvct_signal"),
                          ("dc_zva", "zva_signal")]:
            self.assertEqual(name in primitives, access[sig] == 0)
        windows = copies + density + select("library") + select("primitive") + select("chase")
        for r in windows:
            self.assertGreater(r["wall_ns"], 0)
            self.assertTrue(r["thread_ns"] == -1 or r["thread_ns"] > 0)
            self.assertGreaterEqual(r["faults"], -1)
            for endpoint in ("cpu_before", "cpu_after"):
                self.assertGreaterEqual(r[endpoint], -1)
            if r["kind"] in ("library", "copy"):
                rate = r["bytes"] * r["reps"] / r["wall_ns"]
                self.assertTrue(math.isclose(rate, r.get("gbs", r.get("payload_gbs")), rel_tol=1e-8))
            elif r["kind"] == "primitive":
                self.assertTrue(math.isclose(r["wall_ns"], 32768 * r["ns_op"], rel_tol=1e-8))
            else:
                self.assertTrue(math.isclose(r["wall_ns"], r["loads"] * r["ns_load"], rel_tol=1e-8))
        self.assertTrue(any(r["thread_ns"] > 0 for r in copies))
        if access["zva_verified"]:
            self.assertEqual(access["zva_bytes"], 4 << (access["dczid"] & 15))
        sp = select("vm", "superpage_2mb")[0]
        self.assertEqual(sp["success"], sp["kr"] == 0)
        self.assertEqual(sp["invalid_argument"], sp["kr"] == 4)
        self.assertEqual(len(select("touch", "superpage_request")), sp["success"])
        for mode in ["first", "prefault", "resident", "after_dontneed", "after_free"]:
            self.assertEqual({r["pass"] for r in select("touch", mode)}, set(range(3)))
        for r in select("touch"):
            self.assertGreater(r["ns_touch"], 0)
            self.assertAlmostEqual(r["span_gbs"] * r["ns_touch"], 4096, places=4)
            if r["faults"] > 0:
                self.assertAlmostEqual(r["ns_fault"] * r["faults"] * 4096 /
                                       (r["ns_touch"] * r["bytes"]), 1)
            else:
                self.assertEqual(r["ns_fault"], -1)
        self.assertEqual(len(select("vm", "churn")), 3)
        for r in select("vm", "churn"):
            self.assertGreater(r["map_first_unmap_gbs"], 0)
            if not r["reuse_errno"]:
                self.assertIn(r["pass"], {x["pass"] for x in select("touch", "after_reuse")})
        for op in ["bzero", "memcpy"]:
            self.assertEqual({r["bytes"] for r in select("library", op)
                              if r["verified"] and r["gbs"] > 0},
                             {4096, 256 * 1024, 4 * MIB, 64 * MIB})

        kib = {16, 64, 256, 1024, 4096, 8192, 12288, 24576, 65536, 262144}
        for mode, stride in [("line", 64), ("sparse", 4096), ("packed", meta["line_bytes"])]:
            self.assertEqual({r["span_kib"] for r in select("chase", mode)}, kib)
            for r in select("chase", mode):
                self.assertEqual(r["stride"], stride)
                n = r["span_kib"] * 1024 // (64 if mode == "line" else 4096)
                self.assertEqual(r["nodes"], n)
                self.assertEqual(r["pages"], math.ceil(n * stride / meta["page_bytes"]))
                self.assertGreaterEqual(r["loads"], n)
                self.assertEqual(r["loads"] % n, 0)
                self.assertGreater(r["ns_load"], 0)
                cycles = r["ns_load"] * (r["pre_mhz"] + r["post_mhz"]) / 2000
                self.assertTrue(math.isclose(cycles, r["cycles_est"], rel_tol=1e-8))

        protocols = ["ldar_stlr"]
        if not select("system", "pair")[0]["lse_signal"]:
            protocols += ["ldar_ldaddal", "ldaddal_swpal"]
        for name in protocols:
            self.assertTrue(set(range(6)) <= {r["trial"] for r in select("ping", name)})
            for r in select("ping", name):
                self.assertGreater(r["roundtrip_ns"], 0)
                self.assertTrue(math.isclose(r["roundtrip_ns"], 2 * r["one_way_est_ns"],
                                             rel_tol=1e-8))
                if r["same_cluster_est"] == 1:
                    self.assertEqual(r["a_before"], r["a_after"])
                    self.assertEqual(r["b_before"], r["b_after"])
                    self.assertNotEqual(r["a_before"], r["b_before"])
                    self.assertEqual(r["a_before"] < 6, r["b_before"] < 6)

    def test_optimized(self):
        self.build("-O3")
        self.coverage()

    def test_sanitized(self):
        self.build("-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all")
        self.coverage()

    def test_text(self):
        self.build("-O3")
        self.assertIn("test rings cases=30 failures=0", self.run_probe("--self-test"))
        output = self.run_probe()
        for prefix in ["chase sparse", "vm superpage_2mb", "primitive yield", "ping ldar_stlr"]:
            self.assertIn("\n" + prefix + " ", output)

    def test_usage(self):
        self.build("-O3")
        result = subprocess.run([self.binary, "--unknown"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("--self-test", result.stderr)
        self.assertEqual(result.stdout, "")


if __name__ == "__main__":
    unittest.main()
