# SPDX-License-Identifier: MIT
"""S3B (window drag over a busy GPU window): the uigpuload log parser, its score rows and their VOID rule, the scenario's wiring,
and pad/uigpuload.m built and run offscreen on this Mac (skipped without a Metal device)."""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
from uiscore import parsers as P  # noqa: E402
from uiscore import score as SC  # noqa: E402
from uiscore import runner as RN  # noqa: E402
from test_score import scenario  # noqa: E402

LOAD_LOG = """gpuload calibrate t=0.5 iters=9 gpu_ms_p50=2.700
gpuload calibrate t=1.0 iters=11 gpu_ms_p50=4.900
gpuload t=1.0 frames=118 fps=118.0 gpu_ms_p50=4.900 gpu_ms_p95=6.100 iters=11
gpuload t=2.0 frames=236 fps=118.0 gpu_ms_p50=6.020 gpu_ms_p95=7.300 iters=11
gpuload done frames=5310 seconds=45.01 fps=118.0 gpu_ms_p50=6.020 gpu_ms_p95=7.410 passes=2 iters=11 size=5440x3630 result=ok
"""


def busy(load_text=LOAD_LOG, period_us=16667, n=600):
    r = scenario("S3B", period_us=period_us, n=n)
    r["extra"]["load"] = P.parse_gpuload(load_text)
    return r


class GpuloadParser(unittest.TestCase):
    def test_parse(self):
        g = P.parse_gpuload(LOAD_LOG)
        self.assertEqual(g["result"], "ok")
        self.assertEqual(g["iters"], 11)
        self.assertEqual(len(g["calibrate"]), 2)
        self.assertEqual(g["calibrate"][1]["iters"], 11)
        self.assertEqual(len(g["seconds"]), 2)
        self.assertAlmostEqual(g["seconds"][1]["t"], 2.0)
        self.assertEqual(g["done"]["frames"], 5310)
        self.assertEqual(g["done"]["size"], "5440x3630")

    def test_absent_and_failed(self):
        self.assertEqual(P.parse_gpuload("")["result"], "absent")
        self.assertEqual(P.parse_gpuload("junk\ngpuload t=1.0 frames=3 fps=3.0 gpu_ms_p50=1 gpu_ms_p95=1 iters=4\n")["iters"], 4)
        g = P.parse_gpuload("gpuload done frames=0 seconds=0 fps=0 gpu_ms_p50=-1 gpu_ms_p95=-1 passes=2 iters=4 size=0x0 "
                            "result=no-library\n")
        self.assertEqual(g["result"], "no-library")


class GpuloadSummary(unittest.TestCase):
    def test_rebuilt_from_rows_when_killed(self):
        rows = "\n".join(l for l in LOAD_LOG.splitlines() if not l.startswith("gpuload done"))
        g = P.parse_gpuload(rows)
        self.assertEqual(g["result"], "absent")
        s = P.gpuload_summary(g)
        self.assertEqual(s["result"], "ok")
        self.assertEqual(s["frames"], 236)   # only rows from t >= 2 s (after calibration)
        self.assertEqual(s["iters"], 11)
        self.assertIn("per-second rows", s["source"])
        self.assertIsNone(P.gpuload_summary(P.parse_gpuload("")))
        self.assertEqual(P.gpuload_summary(P.parse_gpuload(LOAD_LOG))["source"], "summary")

    def test_killed_load_scores(self):
        rows = "\n".join(l for l in LOAD_LOG.splitlines() if not l.startswith("gpuload done"))
        by = {(x["scenario"], x["metric"]): x for x in SC.build({"S3B": busy(rows)})}
        self.assertFalse(by[("S3B", "presented frame p95 (ms), drag over GPU load")]["verdict"].startswith("VOID"))


class BusyDragRows(unittest.TestCase):
    def rows(self, res):
        return {(x["scenario"], x["metric"]): x for x in SC.build(res)}

    def test_rows_with_load(self):
        by = self.rows({"S3": scenario("S3"), "S3B": busy(period_us=33333, n=300)})
        self.assertEqual(by[("S3B", "presented frame p50 (ms), drag over GPU load")]["verdict"], "FAIL")   # 33.3 ms
        self.assertEqual(by[("S3B", "missed frames (%), drag over GPU load")]["verdict"], "FAIL")
        info = by[("S3B", "load fps / GPU ms p50 / p95 / iters / latches/s load only")]
        self.assertTrue(info["value"].startswith("118.0 / 6.0 / 7.4 / 11 /"))
        self.assertAlmostEqual(by[("S3B", "drag p95 over load minus S3 p95 (ms)")]["value"], 16.7, places=1)
        self.assertIn(("S3B", "input-to-photon p95 (ms) [probe-drag]"), by)
        # S3B never enters the pooled desktop rows: they are S3's alone here
        alone = self.rows({"S3": scenario("S3")})
        for p in (50, 95, 99):
            key = ("S3-S5", f"presented frame p{p} (ms)")
            self.assertEqual(by[key]["value"], alone[key]["value"])

    def test_void_without_load(self):
        for text in ("", "gpuload done frames=0 seconds=0 fps=0 gpu_ms_p50=-1 gpu_ms_p95=-1 passes=2 iters=4 size=0x0 result=no-device\n"):
            by = self.rows({"S3B": busy(text)})
            v = by[("S3B", "presented frame p95 (ms), drag over GPU load")]["verdict"]
            self.assertTrue(v.startswith("VOID(no GPU load"), v)
            self.assertNotIn(("S3B", "drag p95 over load minus S3 p95 (ms)"), by)

    def test_void_display_off(self):
        r = busy()
        r["display_ok"] = False
        by = self.rows({"S3B": r})
        self.assertEqual(by[("S3B", "missed frames (%), drag over GPU load")]["verdict"], "VOID(display not lit)")


