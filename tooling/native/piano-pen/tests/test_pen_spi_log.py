#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tooling/native/piano-pen/pen-spi-log.py."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parents[1] / "pen-spi-log.py"


def run_tool(*args, stdin_text=None):
    return subprocess.run(
        [sys.executable, str(TOOL), *args],
        input=stdin_text,
        text=True,
        capture_output=True,
        check=True,
    )


class PenSpiLogTest(unittest.TestCase):
    def test_9600khz_baseline_deltas(self):
        sample = "\n".join([
            "PianoTouch: start: piano-touch=2 (the native touch screen for macOS)",
            "PianoTouch: geni: SE2 clock 19200000 Hz (RCG cfg 00000001, divider 00000000): SPI 9600000 Hz wanted, GENI divider 2 -> 9600000 Hz",
            "PianoTouch: geni: loopback PASSED (rc 0, 190 us): 64/64 bytes back",
            "PianoTouch: recovery: SRAM restoration complete",
            "PianoTouch: recovery: SRAM restoration complete",
            "PianoTouch: frames at 6893 s: 120 reads/s, 120 edges/s; checksum ok 593005, bad 917, inconsistent 18; types {3:593005}; read 5236 us avg, 8744 max",
        ]) + "\n"
        res = run_tool("-", stdin_text=sample)
        self.assertIn("---- a boot", res.stdout)
        self.assertIn("SPI      geni: SE2 clock 19200000 Hz (RCG cfg 00000001, divider 00000000): SPI 9600000 Hz wanted, GENI divider 2 -> 9600000 Hz", res.stdout)
        self.assertIn("loopback geni: loopback PASSED", res.stdout)
        self.assertIn("  6893 s   120 reads/s  ok +593005  bad +917  inconsistent +18  reloads +2  type-29 0  read 5236 us avg, 8744 max", res.stdout)

    def test_19200khz_multiminute_deltas(self):
        sample = "\n".join([
            "PianoTouch: start: piano-touch=2 (the native touch screen for macOS)",
            "PianoTouch: geni: SE2 clock 19200000 Hz (RCG cfg 00000001, divider 00000000): SPI 19200000 Hz wanted, GENI divider 1 -> 19200000 Hz",
            "PianoTouch: geni: loopback PASSED (rc 0, 182 us): 64/64 bytes back",
            "PianoTouch: recovery: SRAM restoration complete",
            "PianoTouch: frames at 386 s: 119 reads/s, 119 edges/s; checksum ok 44938, bad 1, inconsistent 1; types {3:44938}; read 2408 us avg, 3545 max",
            "PianoTouch: pen: connected over Bluetooth",
            "PianoTouch: pen: scan on taken",
            "PianoTouch: frames at 686 s: 143 reads/s, 143 edges/s; checksum ok 88683, bad 1, inconsistent 1; types {3:73124 29:15559}; read 2409 us avg, 3545 max",
            "PianoTouch: pen: type-29 packets 15559, valid 15552, bad 7; 10678 with a pen, left 48 times, its frames stopped 0 times, longest gap 9 ms",
        ]) + "\n"
        with tempfile.TemporaryDirectory() as td:
            log = Path(td) / "pen.log"
            log.write_text(sample, encoding="utf-8")
            res = run_tool(str(log))
        self.assertIn("GENI divider 1 -> 19200000 Hz", res.stdout)
        self.assertIn("   386 s   119 reads/s  ok +44938  bad +1  inconsistent +1  reloads +1  type-29 0  read 2408 us avg, 3545 max", res.stdout)
        self.assertIn("   686 s   143 reads/s  ok +43745  bad +0  inconsistent +0  reloads +0  type-29 15559  read 2409 us avg, 3545 max", res.stdout)
        self.assertIn("pen      pen: type-29 packets 15559, valid 15552, bad 7; 10678 with a pen", res.stdout)

    def test_multi_boot_resets_counters(self):
        sample = "\n".join([
            "PianoTouch: start: piano-touch=2 (first boot)",
            "PianoTouch: recovery: SRAM restoration complete",
            "PianoTouch: frames at 86 s: 119 reads/s, 119 edges/s; checksum ok 1000, bad 5, inconsistent 2; types {3:1000}; read 5100 us avg, 7000 max",
            "PianoTouch: start: piano-touch=2 (second boot)",
            "PianoTouch: frames at 86 s: 119 reads/s, 119 edges/s; checksum ok 500, bad 0, inconsistent 0; types {3:500 29:10}; read 2400 us avg, 3500 max",
        ]) + "\n"
        res = run_tool("-", stdin_text=sample)
        self.assertEqual(res.stdout.count("---- a boot"), 2)
        self.assertIn("    86 s   119 reads/s  ok +500  bad +0  inconsistent +0  reloads +0  type-29 10  read 2400 us avg, 3500 max", res.stdout)

    def test_privacy_filters_coordinates_and_addresses(self):
        sample = "\n".join([
            "PianoTouch: start: piano-touch=2 (privacy test)",
            "PianoTouch: contact 1 down at (1234, 567) px, peak 900, area 12 nodes, frame 42",
            "PianoTouch: BleMacAddress=02:11:22:33:44:55",
            "PianoTouch: frames at 60 s: 120 reads/s, 120 edges/s; checksum ok 100, bad 0, inconsistent 0; types {3:100}; read 2405 us avg, 3100 max",
        ]) + "\n"
        res = run_tool("-", stdin_text=sample)
        self.assertNotIn("1234", res.stdout)
        self.assertNotIn("567", res.stdout)
        self.assertNotIn("02:11:22:33:44:55", res.stdout)
        self.assertIn("read 2405 us avg, 3100 max", res.stdout)

    def test_help_flag(self):
        res = run_tool("--help")
        self.assertIn("usage:", res.stdout.lower())
        self.assertIn("log", res.stdout.lower())
        self.assertIn("stdin", res.stdout.lower())


if __name__ == "__main__":
    unittest.main()
