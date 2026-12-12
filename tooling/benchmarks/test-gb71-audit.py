#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Small synthetic inputs for the offline GB71 tools. No proprietary fixtures."""
import contextlib
import io
import json
from pathlib import Path
import runpy
import struct
import unittest

HERE = Path(__file__).resolve().parent
static = runpy.run_path(str(HERE / "gb71-static.py"))
upload = runpy.run_path(str(HERE / "gb71-upload.py"))
windows = runpy.run_path(str(HERE / "gb71-windows.py"))


def observation(t, phase, name, cpu=None):
    user, system = cpu or (t*20_000_000, t*4_000_000)
    state = (f"c0 res_ms=384:0,3532:{1000*t} max_limited_ms=0 | "
             f"c1 res_ms=4089:{500*t},4320:{500*t} max_limited_ms={t} future=4")
    return f"{t*10**9}\t{phase}\t{name}\t{user}\t{system}\t{t}\t0\t{t}\t{state}\n"


def trace(*lines):
    return io.StringIO("# pid=1 mach_timebase=125/3 clk_tck=100\n"
                       "uptime_ns\tphase\tmarker\tuser_mach\tsystem_mach\tfaults\tpageins\tcsw\tcpufreq\n"
                       + "".join(lines))


class AuditTests(unittest.TestCase):
    def test_upload_iterations(self):
        workload = dict(name="Sample", runtime=2, runtime_warmup=5, runtimes=[1, 2, 3], valid=1)
        data = json.dumps(dict(sections=[dict(name="Single", workloads=[workload])], future=42)).encode()
        body = (b'--example\r\nContent-Disposition: form-data; name="extra"\r\n\r\n{}\r\n'
                b'--example\r\nContent-Disposition: form-data; name="document"\r\n\r\n'
                + data + b'\r\n--example--\r\n')
        for source in (data, body):
            row, = upload["rows"](upload["document"](source))
            self.assertEqual(row[5:], (2, 3, 2, 5, 11, 1))

    def test_missing_iteration_data(self):
        partial = dict(name="Partial", runtime=1, valid=0)
        row, = upload["rows"](dict(sections=[dict(name="Multi", workloads=[partial])]))
        self.assertEqual(row[5:], (1, 0, None, None, None, 0))

    def test_missing_document(self):
        with self.assertRaisesRegex(ValueError, "no document"):
            upload["document"](b'--example\nContent-Disposition: form-data; name="other"\n\n{}\n--example--')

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
        last = observation(3, "SC", "end", (140_000_000, 12_000_000))
        row = next(windows["summarize"](trace(first, last)))
        self.assertEqual(row[-1], "6.25")  # 8 / (120 + 8), over two wall seconds
        empty = observation(3, "SC", "end", (20_000_000, 4_000_000))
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
