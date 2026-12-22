# SPDX-License-Identifier: MIT
"""Host unit tests of tooling/ui-score's parsers: python3 -m unittest discover -s tooling/ui-score/tests"""
import base64
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from uiscore import parsers as P  # noqa: E402

CP = """cp-timing samples=256 seen=5189 untimed=12 invalid=0 early=0 slow=0 jumps=0 pending=0 mach-per-tick=5/4 (us, last 256 framed submissions)
submit-to-start n=256 mean=1539 p50=5 p95=10757 max=14814
cp-exec n=256 mean=20087 p50=21668 p95=24724 max=24982
fence-drain n=256 mean=1 p50=1 p95=1 max=2
signal n=256 mean=6 p50=5 p95=13 max=24
"""

IDLE = ('state=on bits=1 hz=120 target=120 idle_hz=60 dark_hz=30 idle_ms=1100 deep_ms=0 display=on armed=1 frames=1640 '
        'why="frame counters disagree with the target cadence" fail_counts="x:1"')

LOG = """2026-12-14 00:05:25.485 Df kernel.development[0:95a8] (PianoVideo) PianoVideoVT row66 sync-completion: dsta pid 11659 name WallpaperAerials native session 1446379521 codec 68766331 async-flag-cleared 1 pipeline 0 dfrm-reply-after-Demt-ACK 1 hardware-decode 1
2026-12-14 00:05:25.178 Df kernel.development[0:95a8] (PianoVideo) PianoVideoVT start codec 68766331 active 3840x2160 coded 3840x2160 profile 2 level 183 coded-rate 0/0 source none workload-units-per-sec 972000 decision admit
2026-12-14 00:05:30.000 Df kernel.development[0:b3] (NativeGopDisplay) NativeGopDisplay: flip mode: 100 swaps flipped (no copy, no refresh copies; 90 '&BGA' plane 0), 3 copied (PianoDpu refused them, is not serving, or a cursor was on the panel: 0); surface maps: 1 prepared read-only, 0 failed; cursor_plane=on plane_swaps=1 plane_moves=2 plane_surface_changes=0 plane_seed_changes=0 plane_cache_mode=0 refusals=none
2026-12-14 00:06:30.000 Df kernel.development[0:b3] (NativeGopDisplay) NativeGopDisplay: flip mode: 7100 swaps flipped (no copy, no refresh copies; 7000 '&BGA' plane 0), 3 copied (PianoDpu refused them, is not serving, or a cursor was on the panel: 0); surface maps: 1 prepared read-only, 0 failed; cursor_plane=on plane_swaps=1 plane_moves=2 plane_surface_changes=0 plane_seed_changes=0 plane_cache_mode=0 refusals=none
2026-12-14 00:06:30.100 Df kernel.development[0:b3] (NativeGopDisplay) NativeGopDisplay: frame info: mode 1 phase 0 us send 1; since boot 3 schema queries, 1 masks (0 refused), 500 swaps reported with their latch, 2 without one (not flipped or send 0: nothing sent; 0 latched while send 0), 9 packets, 0 send errors, 0 times that did not advance
"""


def ring_bytes(times_us, lines=2400, hz=120, first=0):
    entries = [{"seq": first + i, "us": t, "line_after": 100} for i, t in enumerate(times_us)]
    return P.build_ring(entries, now_us=(times_us[-1] if times_us else 0) + 1000, lines=lines, hz=hz, first=first)


