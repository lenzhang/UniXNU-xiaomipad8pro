# SPDX-License-Identifier: MIT
import csv
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from uiscore import display_rows as rows


def latch(at_us, frame):
    return {"us": at_us, "frame_before": frame}


def series(start_us, count, gap_us=25_000, first_frame=0, frame_gap=3):
    return [latch(start_us + i * gap_us, first_frame + i * frame_gap) for i in range(count)]


class Animations(unittest.TestCase):
    def test_recorded_session7_apps_control_arms(self):
        # visible-1220/s2/<arm>/apps/ring/ring-entries.json, reduced to the two scoring fields.
        # Each capture is rebased to its first latch and otherwise unfiltered.
        cases = (("CONTROL", 690, 23, 41.4, 85, 519), ("CONTROL2", 680, 20, 43.9, 69, 504))
        for arm, latches, bursts, fps, singles, intervals in cases:
            with self.subTest(arm=arm), (HERE / "fixtures" / f"apps-s7-{arm}.csv").open() as handle:
                entries = [{key: int(value) for key, value in row.items()} for row in csv.DictReader(handle)]
                scored = rows.animation_score(entries)
                self.assertEqual(len(entries), latches)
                self.assertEqual(len(scored["bursts"]), bursts)
                self.assertEqual(round(scored["fps"], 1), fps)
                self.assertAlmostEqual(scored["one_vsync_share"], singles / intervals)

    def test_split_at_50ms_and_keep_exactly_300ms(self):
        entries = series(0, 13) + series(350_000, 12, first_frame=42)
        score = rows.animation_score(reversed(entries))
        self.assertEqual(len(score["bursts"]), 1)
        self.assertEqual(score["seconds"], 0.3)
        self.assertEqual(score["fps"], 40)
        self.assertEqual(score["gap_histogram_vsync"], {3: 12})

    def test_actions_partition_and_pool_even_when_latches_touch(self):
        opened = series(0, 13)
        closed = series(325_000, 37, gap_us=8_334, first_frame=39, frame_gap=1)
        opened_again = series(700_000, 13, first_frame=85)
        events = [{"at_us": 0, "action": "open"}, {"at_us": 325_000, "action": "escape"},
                  {"at_us": 700_000, "action": "open"}]
        scores = rows.action_scores(opened + closed + opened_again, events, 1_010_000)
        self.assertEqual([event["action"] for event in scores["events"]], ["open", "escape", "open"])
        self.assertEqual(scores["by_action"]["open"]["gap_histogram_vsync"], {3: 24})
        self.assertEqual(scores["by_action"]["open"]["fps"], 40)
        self.assertAlmostEqual(scores["by_action"]["escape"]["fps"], 120, delta=0.02)
        self.assertEqual(scores["by_action"]["escape"]["one_vsync_share"], 1)

    def test_static_or_empty_window_has_no_animation_score(self):
        for entries in ([], series(0, 24, gap_us=100_000)):
            self.assertIsNone(rows.animation_score(entries)["fps"])
            self.assertIsNone(rows.animation_score(entries)["one_vsync_share"])


class Pan(unittest.TestCase):
    def test_full_gap_histogram_wrap_long_gaps_and_window_edges(self):
        entries = [latch(0, 0xfffffffe), latch(8_333, 0xffffffff), latch(25_000, 1), latch(50_000, 4),
                   latch(83_333, 8), latch(150_000, 16), latch(450_000, 52), latch(500_000, 58)]
        score = rows.pan_score(entries, 0, 500_000)
        self.assertEqual(score["gap_histogram_vsync"], {1: 1, 2: 1, 3: 1, 4: 1, 8: 1, 36: 1})
        self.assertEqual(score["gaps_over_50ms"], 2)
        self.assertEqual(score["fps"], 14)
        self.assertEqual(score["gap_max_ms"], 300)

    def test_pointer_rate_uses_device_delta_and_allows_counter_wrap(self):
        self.assertEqual(rows.pointer_rate("status commands 52", "status commands 1152 extra 3", 10, 1200), 110)
        self.assertEqual(rows.pointer_rate("status commands 4294967200", "status commands 102", 1, 200), 198)
        self.assertIsNone(rows.pointer_rate("status commands 52", "status commands 53", 0, 119))
        self.assertIsNone(rows.pointer_rate("status commands 52", "status commands 1", 1, 119))
        self.assertIsNone(rows.pointer_rate("status unknown 52", "status commands 53", 1, 119))
        self.assertIsNone(rows.pointer_rate("status commands 52", "status commands 252", 1, 120))

    def test_maps_requires_both_unrounded_thresholds(self):
        pan = {"fps": 14.3}
        valid = rows.validate_pan(pan, 110, 100)
        self.assertTrue(valid["valid"])
        self.assertEqual(valid["fps"], pan["fps"])
        for hz, finder in [(109.99, 100), (110, 99.99), (None, 120), (120, None)]:
            with self.subTest(hz=hz, finder=finder):
                result = rows.validate_pan(pan, hz, finder)
                self.assertFalse(result["valid"])
                self.assertIsNone(result["fps"])
                self.assertEqual(result["measured_fps"], pan["fps"])
        self.assertFalse(rows.validate_pan({"fps": None}, 120, 120)["valid"])


if __name__ == "__main__":
    unittest.main()
