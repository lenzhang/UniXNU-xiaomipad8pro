# SPDX-License-Identifier: MIT
"""compute() + score.build() on a synthetic scenario (no pad): the whole metric path runs and the verdicts follow."""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from uiscore import parsers as P  # noqa: E402
from uiscore import runner as R  # noqa: E402
from uiscore import score as SC  # noqa: E402
from test_parsers import CP, IDLE, LOG  # noqa: E402

SNAP = """== clock
1000 5
== date
2026-12-14 01:00:00
== idle_state
{idle}
== cp_timing
{cp}
== gpu_recovery
replay 1 recoveries {rec} replay_recoveries 0
== dpu_snapshot
clean: m2 policy 1 writes 2 latched 9000 full 10 to-boot 1 underruns {und} pending 00000000 serving 1
== flip_trace
absent
== video_vt
hevc-3840x2160 hw_decode_frames {hw} zero_copy_frames {hw} cpu_copy_frames 0
== audio

== ps
  176     1   12:01.50    01:02:03 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
== end
"""


def snap(**k):
    d = dict(idle=IDLE, cp=CP, rec=0, und=0, hw=100)
    d.update(k)
    return SNAP.format(**d)


def scenario(sid, period_us=16667, n=600, phase="drag", with_probes=True):
    off = 1_000_000_000
    start, end = 0.0, 12_000_000.0
    lat = [1_000_000 + i * period_us for i in range(n)]
    ring = P.parse_ring(P.build_ring([{"seq": i, "us": int(t + off), "line_after": 100} for i, t in enumerate(lat)],
                                     now_us=int(off + end), hz=120))
    events = [(1_000_000 + period_us * 10 * k + 3000, "probe-drag") for k in range(20)] if with_probes else []
    meta = {"sid": sid, "title": sid, "t_start_host_us": start, "t_end_host_us": end, "clock_offset": off, "clock_half_rtt_us": 900,
            "events": events, "phases": {phase: [500_000, 11_000_000]}, "launches": [
                {"owner": "Safari", "label": "cold", "window_ms": 2500.0, "result": "ok"},
                {"owner": "Safari", "label": "warm", "window_ms": 1400.0, "result": "ok"}],
            "notes": [], "extra": {}, "error": None, "procs": [], "period_ms": 1000 / 60}
    samples = "\n".join(["cpreset ok", f"S {off} 0", "I " + IDLE, "P WindowServer 176 0:10.00",
                         f"S {off + 2_000_000} 0", "I " + IDLE, "P WindowServer 176 0:10.40", "C " + CP.replace("\n", "|"), "END"])
    return R.compute(meta, snap(), snap(und=2, hw=300), samples, [ring], LOG, "", "")


class ScoreTests(unittest.TestCase):
    def test_compute_and_build(self):
        res = {"S3": scenario("S3")}
        r = res["S3"]
        self.assertTrue(r["display_ok"])
        self.assertEqual(r["frames"]["latches"], 600)
        self.assertAlmostEqual(r["phases"]["drag"]["p50_ms"], 16.667, places=2)
        self.assertEqual(r["dpu"]["clean_underruns"], 2)
        self.assertAlmostEqual(r["cpu"]["WindowServer"]["pct"], 20.0)
        self.assertEqual(r["i2p"]["probe-drag"]["answered"], 20)
        self.assertLess(r["i2p"]["probe-drag"]["p95_ms"], 17)
        rows = SC.build(res, {"copied_delta": 0})
        by = {(x["scenario"], x["metric"]): x for x in rows}
        self.assertEqual(by[("S3-S5", "presented frame p95 (ms)")]["verdict"], "PASS")
        self.assertEqual(by[("run", "DPU underruns")]["verdict"], "FAIL")
        self.assertEqual(by[("run", "copy-path frames")]["verdict"], "PASS")
        self.assertEqual(by[("S3", "GPU cp-exec p95 (ms)")]["verdict"], "FAIL")   # 24.7 ms > 12
        self.assertEqual(by[("S3", "launch Safari warm (s)")]["verdict"], "FAIL")
        self.assertEqual(by[("S3", "launch Safari cold (s)")]["verdict"], "PASS")
        self.assertEqual(by[("run", "flicker suspects")]["kind"], "n/a")
        md = SC.markdown(rows, "# t")
        self.assertIn("| S3-S5 | presented frame p95 (ms) |", md)

    def test_display_off_voids(self):
        r = scenario("S4", phase="safari-scroll")
        r["display_ok"] = False
        rows = SC.build({"S4": r})
        by = {(x["scenario"], x["metric"]): x for x in rows}
        self.assertTrue(by[("S3-S5", "presented frame p95 (ms)")]["verdict"].startswith("VOID"))

    def test_no_latches_void(self):
        r = scenario("S5", n=0, phase="mission-control", with_probes=False)
        rows = SC.build({"S5": r})
        by = {(x["scenario"], x["metric"]): x for x in rows}
        self.assertTrue(by[("S3-S5", "presented frame p50 (ms)")]["verdict"].startswith("VOID"))

    def test_slow_frames_fail(self):
        r = scenario("S3", period_us=33333, n=300)
        rows = SC.build({"S3": r})
        by = {(x["scenario"], x["metric"]): x for x in rows}
        self.assertEqual(by[("S3-S5", "presented frame p50 (ms)")]["verdict"], "FAIL")
        self.assertEqual(by[("S3-S5", "missed frames (%)")]["verdict"], "FAIL")


if __name__ == "__main__":
    unittest.main()


class WakeMarkTests(unittest.TestCase):
    def test_marks(self):
        from uiscore.scenarios import wake_marks
        t = ("2026-12-14 02:04:39.806 Df kernel.development[0:7e] PMRD: requestUserActive from IOPMrootDomain for WakeTypeAlarm\n"
             "2026-12-14 02:04:39.856 Df kernel.development[0:b5] (NativeGopDisplay) NativeGopDisplay: display on\n"
             "2026-12-14 02:04:39.937 Df kernel.development[0:f9] (PianoBacklight) PianoBacklight: display power: system 1, WindowServer 1: on\n")
        m = wake_marks(t, "+0800")
        self.assertAlmostEqual(m["display_on_ms"], 50.0)
        self.assertAlmostEqual(m["backlight_on_ms"], 131.0)
        self.assertEqual(m["wake_epoch_us"], 1797185079806000.0)