class RingTests(unittest.TestCase):
    def test_round_trip_and_base64(self):
        raw = ring_bytes([1000, 9333, 17666], first=40)
        r = P.parse_ring(raw)
        self.assertEqual(r["count"], 3)
        self.assertEqual(r["first"], 40)
        self.assertEqual([e["seq"] for e in r["entries"]], [40, 41, 42])
        r2 = P.parse_ring(base64.b64encode(raw).decode() + "\n")
        self.assertEqual(r2["entries"], r["entries"])

    def test_bad_magic(self):
        raw = bytearray(ring_bytes([1, 2]))
        raw[0] ^= 0xff
        with self.assertRaises(P.RingError):
            P.parse_ring(bytes(raw))
        with self.assertRaises(P.RingError):
            P.parse_ring(b"\0" * 10)

    def test_merge_and_lost(self):
        a = P.parse_ring(ring_bytes([10, 20, 30], first=0))
        b = P.parse_ring(ring_bytes([30, 40], first=2))
        merged, lost = P.merge_rings([a, b])
        self.assertEqual([e["seq"] for e in merged], [0, 1, 2, 3])
        self.assertEqual(lost, 0)
        c = P.parse_ring(ring_bytes([90, 100], first=10))
        merged, lost = P.merge_rings([a, c])
        self.assertEqual(lost, 7)   # sequences 3..9 never read

    def test_latch_correction_removes_wakeup_delay(self):
        # Two records one period (8333 us at 120 Hz, 2400 lines) apart, but the second was sampled 600 lines later.
        lines, hz = 2400, 120
        e = [{"us": 0, "line_after": 100}, {"us": 8333 + 2083, "line_after": 700}]
        t = P.latch_times_us(e, lines, hz)
        self.assertAlmostEqual(t[1] - t[0], 8333, delta=5)


class StatsTests(unittest.TestCase):
    def test_steady_60(self):
        times = [i * 16667 for i in range(121)]
        s = P.frame_stats(times, 0, 2_000_000)
        self.assertEqual(s["latches"], 120)
        self.assertAlmostEqual(s["p50_ms"], 16.667, places=2)
        self.assertEqual(s["missed"], 0)
        self.assertEqual(s["per_second"], [60, 60])

    def test_missed_and_segments(self):
        # 60 Hz with one doubled interval, then a 1 s pause (not a miss), then 60 Hz again.
        t = [i * 16667 for i in range(10)]
        t.append(t[-1] + 33334)
        t += [t[-1] + 1_000_000 + i * 16667 for i in range(10)]
        s = P.frame_stats(t, 0, 3_000_000)
        self.assertEqual(s["missed"], 1)
        self.assertEqual(s["segments"], 2)
        self.assertAlmostEqual(s["missed_pct"], 100 / 20, places=3)   # 19 intervals + 1 missed refresh
        self.assertEqual(s["max_ms"], 33.334)

    def test_empty(self):
        s = P.frame_stats([], 0, 1_000_000)
        self.assertEqual(s["latches"], 0)
        self.assertIsNone(s["p95_ms"])
        self.assertIsNone(s["missed_pct"])

    def test_percentile(self):
        self.assertEqual(P.percentile([5, 1, 3, 2, 4], 50), 3)
        self.assertEqual(P.percentile(list(range(1, 101)), 95), 95)
        self.assertIsNone(P.percentile([], 50))

    def test_input_to_photon_and_null(self):
        latches = [100_000, 200_000, 300_000]
        lat, none = P.input_to_photon([90_000, 150_000, 299_000, 900_000], latches, limit_ms=500)
        self.assertEqual(lat, [10.0, 50.0, 1.0])
        self.assertEqual(none, 1)
        nw = P.null_wait(latches, 0, 300_000, step_us=50_000)
        self.assertEqual(nw[0], 100.0)

    def test_clock_offset(self):
        off, half = P.clock_offset([(0, 1_000_500, 1000), (5000, 1_005_400, 5600)])
        self.assertEqual(half, 300)
        self.assertEqual(off, 1_005_400 - 5300)


