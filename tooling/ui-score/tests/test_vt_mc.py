# SPDX-License-Identifier: MIT
"""The VT Mission Control step (12-17): mc_open() reads the window list, vt_mission_control() opens with ONE ctrl+up, closes with
Escape (ctrl+up only when Escape left it open) and records per rep whether MC opened; VT_ONLY refuses an unknown step."""
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from uiscore import scenarios as S  # noqa: E402

MC_UP = "579 0 0 1600 1068 19\n579 0 0 1600 1068 14\n579 0 0 1600 1068 -2147483603\n"
MC_DOWN = "579 0 0 1600 1068 -2147483603\n579 0 0 1600 1068 -2147483624\n"


class FakeHid:
    def __init__(self, run):
        self.run, self.keys = run, []

    def key(self, name, kind=None):
        self.keys.append(name)
        self.run.on_key(name)
        return {"key": name}


class FakeM:
    def __init__(self):
        self.extra, self.notes, self.events = {}, [], []

    def event(self, ev, kind):
        self.events.append(kind)

    def note(self, text):
        self.notes.append(text)


class FakeRun:
    """open_on: the key that opens MC ('ctrl+up' or None = never opens); close_on: the key that closes it."""
    def __init__(self, open_on="ctrl+up", close_on="escape"):
        self.open_on, self.close_on, self.up = open_on, close_on, False
        self.hid = FakeHid(self)

    def on_key(self, name):
        if not self.up and name == self.open_on:
            self.up = True
        elif self.up and name in (self.close_on, "ctrl+up"):
            self.up = False

    def probe(self, cmd):
        assert cmd == "wins WindowManager", cmd
        return MC_UP if self.up else MC_DOWN


class MissionControl(unittest.TestCase):
    def setUp(self):
        p = mock.patch.object(S.time, "sleep", lambda s: None)
        p.start()
        self.addCleanup(p.stop)

    def test_mc_open_reads_layer_14_or_above(self):
        r = FakeRun()
        self.assertFalse(S.mc_open(r))
        r.up = True
        self.assertTrue(S.mc_open(r))

    def test_one_ctrl_up_per_rep_and_escape_closes(self):
        r, m = FakeRun(), FakeM()
        S.vt_mission_control(r, m, reps=2)
        self.assertEqual(m.extra["mc"], [{"opened": True, "closed": True}] * 2)
        self.assertEqual(m.extra["mc_opened"], 2)
        self.assertEqual(r.hid.keys, ["escape", "ctrl+up", "escape", "ctrl+up", "escape"])
        self.assertEqual(m.notes, [])

    def test_ctrl_up_closes_when_escape_does_not(self):
        r, m = FakeRun(close_on="none"), FakeM()
        S.vt_mission_control(r, m, reps=1)
        self.assertEqual(m.extra["mc"], [{"opened": True, "closed": True}])
        self.assertEqual(r.hid.keys, ["escape", "ctrl+up", "escape", "ctrl+up"])

    def test_not_opened_is_recorded(self):
        r, m = FakeRun(open_on=None), FakeM()
        S.vt_mission_control(r, m, reps=1)
        self.assertEqual(m.extra["mc_opened"], 0)
        self.assertEqual(len(m.notes), 1)

    def test_vt_only_refuses_unknown_step(self):
        with mock.patch.dict(os.environ, {"VT_ONLY": "finder-scroll,mission-kontrol"}):
            with self.assertRaises(SystemExit):
                S.vt_video_tour(object())


if __name__ == "__main__":
    unittest.main()
