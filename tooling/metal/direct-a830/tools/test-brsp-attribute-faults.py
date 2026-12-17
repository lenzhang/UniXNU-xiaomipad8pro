#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Synthetic unit tests for brsp-attribute-faults.py (exact, multi, offset, unmatched)."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("brsp-attribute-faults.py")
spec = importlib.util.spec_from_file_location("brsp_attribute_faults", SCRIPT)
mod = importlib.util.module_from_spec(spec)
assert spec.loader is not None
sys.modules[spec.name] = mod
spec.loader.exec_module(mod)


SYNTHETIC_TRACE = """\
capture pid=114 name=WindowServer build=render:test out=/var/tmp/piano-direct-trace.out frames=100 match= submits=1 wall_tz=+0800 split=1
submit id=1 seq=101 fence=10 start=2026-12-18T01:36:19.614000 end=2026-12-18T01:36:19.614300 dur_us=300 pass=71 chunk=0 mode=gmem size=512x512 draws=2 pipelines=quad_vs/blur_fs(x2)
submit id=2 seq=102 fence=11 start=2026-12-18T01:36:19.614500 end=2026-12-18T01:36:19.614900 dur_us=400 pass=72 chunk=0 mode=sysmem size=3200x2136 draws=4 pipelines=quad_vs/sdf_fs(x4)
submit id=3 seq=103 fence=12 start=2026-12-18T01:36:19.615100 end=2026-12-18T01:36:19.615450 dur_us=350 pass=73 chunk=0 mode=sysmem size=3200x2136 draws=16 pipelines=variable_blur_vert_lph/glass_background_cr_lph(x5),fixed_vert_lph_spc/fixed_frag_lph_cpf(x11)
submit id=4 seq=104 fence=13 start=2026-12-18T01:36:19.615600 end=2026-12-18T01:36:19.615850 dur_us=250 pass=74 chunk=0 mode=sysmem size=3200x192 draws=3 pipelines=fixed_vert_lph_spc/fixed_frag_lph_cpf(x3)
submit id=5 seq=105 fence=14 start=2026-12-18T01:36:21.096800 end=2026-12-18T01:36:21.097400 dur_us=600 pass=168 chunk=0 mode=sysmem size=3200x2136 draws=7 pipelines=variable_blur_vert_lph/glass_background_cr_lph(x2),fixed_vert_lph_spc/fixed_frag_lph_cpf(x5)
capture-end captures=1
"""