class TextTests(unittest.TestCase):
    def test_cp_timing(self):
        c = P.parse_cp_timing(CP)
        self.assertEqual(c["seen"], 5189)
        self.assertEqual(c["rows"]["cp-exec"]["p95"], 24724)
        self.assertIsNone(P.parse_cp_timing("none\n"))

    def test_idle_state(self):
        s = P.parse_idle_state(IDLE)
        self.assertEqual(s["hz"], 120)
        self.assertEqual(s["why"], "frame counters disagree with the target cadence")
        self.assertTrue(P.display_on(IDLE))
        self.assertFalse(P.display_on(IDLE.replace("display=on", "display=off")))

    def test_sections(self):
        s = P.sections("== a\n1\n2\n== b\nx\n== end\n")
        self.assertEqual(s, {"a": "1\n2", "b": "x", "end": ""})

    def test_word_numbers(self):
        w = P.parse_word_numbers("replay 1 recoveries 0 replay_recoveries 0 jobs_replayed 0 last_cause 0")
        self.assertEqual(w["recoveries"], 0)
        self.assertEqual(w["replay"], 1)

    def test_snapshot(self):
        for policy in ("", "m2 policy 1 writes 2 "):   # the second: a capture from before k27 0174
            t = (f"clean: {policy}latched 9000 full 10 to-boot 1 underruns 0 pending 00000000 serving 1\n"
                 "recovery: dropped 4 frames (cursor 1), underrun 0 frames stayed, settled 3 unsettled 1; gave up 0, re-armed 0; serving, re-arm tries spent 0")
            s = P.parse_dpu_snapshot(t)
            self.assertEqual(s, {"latched": 9000, "clean_underruns": 0, "dropped": 4, "cursor_dropped": 1, "underrun_frames": 0})
        self.assertEqual(P.parse_dpu_snapshot("absent"), {})

    def test_flip_trace(self):
        self.assertIsNone(P.parse_flip_trace("absent"))
        b = P.parse_flip_trace("flips=10 copied=1 flicker_suspects=0 depth 5")
        a = P.parse_flip_trace("flips=90 copied=1 flicker_suspects=2 depth 5")
        self.assertEqual(b["depth"], 5)
        self.assertEqual(P.flip_trace_suspects(b, a), {"copied": 0, "flicker_suspects": 2})

    def test_video_vt(self):
        b = P.parse_video_vt("hevc-3840x2160 hw_decode_frames 100 zero_copy_frames 100 cpu_copy_frames 0\n")
        a = P.parse_video_vt("hevc-3840x2160 hw_decode_frames 5237 zero_copy_frames 5237 cpu_copy_frames 0\n"
                             "avc-1920x1080 hw_decode_frames 7 zero_copy_frames 5 cpu_copy_frames 2\n")
        self.assertEqual(P.video_delta(b, a), {"hw_decode_frames": 5144, "zero_copy_frames": 5142, "cpu_copy_frames": 2})

    def test_ps_time(self):
        self.assertAlmostEqual(P.parse_ps_time("1:02.34"), 62.34)
        self.assertAlmostEqual(P.parse_ps_time("1:00:00.00"), 3600)
        self.assertAlmostEqual(P.parse_ps_time("2-01:00:00"), 2 * 86400 + 3600)
        ps = P.parse_snap_ps("  176     1   12:01.50    01:02:03 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer\n")
        self.assertEqual(ps["WindowServer"][0][0], 176)
        self.assertAlmostEqual(ps["WindowServer"][0][1], 721.5)

    def test_samples_cpu_and_cp(self):
        text = "\n".join([
            "cpreset ok",
            "S 1000000 5", "I " + IDLE, "P WindowServer 176 0:10.00",
            "S 2000000 6", "I " + IDLE, "P WindowServer 176 0:10.25", "C " + CP.replace("\n", "|"),
            "S 3000000 7", "I " + IDLE.replace("display=on", "display=off"), "P WindowServer 176 0:10.50",
            "C " + CP.replace("p95=24724", "p95=10000").replace("cp-exec n=256", "cp-exec n=100").replace("\n", "|"),
            "S 3100000 8", "END"])
        s = P.parse_samples(text)
        self.assertEqual(s["cpreset"], "ok")
        self.assertTrue(s["ended"])
        self.assertEqual(s["display"], [True, True, False])
        pct, pids = P.cpu_percent(s, "WindowServer")
        self.assertAlmostEqual(pct, 25.0)
        self.assertEqual(pids, [176])
        mean, worst, n = P.cp_exec_p95(s)
        self.assertEqual(n, 356)
        self.assertEqual(worst, 24724)
        self.assertAlmostEqual(mean, (24724 * 256 + 10000 * 100) / 356)

    def test_cpu_restart(self):
        text = "S 0 0\nP WindowServer 1 0:05.00\nS 1000000 0\nP WindowServer 2 0:00.10\nS 2000000 0\nP WindowServer 2 0:00.60\n"
        pct, pids = P.cpu_percent(P.parse_samples(text), "WindowServer")
        self.assertEqual(pids, [1, 2])
        self.assertAlmostEqual(pct, 25.0)

    def test_log_counts(self):
        c = P.log_counts(LOG)
        self.assertEqual(c["aerial_hw_rows"], 1)
        self.assertEqual(c["vt_start_admit"], 1)
        self.assertEqual(c["flip_mode_lines"], 2)
        self.assertEqual(c["flipped_delta"], 7000)
        self.assertEqual(c["copied_delta"], 0)
        self.assertEqual(c["frame_info_lines"], 1)
        self.assertEqual(c["vt_refused"], 0)

    def test_crashes(self):
        b = P.parse_crashes("100 /Library/Logs/DiagnosticReports/a.ips\n")
        a = P.parse_crashes("100 /Library/Logs/DiagnosticReports/a.ips\n200 /Users/u/Library/Logs/DiagnosticReports/Safari-x.ips\n")
        self.assertEqual(P.new_crashes(b, a), ["/Users/u/Library/Logs/DiagnosticReports/Safari-x.ips"])

    def test_launch(self):
        l = P.parse_launch("launch owner=System Settings t0_mach_us=5 open_ms=80.5 pid_ms=120.0 window_ms=850.2 t1_mach_us=900 pid=77 result=ok")
        self.assertEqual(l["owner"], "System Settings")
        self.assertEqual(l["window_ms"], 850.2)
        self.assertEqual(l["result"], "ok")
        self.assertIsNone(P.parse_launch("launch owner=X result=spawn-failed"))


