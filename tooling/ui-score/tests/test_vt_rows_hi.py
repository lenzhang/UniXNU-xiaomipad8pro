# SPDX-License-Identifier: MIT
"""VT rows h/i helpers (12-17): settle() waits out WindowServer's post-drag replay and records the lag; osk_panel() turns Assistive
Control's Cocoa PanelFrame into a top-left frame; dock_icon_guesses() puts pad1's Safari at the verified x 308."""
import os
import sys
import unittest
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from uiscore import scenarios as S  # noqa: E402


class FakePad:
    def __init__(self, outs):
        self.outs = list(outs)

    def run(self, cmd):
        return SimpleNamespace(stdout=self.outs.pop(0) if self.outs else "", returncode=0)

    def asuser(self, cmd):
        return SimpleNamespace(stdout=self.outs.pop(0) if self.outs else "", returncode=0)


class FakeM:
    def __init__(self):
        self.extra = {}


def fake_run(outs):
    return SimpleNamespace(pad=FakePad(outs), log=lambda *a: None)


class Clock:
    """time.time advancing 1 s per sleep(1)."""
    def __init__(self):
        self.t = 1000.0

    def time(self):
        return self.t

    def sleep(self, s):
        self.t += s


class TestSettle(unittest.TestCase):
    def run_settle(self, cpu, **kw):
        c = Clock()
        run, m = fake_run(cpu), FakeM()
        with mock.patch.object(S.time, "time", c.time), mock.patch.object(S.time, "sleep", c.sleep):
            rec = S.settle(run, m, "x", **kw)
        return rec, m

    def test_busy_tail_then_quiet(self):
        # WindowServer at 1.4 cores for 3 s, then 0.2: lag 3 s, settled after 2 quiet seconds
        cpu = ["00:10.00", "00:11.40", "00:12.80", "00:14.20", "00:14.40", "00:14.60", "00:14.80"]
        rec, m = self.run_settle(cpu)
        self.assertEqual(rec["lag_s"], 3.0)
        self.assertFalse(rec["timed_out"])
        self.assertEqual(rec["ws_cores"], [1.4, 1.4, 1.4, 0.2, 0.2])
        self.assertIs(m.extra["settle"]["x"], rec)

    def test_timeout_is_recorded(self):
        cpu = ["1:00.00"] + [f"1:{i:02d}.00" for i in range(1, 20)]
        rec, _ = self.run_settle(cpu, max_s=5.0)
        self.assertTrue(rec["timed_out"])

    def test_ps_time_formats(self):
        self.assertEqual(S.ws_cpu_s(fake_run(["1-02:03:04.50"])), ((1 * 24 + 2) * 60 + 3) * 60 + 4.5)
        self.assertIsNone(S.ws_cpu_s(fake_run([""])))


class TestDragTo(unittest.TestCase):
    def test_reaches_target_with_button_held(self):
        pos, sent = [100.0, 100.0], []

        def drag_step(dx, dy, kind="drag"):
            sent.append((dx, dy))
            pos[0] += 2 * dx   # pointer acceleration 2x: the loop learns the gain
            pos[1] += 2 * dy
        run = SimpleNamespace(mouse=lambda: tuple(pos), hid=SimpleNamespace(drag_step=drag_step))
        with mock.patch.object(S.pace, "wait", lambda s: None), mock.patch.object(S.time, "sleep", lambda s: None):
            self.assertTrue(S.drag_to(run, 337, -53))
        self.assertLessEqual(abs(pos[0] - 337), 6)
        self.assertLessEqual(abs(pos[1] + 53), 6)
        self.assertLessEqual(max(max(abs(a), abs(b)) for a, b in sent), 10)

    def test_split_sums(self):
        for v, n in ((137, 13), (-200, 20), (7, 1), (-3, 5), (0, 4)):
            parts = S._split(v, n)
            self.assertEqual(sum(parts), v)
            self.assertLessEqual(max(parts) - min(parts), 1)


class TestOskAndDock(unittest.TestCase):
    def test_panel_frame_to_top_left(self):
        run = fake_run(['"{{679, 405}, {507, 278}}"'])
        self.assertEqual(S.osk_panel(run, 1068), (0, 679, 385, 507, 278))
        self.assertIsNone(S.osk_panel(fake_run([""]), 1068))

    def test_dock_guess_pad1_safari(self):
        g = S.dock_icon_guesses(1600, 1068, 2, 19, 2)
        self.assertEqual(g[0], (308, 1034))
        self.assertEqual([x for x, _ in g[1:]], [239, 377])


if __name__ == "__main__":
    unittest.main()