class AttributeFaultsTests(unittest.TestCase):
    def test_exact_microsecond_and_unmatched(self) -> None:
        fault_log = """\
Timestamp               Ty Process[PID:TID]
2026-12-18 01:36:19.610000+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x3f3f8000 fsr 0x80000402 syn 0x100002 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
2026-12-18 01:36:19.615275+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
2026-12-18 01:36:19.615520+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
2026-12-18 01:36:21.097120+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
2026-12-18 01:36:25.000000+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
"""
        submits = mod.parse_submit_trace(SYNTHETIC_TRACE.splitlines())
        faults = mod.parse_fault_lines(fault_log.splitlines(), source="synth")
        attrs = mod.attribute_faults(submits, faults)
        stats = mod.summarize(attrs)
        self.assertEqual(stats["total_faults"], 5)
        self.assertEqual(stats["exact_one_submit"], 2)
        self.assertEqual(stats["multi_submit"], 0)
        self.assertEqual(stats["unmatched"], 3)
        # Fault 1 (before trace): unmatched, negative delta to submit 1.
        self.assertEqual(attrs[0].matches, ())
        self.assertEqual(attrs[0].nearest_submit_id, 1)
        self.assertEqual(attrs[0].nearest_delta_us, -4000)
        # Fault 2: exact match to pass 73 (submit 3).
        self.assertEqual([m.pass_id for m in attrs[1].matches], [73])
        # Fault 3 (in gap between submit 3 and submit 4): unmatched.
        self.assertEqual(attrs[2].matches, ())
        self.assertEqual(attrs[2].nearest_submit_id, 3)
        self.assertEqual(attrs[2].nearest_delta_us, +70)
        # Fault 4: exact match to pass 168 (submit 5).
        self.assertEqual([m.pass_id for m in attrs[3].matches], [168])
        # Fault 5 (after trace): unmatched.
        self.assertEqual(attrs[4].matches, ())
        self.assertEqual(attrs[4].nearest_submit_id, 5)
        self.assertGreater(attrs[4].nearest_delta_us, 0)

    def test_compact_millisecond_exact_and_ambiguous(self) -> None:
        # Matches real pad1 `log show --style compact` lines verbatim in shape.
        fault_log = """\
Timestamp               Ty Process[PID:TID]
2026-12-18 01:36:19.615 Df kernel.development[0:ff] (PianoA830) PianoA830: gpu fault cb0 far 0x3f3f8000 fsr 0x80000402 syn 0x100002 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
2026-12-18 01:36:21.097 Df kernel.development[0:ff] (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
"""
        submits = mod.parse_submit_trace(SYNTHETIC_TRACE.splitlines())
        faults = mod.parse_fault_lines(fault_log.splitlines(), source="compact")
        attrs = mod.attribute_faults(submits, faults)
        stats = mod.summarize(attrs)
        # .615 spans [.615000, .615999], overlapping BOTH pass 73 and pass 74 -> multi_submit!
        self.assertEqual([m.pass_id for m in attrs[0].matches], [73, 74])
        # .097 spans [.097000, .097999], overlapping ONLY pass 168 -> exact_one_submit!
        self.assertEqual([m.pass_id for m in attrs[1].matches], [168])
        self.assertEqual(stats["exact_one_submit"], 1)
        self.assertEqual(stats["multi_submit"], 1)
        self.assertEqual(stats["unmatched"], 0)

    def test_clock_offset_positive_and_negative(self) -> None:
        submits = mod.parse_submit_trace(SYNTHETIC_TRACE.splitlines())
        # Kernel timestamps shifted 12.5 ms EARLIER than trace timestamps.
        fault_log_early = """\
2026-12-18 01:36:19.602750+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
2026-12-18 01:36:21.084600+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
"""
        faults_early = mod.parse_fault_lines(fault_log_early.splitlines(), source="early")
        # Without offset: both unmatched.
        raw = mod.summarize(mod.attribute_faults(submits, faults_early, offset_ms=0.0))
        self.assertEqual(raw["exact_one_submit"], 0)
        self.assertEqual(raw["unmatched"], 2)
        # With +12.5 ms offset: both match exact submits (pass 73 and pass 168).
        shifted = mod.attribute_faults(submits, faults_early, offset_ms=+12.5)
        self.assertEqual(mod.summarize(shifted)["exact_one_submit"], 2)
        self.assertEqual([a.matches[0].pass_id for a in shifted], [73, 168])

        # Negative clock offset: kernel timestamp is 7.25 ms LATER than trace.
        fault_log_late = """\
2026-12-18 01:36:19.622500+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
"""
        faults_late = mod.parse_fault_lines(fault_log_late.splitlines(), source="late")
        self.assertEqual(mod.summarize(mod.attribute_faults(submits, faults_late))["unmatched"], 1)
        neg = mod.attribute_faults(submits, faults_late, offset_ms=-7.25)
        self.assertEqual(mod.summarize(neg)["exact_one_submit"], 1)
        self.assertEqual(neg[0].matches[0].pass_id, 73)

    def test_cli_end_to_end_and_filters(self) -> None:
        fault_log = """\
2026-12-18 01:36:19.615200+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
2026-12-18 01:36:19.615250+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0xdeadbeef fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=Safari ctx=2 slot=0 uche_client_pf 0x01 (CP)
2026-12-18 01:36:29.000000+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x3f3f8000 fsr 0x80000402 syn 0x100002 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP)
"""
        with tempfile.TemporaryDirectory() as tmp:
            trace_path = Path(tmp) / "trace.out"
            fault_path = Path(tmp) / "faults.txt"
            trace_path.write_text(SYNTHETIC_TRACE)
            fault_path.write_text(fault_log)

            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--trace", str(trace_path), "--faults", str(fault_path),
                 "--client", "BR_SP", "--owner", "WindowServer"],
                check=True,
                text=True,
                capture_output=True,
            )
            self.assertIn("pass=73(", res.stdout)
            self.assertIn("match=EXACT_ONE", res.stdout)
            self.assertIn("match=UNMATCHED", res.stdout)
            self.assertIn("SUMMARY: faults=2 exact_one_submit=1 multi_submit=0 unmatched=1", res.stdout)

            res_json = subprocess.run(
                [sys.executable, str(SCRIPT), "--trace", str(trace_path), "--faults", str(fault_path), "--json"],
                check=True,
                text=True,
                capture_output=True,
            )
            payload = json.loads(res_json.stdout)
            self.assertEqual(payload["summary"]["total_faults"], 3)
            self.assertEqual(payload["summary"]["exact_one_submit"], 2)
            self.assertEqual(payload["summary"]["unmatched"], 1)

    def test_blit_metadata_and_monotonic_at_us_attribution(self) -> None:
        trace_with_blit = """\
capture pid=170 name=WindowServer build=render:test out=/var/tmp/piano-direct-trace.out frames=100 match= submits=1 wall_tz=+0800 split=1
submit id=10 seq=200 fence=50 start=2026-12-18T04:48:54.574578 end=2026-12-18T04:48:54.574680 dur_us=102 pass=0 chunk=0 mode=blit size=2000x500 draws=0 pipelines=none path=linear-repack:copy2d ops=1 bytes=1000000 src=0x10000000 dst=0x20000000 pitch=2000/2048 chunks=1 ib_dwords=3013 at_start_us=900000000 at_end_us=900000102
submit id=11 seq=201 fence=51 start=2026-12-18T04:48:54.595000 end=2026-12-18T04:48:54.595500 dur_us=500 pass=3218 chunk=0 mode=sysmem size=3200x2136 draws=2 pipelines=variable_blur_vert_lph/glass_background_cr_lph,fixed_vert_lph_spc/fixed_frag_lph_cpf at_start_us=900020422 at_end_us=900020922
"""
        submits = mod.parse_submit_trace(trace_with_blit.splitlines())
        self.assertEqual(len(submits), 2)
        blit = submits[0]
        self.assertEqual(blit.mode, "blit")
        self.assertEqual(blit.size, "2000x500")
        self.assertEqual(blit.path, "linear-repack:copy2d")
        self.assertEqual(blit.ops, 1)
        self.assertEqual(blit.blit_bytes, 1000000)
        self.assertEqual(blit.src, "0x10000000")
        self.assertEqual(blit.dst, "0x20000000")
        self.assertEqual(blit.pitch, "2000/2048")
        self.assertEqual(blit.chunks, 1)
        self.assertEqual(blit.ib_dwords, 3013)
        self.assertEqual(blit.at_start_us, 900000000)
        self.assertEqual(blit.at_end_us, 900000102)

        # Wall clock skewed by -20.4 ms (would misattribute onto submit 10 blit!),
        # but monotonic at-us=900020600 lands cleanly inside pass=3218 (submit 11).
        fault_log = """\
2026-12-18 04:48:54.574600+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0x101003f3f8000 fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x81 (BR_SP) at-us=900020600
2026-12-18 04:48:54.574620+0800 0x10ff Default 0x0 0 0 kernel.development: (PianoA830) PianoA830: gpu fault cb0 far 0xdeadbeef fsr 0x80000402 syn 0x100000 0x3 sid 0x0 TERMINATE (bank) owner=WindowServer ctx=1 slot=0 uche_client_pf 0x01 (CP) at-us=900000050
"""
        faults = mod.parse_fault_lines(fault_log.splitlines(), source="mono")
        attrs = mod.attribute_faults(submits, faults)
        self.assertEqual([m.pass_id for m in attrs[0].matches], [3218])
        self.assertEqual([m.submit_id for m in attrs[1].matches], [10])
        report = mod.format_report(attrs)
        self.assertIn("path=linear-repack:copy2d", report)
        self.assertIn("bytes=1000000", report)
        self.assertIn("src=0x10000000", report)
        self.assertIn("dst=0x20000000", report)


if __name__ == "__main__":
    unittest.main()