if __name__ == "__main__":
    unittest.main()


class DpuLineTests(unittest.TestCase):
    LINE = ("2026-12-14 01:28:59.188 Df kernel.development[0:b8] (PianoDpu) PianoDpu: flips: 291 in the last 61 s (30094 in all: latch "
            "mean 4381 us max 16007 us; 5 shown again; 55 maps mean 19953 us; 55 cleans mean 2861 us; 0 back to the boot "
            "framebuffer); refused: format 0 planes 0 size 0 stride 0 align 0 memory 0 slots 0 clean 2 off 1; copies avoided 30099, "
            "CPU time saved ~1152710 ms (copies at 39000 us mean minus 21150 ms of flip work); vsync interrupts 185033 (live); state serving")
    REC = ("2026-12-14 01:30:00.000 Df kernel.development[0:b8] (PianoDpu) PianoDpu: recovery: dropped 4 frames (cursor 1), underrun 2 "
           "frames stayed, settled 3 unsettled 1; gave up 0, re-armed 0; serving, re-arm tries spent 0")

    def test_lines(self):
        flips, rec = P.dpu_lines(self.LINE + "\n" + self.REC + "\n")
        self.assertEqual(flips, [(291, 3, "serving")])
        self.assertEqual(rec, (4, 2))
        c = P.log_counts(self.LINE + "\n")
        self.assertEqual(c["dpu_summary_lines"], 1)
        self.assertIsNone(c["dpu_recovery_last"])
