#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the Darwin arm64 probe without requiring Piano CPUs or a clock rate."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).with_name("oryon_residency.c").resolve()


class Residency(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.exe = Path(tmp.name) / "probe"

    def build(self, *flags, source=SOURCE):
        subprocess.run(["clang", "-std=gnu11", "-arch", "arm64", "-Wall", "-Wextra", "-Werror",
                        *flags, source, "-o", self.exe], check=True)

    def rows(self, *args):
        p = subprocess.run([self.exe, *args], check=True, timeout=15, capture_output=True,
                           text=True, env=dict(os.environ, UBSAN_OPTIONS="halt_on_error=1"))
        self.assertEqual(p.stderr, "")
        return [json.loads(line) for line in p.stdout.splitlines()]

    def coverage(self, piano):
        rows = self.rows(*(["--piano"] if piano else []))
        self.assertFalse(any(r["kind"] == "parent" for r in rows))
        meta = rows[0]
        self.assertEqual(meta["piano"], piano)
        self.assertEqual(meta["page"], os.sysconf("SC_PAGE_SIZE"))
        self.assertGreater(meta["ns_tick"], 0)
        groups = [r for r in rows if r["kind"] == "group"]
        bursts = [r for r in rows if r["kind"] == "burst"]
        self.assertCountEqual([(g["mode"], g["width"]) for g in groups],
                              [("plain", 1), ("default", 1), ("default", 3)] * 4)
        self.assertEqual(len(bursts), 20)
        self.assertEqual(sum(b["blocks"] == 512 for b in bursts), 4)
        for g in groups:
            self.assertCountEqual([b["worker"] for b in bursts if b["group"] == g["group"]],
                                  range(g["width"]))
        for b in bursts:
            self.assertGreater(b["tid"], 0)
            self.assertIn(b["blocks"], [512, 1024])
            self.assertEqual(b["runs"][0][0], 0)
            counts = [0, 0, 0]
            prev, prev_tick, prev_cpu = -1, 0, None
            for block, cpu, tick in b["runs"] + [[b["blocks"], None, b["end_ns"]]]:
                self.assertGreaterEqual(tick, prev_tick)
                if prev_cpu is not None:
                    self.assertNotEqual(prev_cpu, cpu)
                    self.assertGreaterEqual(block, prev + (cpu is not None))
                    c = int(prev_cpu >= 6) if piano and 0 <= prev_cpu < 8 else 2
                    counts[c] += block - prev
                prev, prev_tick, prev_cpu = block, tick, cpu
            self.assertEqual([b["d0_blocks"], b["d1_blocks"], b["unknown_blocks"]], counts)
        for r in rows:
            if r["kind"] in ("group", "clock", "touch"):
                for k in ("faults", "cow", "pageins", "mach_calls", "unix_calls", "csw"):
                    self.assertGreaterEqual(r[k], -1)
        clocks = [r for r in rows if r["kind"] == "clock"]
        self.assertCountEqual([r["name"] for r in clocks], ["control", "absolute", "direct", "continuous"])
        for r in clocks:
            self.assertEqual(r["explicit_svc3"], 32768 if r["name"] == "direct" else 0)
            self.assertGreater(r["ns_call"], 0)
        touches = [r for r in rows if r["kind"] == "touch"]
        self.assertCountEqual([(r["pass"], r["stride_pages"]) for r in touches],
                              [(0, 1), (1, 1), (0, 4), (1, 4)])
        for r in touches:
            self.assertEqual(r["writes"] * r["stride_pages"] * meta["page"], 16 << 20)

    def test_optimized(self):
        self.build("-O3")
        self.coverage(False)

    def test_sanitized(self):
        self.build("-O1", "-g", "-fsanitize=address,undefined")
        self.coverage(True)  # exercise classification only, no claim about host topology

    def test_parent(self):
        self.build("-O1", "-g", "-fsanitize=address,undefined")
        rows = self.rows("--piano", "--trace-parent")
        parents = [r for r in rows if r["kind"] == "parent"]
        self.assertEqual([r["group"] for r in parents], list(range(12)))
        self.assertEqual(len({r["tid"] for r in parents}), 1)
        for p in parents:
            starts = p["before_create_ns"]
            self.assertGreater(p["start_tick"], 0)
            bursts = [r for r in rows if r["kind"] == "burst" and r["group"] == p["group"]]
            self.assertEqual(len(starts), len(bursts))
            times = [ns for cpu, ns in starts + [p["before_join_ns"]]]
            self.assertEqual(times, sorted(times))
            for burst in bursts:
                self.assertLessEqual(times[burst["worker"]], burst["runs"][0][2])

    def test_transitions(self):
        src = self.exe.with_suffix(".c")
        src.write_text(f'#define main probe_main\n#include "{SOURCE}"\n#undef main\n' + """
int main(void) {
    piano = true;
    ns_per_tick = 2;
    struct burst b = {.blocks=10, .work=10*65536, .end=220, .count=6,
        .runs={{0,5,100},{3,6,130},{5,7,150},{6,-1,160},{7,1,170},{10,7,200}}};
    print_burst(&b, 90, 0, 0);
    return delta(10, 11) != 1 || delta(5, 4) != -1 || delta(3, INT_MAX) != -1;
}
""")
        self.build("-O1", "-fsanitize=address,undefined", source=src)
        b, = self.rows()
        self.assertEqual(b["first_d1_ns"], 60)
        self.assertEqual(b["crossings"], 2)
        self.assertEqual([b["d0_blocks"], b["d1_blocks"], b["unknown_blocks"]], [6, 3, 1])

    def test_usage(self):
        self.build("-O2")
        p = subprocess.run([self.exe, "--typo"], capture_output=True)
        self.assertEqual(p.returncode, 2)
        self.assertFalse(p.stdout)


if __name__ == "__main__":
    unittest.main()
