#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of the front-end replay's Python parts: the analyzer's counters and gate (analyze-frontend-replay.py)
and the synthetic recordings' shapes (recordings/synth_recordings.py)."""
import importlib.util
import tempfile
import unittest
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


analyzer = load("analyze_frontend_replay", HERE / "analyze-frontend-replay.py")
synth = load("synth_recordings", HERE / "recordings" / "synth_recordings.py")
scanout = load("annotate_scanout", HERE / "recordings" / "annotate_scanout.py")

LOG = """\
native-metal direct: render_cb=1 draws=287 snapshot_bytes=0 chunks=4 gpu_submissions=4 merged_passes=0 tile_transfer_bytes=629145600 kernel_submits=4
native-metal direct: render_cb=2 draws=287 snapshot_bytes=0 chunks=1 gpu_submissions=1 merged_passes=3 tile_transfer_bytes=75497472 kernel_submits=1 pass_end_last=1 pass_end_fence=0
direct-failure first reason=command_buffer_failed count=1 op=command_buffer detail=PianoA830 render WaitFence: Unknown error -#
replay-result program=Maps lines=10 unknown_lines=0 missing_refs=0 command_buffers=2 committed=2 completed=1 failed=1 not_completed=0 uncommitted=0 render_encoders=8 draws=574 fence_updates=8 sync_commits=0 swaps_shown=0 swaps_dropped=0 swaps_timed_out=0 presents=2 resources=9 resource_bytes=1 wall_ms=5
replay-failure count=1 detail=PianoA830 render WaitFence: Unknown error -536870186
replay-host renders=5 passes=5 render_jobs=5 batched_jobs=0 blits=0 compute=0 busy=0 peak_in_flight=2
native-metal direct: display_hold_lifecycle taken=7 ended=5 refused=0 failed=2 strays=0 errors=0 slow=0 hold=1,2,3,4,5,6,go
replay-exit rc=0
Timestamp Ty Process[PID:TID] native-metal direct: render_cb=1 draws=287 gpu_submissions=4 merged_passes=0 tile_transfer_bytes=629145600
Timestamp Ty Process[PID:TID] native-metal direct: display_hold_lifecycle taken=99 ended=0 refused=0 failed=99
Timestamp Ty Process[PID:TID] native-metal direct: batched_jobs=3 batched_passes=5 slot_waits=1 memory_waits=2 memory_wait_us=40 kernel_busy=0 peak_inflight_jobs=2 peak_inflight_transient_bytes=8388608 credit_peak_bytes=16777216
"""


class AnalyzerTest(unittest.TestCase):
    def test_counters(self):
        out = analyzer.analyze(LOG)
        self.assertEqual(out["command_buffers"], 2)
        self.assertEqual(out["failed"], 1)
        self.assertEqual(out["merged_passes"], 3)
        self.assertEqual(out["gpu_submissions"], 5)
        self.assertEqual(out["tile_transfer_bytes"], 629145600 + 75497472)
        self.assertEqual(out["gpu_submissions_per_cb"], {"1": 1, "4": 1})
        self.assertEqual(out["pass_end"], {"pass_end_last": 1, "pass_end_fence": 0})
        self.assertEqual(out["holds_taken"], 7)
        self.assertEqual(out["holds_failed"], 2)
        self.assertEqual(out["transient_peak_bytes"], 8388608)
        self.assertEqual(out["credit_waits"], 2)
        self.assertEqual(out["credit_peak_bytes"], 16777216)
        self.assertEqual(out["failure_details"], {"PianoA830 render WaitFence: Unknown error -536870186": 1})
        self.assertEqual(len(out["direct_failure_lines"]), 1)

    def test_maps_pair_excludes_stats_tail(self):
        # First two encoders of vectorkit-fence-every-encoder, then the replay host's own clear.
        log = """\
native-metal direct: render_cb=20 draws=260 gpu_submissions=1 merged_passes=1 pass_end_last=1
replay-result program=Maps command_buffers=1 render_encoders=2 failed=0 not_completed=0 unknown_lines=0 missing_refs=0
replay-host renders=1
native-metal direct: render_cb=26 draws=0 gpu_submissions=1 merged_passes=0 pass_end_last=1
replay-tail status=4 render_cb=26
"""
        out = analyzer.analyze(log)
        self.assertEqual(analyzer.check(out, ["render_encoders==2", "merged_passes==1", "gpu_submissions==1",
                                              "pass_end_last==1", "host_render_passes==1"]), [])
        self.assertEqual(out["gpu_submissions_per_cb"], {"1": 1})

    def test_gate(self):
        out = analyzer.analyze(LOG)
        problems = analyzer.check(out, ["merged_passes>0", "gpu_submissions<=4", "pass_end_fence==0", "nope>1"])
        self.assertIn("failed=1", problems)
        self.assertTrue(any("gpu_submissions<=4" in p for p in problems))
        self.assertTrue(any("nope is n/a" in p for p in problems))
        self.assertFalse(any("merged_passes" in p for p in problems))
        self.assertFalse(any("pass_end_fence" in p for p in problems))

    def test_counter_missing_on_tree(self):
        out = analyzer.analyze(LOG.replace(" pass_end_last=1 pass_end_fence=0", ""))
        self.assertEqual(out["pass_end"], "n/a")
        self.assertTrue(any("pass_end_fence is n/a" in p for p in analyzer.check(out, ["pass_end_fence==0"])))

    def test_void_run(self):
        out = analyzer.analyze("native-metal direct: render_cb=1 merged_passes=0\n")
        problems = analyzer.check(out, [])
        self.assertTrue(any("no replay-result" in p for p in problems))
        out = analyzer.analyze(LOG.replace("unknown_lines=0", "unknown_lines=3").replace("failed=1", "failed=0"))
        self.assertTrue(any("unknown_lines=3" in p for p in analyzer.check(out, [])))