class Wiring(unittest.TestCase):
    def test_scenario_registered(self):
        src = (HERE.parent / "ui-score.py").read_text()
        self.assertIn('ORDER = ["S1", "S3", "S3B", "S4",', src)
        self.assertIn('"S3B": lambda: S.s3b_busy_drag(run, seconds=a.drag_seconds, iters=a.gpuload_iters, target_ms=a.gpuload_ms)', src)
        self.assertIn('"S3": lambda: S.s3_window_drag(run, seconds=a.drag_seconds)', src)
        self.assertIn('pad.push(str(build_gpuload()), f"{PAD_DIR}/{S.GPULOAD}", mode="755")', src)
        from uiscore import scenarios as S
        import inspect
        s3 = inspect.getsource(S.s3_window_drag)
        self.assertIn('run.measure("S3", procs=["Finder"], title="window drag (Finder, circles)")', s3)
        self.assertIn("finder_drag(run, m, seconds)", s3)
        fd = inspect.getsource(S.finder_drag)
        self.assertLess(fd.index('m.extra["drag_pad"] = ['), fd.index('with m.phase("drag")'))
        self.assertLess(fd.index('with m.phase("drag")'), fd.index('m.extra["drag_pad"].append('))
        s3b = inspect.getsource(S.s3b_busy_drag)
        self.assertLess(s3b.index("waitwin"), s3b.index("finder_drag(run, m, seconds)"))   # the load is up before Finder opens over it
        self.assertLess(s3b.index("finder_drag(run, m, seconds)"), s3b.rindex("run.quit_app(GPULOAD)"))


@unittest.skipUnless(sys.platform == "darwin", "macOS host only")
class GpuloadBinary(unittest.TestCase):
    def test_build_and_selftest(self):
        with tempfile.TemporaryDirectory(prefix="uigpuload-") as d:
            out = Path(d) / "uigpuload"
            subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-O2", "-Wall", "-Wextra", "-Werror", "-arch", "arm64",
                            "-mmacosx-version-min=14.0", "-fobjc-arc", str(HERE.parent / "pad/uigpuload.m"), "-framework", "AppKit",
                            "-framework", "Metal", "-framework", "QuartzCore", "-framework", "Foundation", "-o", str(out)],
                           check=True, capture_output=True, timeout=180)
            bad = subprocess.run([str(out), "run", "5", os.devnull, "2", "0", "0.1"], capture_output=True, text=True, timeout=30)
            self.assertEqual(bad.returncode, 1)   # fraction below 0.2 is refused before any window
            r = subprocess.run([str(out), "selftest", "2", "8"], capture_output=True, text=True, timeout=120)
            g = P.parse_gpuload(r.stdout)
            if g["result"] == "no-device":
                self.skipTest("no Metal device")
            self.assertEqual(g["result"], "ok", r.stdout + r.stderr)
            self.assertEqual(g["done"]["frames"], 30)
            self.assertGreater(g["done"]["gpu_ms_p50"], 0)


class InputStarvation(unittest.TestCase):
    """The injected drag is the known-positive of every drag number: each HID report waits for the pad's ack, and 12-15 pad1 arms ran
    at 18-25 drag events/s (ack 35-55 ms) while every other run sent ~88/s; such a run measures the input, not the desktop."""

    def test_input_rates(self):
        ev = [(1_000_000 + 12_000 * k, "drag") for k in range(100)] + [(5_000_000, "probe-drag")]
        d = RN.input_rates(ev)["drag"]
        self.assertEqual(d["n"], 100)
        self.assertAlmostEqual(d["per_s"], 84.2, places=1)
        self.assertAlmostEqual(d["step_p50_ms"], 12.0, places=1)
        self.assertNotIn("probe-drag", RN.input_rates(ev))
        self.assertEqual(RN.input_rates([(0, "drag"), (10, "drag")]), {})   # too few to judge

    def test_compute_records_input(self):
        self.assertEqual(scenario("S3")["input"], {})   # the fixture injects probes only: recorded, nothing to judge

    def starved(self, per_step_us):
        r = scenario("S3")
        r["input"] = RN.input_rates([(1_000_000 + per_step_us * k, "drag") for k in range(200)])
        return r

    def test_starved_s3_voids_the_pooled_rows(self):
        by = {(x["scenario"], x["metric"]): x for x in SC.build({"S3": self.starved(45_000)})}
        v = by[("S3-S5", "presented frame p95 (ms)")]["verdict"]
        self.assertTrue(v.startswith("VOID(input-starved: 22.3 drag events/s"), v)
        self.assertEqual(by[("S3", "injected drag events/s (ack step p50 ms)")]["value"], "22.3 (45.0)")

    def test_full_rate_s3_is_judged(self):
        by = {(x["scenario"], x["metric"]): x for x in SC.build({"S3": self.starved(12_000)})}
        self.assertEqual(by[("S3-S5", "presented frame p95 (ms)")]["verdict"], "PASS")

    def test_starved_s3b_voids(self):
        r = busy()
        r["input"] = RN.input_rates([(1_000_000 + 50_000 * k, "drag") for k in range(100)])
        by = {(x["scenario"], x["metric"]): x for x in SC.build({"S3B": r})}
        v = by[("S3B", "presented frame p95 (ms), drag over GPU load")]["verdict"]
        self.assertTrue(v.startswith("VOID(input-starved"), v)
        self.assertEqual(SC.input_starved({"input": {}}), None)


if __name__ == "__main__":
    unittest.main()
