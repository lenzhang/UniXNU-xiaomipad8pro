# SPDX-License-Identifier: MIT
"""Exercise the display rows with only local clocks, fake input and recorded-style flip entries."""

import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import appsgrid
from uiscore import maps_pan
from uiscore.display_capture import DisplayCapture, window_entries


def ring(now, entries=(), first=0):
    return dict(now_us=now, first=first, total=first + len(entries), entries=entries, hz=120)


def latches(start, count, interval=25_000, first_frame=0, frame_gap=3):
    return [dict(us=start + i * interval, frame_before=first_frame + i * frame_gap) for i in range(count)]


class HostCapture(unittest.TestCase):
    def setUp(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        self.capture = DisplayCapture("fake", tmp, "fake-device")
        self.hid = Mock()

    def read(self, filename):
        return json.loads((self.capture.out / filename).read_text())

    def test_apps_logs_two_tablet_markers_and_distinct_animation_scores(self):
        entries = latches(1_000_000, 13) + latches(4_000_000, 37, 8_334, 360, 1)
        self.capture.ring = Mock(side_effect=[ring(500_000), ring(6_000_000, entries)])
        self.capture.asuser = Mock(return_value="1000000 17")
        self.capture.tablet_us = Mock(return_value=4_000_000)
        with patch.object(appsgrid.time, "sleep"):
            result = appsgrid.capture_animations(self.capture, self.hid, cycles=1)
        self.assertIn("/usr/bin/open -b com.apple.apps.launcher", self.capture.asuser.call_args.args[0])
        self.hid.key.assert_called_once_with("escape")
        events = [json.loads(line) for line in (self.capture.out / "events.jsonl").read_text().splitlines()]
        self.assertEqual([(event["action"], event["at_us"]) for event in events],
                         [("open", 1_000_000), ("escape", 4_000_000)])
        self.assertEqual(self.read("ring-entries.json"), entries)
        self.assertEqual(result["by_action"]["open"]["fps"], 40)
        self.assertAlmostEqual(result["by_action"]["escape"]["fps"], 120, delta=0.02)
        self.assertEqual(result["by_action"]["escape"]["one_vsync_share"], 1)
        self.assertLess(result["window_fps"], result["animation"]["fps"])

    def test_drag_counts_pointer_only_and_saves_the_exact_window(self):
        entries = latches(200_000, 145, 8_333, 0, 1)
        self.capture.clock_offset = Mock(return_value=(100, 10))
        self.capture.ring = Mock(side_effect=[ring(200_000), ring(1_600_000, entries)])
        before, after = "status keyboard 1 pointer 1 commands 52 errors 0", "status commands 172 errors 0"
        self.hid.port.send.side_effect = [before, after]

        def paced(deltas, rate):
            moves = list(deltas)
            self.assertEqual(rate, 120)
            self.assertEqual(len(moves), 120)
            self.assertTrue(all(dx or dy for dx, dy in moves))
            return dict(events_sent=120, first_sent_ns=249_900_000, last_sent_ns=1_249_900_000,
                        span_s=1, events_per_s=119, late_steps=0)

        self.hid.drag_paced.side_effect = paced
        with patch.object(maps_pan.time, "monotonic", side_effect=[0, 1]):
            pan = maps_pan.measure_drag(self.capture, self.hid, "z12", 1)
        self.assertEqual([str(call[0]) for call in self.hid.mock_calls],
                         ["button", "port.send", "drag_paced", "port.send", "button"])
        self.assertEqual([call.args[0] for call in self.hid.button.call_args_list], [True, False])
        self.assertEqual(pan["pointer_hz"], 120)
        self.assertEqual(pan["fps"], 120)
        self.assertEqual(pan["gap_histogram_vsync"], {1: 119})
        self.assertEqual(pan["status_before"], before)
        self.assertEqual(self.read("z12-pan-ring-entries.json"),
                         [entry for entry in entries if 250_000 <= entry["us"] < 1_250_000])

    def test_keyboard_rows_use_only_bursts_in_their_action_windows(self):
        markers = list(range(1_000_000, 13_000_000, 2_000_000))
        entries = latches(markers[0], 13) + latches(markers[4], 13, first_frame=960)
        self.capture.ring = Mock(side_effect=[ring(500_000), ring(13_000_000, entries)])
        self.capture.tablet_us = Mock(side_effect=markers)
        with patch.object(maps_pan.time, "sleep"):
            scores = maps_pan.keyboard_animations(self.capture, self.hid, "z6")
        self.assertEqual([call.args[0] for call in self.hid.key.call_args_list],
                         ["cmd+equal", "cmd+minus", "left", "up", "right", "down"])
        self.assertEqual({key: score["fps"] for key, score in scores.items()}, {"zoom": 40, "arrow-pan": 40})
        self.assertEqual(len(self.read("z6-keyboard.json")["events"]), 6)

    def test_overwritten_ring_is_distinguished_from_a_quiet_window(self):
        initial = ring(100, first=80)
        kept_from = ring(300, latches(200, 1), first=81)
        self.assertEqual(window_entries(initial, kept_from, 100, 300), (kept_from["entries"], False))
        self.assertEqual(window_entries(initial, kept_from, 200, 300), (kept_from["entries"], True))
        self.assertEqual(window_entries(initial, ring(300, first=80), 100, 300), ([], True))


if __name__ == "__main__":
    unittest.main()