def ops(text):
    lines = [line.split() for line in text.splitlines() if line and not line.startswith("#")]
    count = Counter()
    for t in lines:
        count[t[1] if t[0].startswith("e") and t[0][1:].isdigit() else t[0]] += 1
    return lines, count


class SyntheticTest(unittest.TestCase):
    def test_vectorkit(self):
        lines, count = ops(synth.vectorkit(frames=3))
        self.assertEqual(lines[0][:3], ["pfr", "1", "program=Maps"])
        self.assertEqual(lines[-1][0], "eof")
        self.assertEqual(count["cb"], 3)
        self.assertEqual(count["render"], 12)
        self.assertEqual(count["ufence"], 12)               # a fence update in every encoder
        self.assertEqual(count["drawi"] + count["draw"], 3 * 287)
        self.assertEqual(count["drawi"], 3 * 269)
        self.assertEqual(count["commit"], 3)

    def test_ws_loginwindow(self):
        lines, count = ops(synth.ws_loginwindow(frames=16))
        self.assertEqual(lines[0][:3], ["pfr", "1", "program=WindowServer"])
        self.assertEqual(count["cb"], 1 + 3 * 16)          # the wallpaper upload, then three buffers a frame
        sync = [t for t in lines if t[0] == "commit" and t[2] == "1"]
        self.assertEqual(len(sync), 16)                     # one display hold + swap per frame
        targets = {t[5].split("=")[1].split(",")[0] for t in lines if t[0] == "render" and t[3] == "3200"}
        self.assertEqual(len(targets), 8)                   # 8 swap surfaces
        stamps = [int(t[3]) for t in lines if t[0] == "commit"]
        self.assertEqual(stamps, sorted(stamps))

    def test_written(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(synth.main(["synth", d]), 0)
            self.assertEqual(sorted(p.name for p in Path(d).iterdir()),
                             ["vectorkit-fence-every-encoder.pfr", "vectorkit-pair.pfr", "ws-loginwindow.pfr"])


def recording(*frames):
    """A desktop of three surfaces (1 to 3) and a private texture (9): each frame a list of the textures its buffer renders into."""
    rows = ["pfr 1 program=WindowServer source=record", "queue 100"]
    rows += [f"tex {i} 2 80 64 64 1 1 1 1 4 0 {int(i != 9)}" for i in (1, 2, 3, 9)]
    for at, targets in enumerate(frames, 200):
        rows.append(f"cb {at} 100")
        for n, target in enumerate(targets):
            rows += [f"render {at}{n} {at} 64 64 c0={target},1,1", f"e{at}{n} end"]
        rows.append(f"commit {at} 1 {at}")
    return "\n".join(rows + [f"eof {len(rows) + 1}"]) + "\n"


class ScanoutTest(unittest.TestCase):
    def swaps(self, *frames):
        text, _ = scanout.annotate(recording(*frames))
        self.assertIn(" swaps=inferred", text.splitlines()[0])
        self.assertEqual(text.splitlines()[-1], f"eof {len(text.splitlines())}")
        return [line.split()[1:] for line in text.splitlines() if line.startswith("swap ")]

    def test_one_swap_a_frame(self):
        self.assertEqual(self.swaps([9, 1], [2], [1], [2]), [["200", "1"], ["201", "2"], ["202", "1"], ["203", "2"]])

    def test_several_flushes_are_one_frame(self):
        self.assertEqual(self.swaps([1], [1], [1], [2], [2], [1], [2]), [["202", "1"], ["204", "2"], ["205", "1"], ["206", "2"]])

    def test_a_surface_written_once_is_not_swapped(self):
        self.assertEqual(self.swaps([1], [2], [3], [1], [2]), [["200", "1"], ["201", "2"], ["203", "1"], ["204", "2"]])

    def test_doubt_is_refused(self):
        for frame in ([1, 2], [9]):
            with self.assertRaises(scanout.Ambiguous):
                scanout.annotate(recording([1], frame, [1]))

    def test_named_swaps_stay(self):
        text = synth.ws_loginwindow(frames=3)
        self.assertEqual(scanout.annotate(text)[0], text)
        self.assertEqual(sum(line.startswith("swap ") for line in text.splitlines()), 3)

    def test_hold_counts_need_swaps(self):
        log = LOG.replace("sync_commits=0", "sync_commits=2").replace("swaps_timed_out=0", "swaps_timed_out=0 swaps_named={}")
        self.assertEqual(analyzer.analyze(log.format(2))["holds_taken"], 7)
        out = analyzer.analyze(log.format(0))
        self.assertTrue(str(out["holds_taken"]).startswith("n/a") and str(out["holds_unshown"]).startswith("n/a"))
        self.assertEqual(out["holds_failed"], 2)


if __name__ == "__main__":
    unittest.main()
