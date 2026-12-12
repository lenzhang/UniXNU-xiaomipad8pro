#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Small synthetic inputs for the offline GB71 tools. No proprietary fixtures."""
import contextlib
import io
from pathlib import Path
import runpy
import struct
import unittest

HERE = Path(__file__).resolve().parent
static = runpy.run_path(str(HERE / "gb71-static.py"))
windows = runpy.run_path(str(HERE / "gb71-windows.py"))


def observation(t, phase, name):
    state = (f"c0 res_ms=384:0,3532:{1000*t} max_limited_ms=0 | "
             f"c1 res_ms=4089:{500*t},4320:{500*t} max_limited_ms={t} future=4")
    return f"{t*10**9}\t{phase}\t{name}\t{t*20_000_000}\t{t*4_000_000}\t{t}\t0\t{t}\t{state}\n"


def trace(*lines):
    return io.StringIO("# pid=1 mach_timebase=125/3 clk_tck=100\n"
                       "uptime_ns\tphase\tmarker\tuser_mach\tsystem_mach\tfaults\tpageins\tcsw\tcpufreq\n"
                       + "".join(lines))


class AuditTests(unittest.TestCase):
    def test_markers_are_starts(self):
        stream = trace(observation(0, "startup", "start"), observation(1, "SC", "First"),
                       observation(3, "SC", "Second"), observation(7, "MC", "First"),
                       observation(10, "MC", "end"))
        rows = list(windows["summarize"](stream))
        self.assertEqual([row[2] for row in rows], ["2.00", "4.00", "6.00", "3.00", "3.00"])
        self.assertEqual(rows[2][3:6], ("6.00", "1.00", "1.000"))
        self.assertEqual(rows[2][-4:-1], ("3532.0", "4204.5", "0.006"))

    def test_kernel_fraction_uses_child_cpu(self):
        first = observation(1, "SC", "First")
        last = observation(3, "SC", "end").replace("60000000", "140000000")
        row = next(windows["summarize"](trace(first, last)))
        self.assertEqual(row[-1], "6.25")  # 8 / (120 + 8), over two wall seconds
        empty = observation(3, "SC", "end").replace("60000000", "20000000").replace("12000000", "4000000")
        self.assertEqual(next(windows["summarize"](trace(first, empty)))[-1], "NA")

    def test_incomplete_interval(self):
        self.assertEqual(list(windows["summarize"](trace(observation(0, "SC", "First")))), [])

    def test_counter_reset(self):
        with self.assertRaisesRegex(ValueError, "reset"):
            list(windows["summarize"](trace(observation(4, "SC", "A"), observation(2, "SC", "B"))))

    def test_table_with_digits_and_task_callback(self):
        data = bytearray(512)
        data[:7] = b"__TEXT\0"
        struct.pack_into("<Q", data, 16, 0x100000000)
        name = b"N3tbb6detail2d1IZN20HTML5BrowserWorkload6workerEvE"
        data[256:256+len(name)] = name
        fixups = ["__DATA_CONST __const 0x100000208 rebase 0x100000100",
                  "__DATA_CONST __const 0x100000300 rebase 0x100000200",
                  "__DATA_CONST __const 0x100000308 rebase 0x100000abc"]
        groups, _ = static["vtables"](data, fixups, {0x100000abc})
        self.assertEqual(groups, {"HTML5BrowserWorkload": {0x100000abc}})

    def test_only_direct_edges(self):
        lines = ["100000100:\tbl\t0x100000200", "100000104:\tblr\tx8",
                 "100000200:\tb\t0x100000100", "100000300:\tsdot.4s\tv0, v1, v2"]
        with contextlib.redirect_stdout(io.StringIO()):
            edges, sites = static["scan"](lines, {0x100000100, 0x100000200, 0x100000300})
        found = static["paths"]({0x100000100}, edges)
        self.assertEqual(found[0x100000200], (0x100000100, 0x100000200))
        self.assertNotIn(0x100000300, found)
        self.assertEqual(sites[0x100000300], {"sdot"})


if __name__ == "__main__":
    unittest.main()
