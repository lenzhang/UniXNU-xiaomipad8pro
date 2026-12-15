#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""ws-direct-gate.py: the HARD WindowServer-on-Direct gate, on log lines shaped like pad1 S36p38 12-15 (render lane's
wsd-slot-125151 read: the known-positive failure snippet) and on a fake transport for the read sequence."""
import os
import runpy
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / "ws-direct-gate.py"
G = runpy.run_path(str(TOOL))
MARK = "piano-ws-direct-gate mark 0123456789ab"

# Real lines of pad1 S36p38 12:39-12:56 (WindowServer pid 169; RenderBox clients ControlCenter, dock.extra).
FAILING = """Timestamp               Ty Process[PID:TID]
2026-12-15 12:39:36.117 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] Failed to allocate MTLTexture
2026-12-15 12:39:40.435 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] Failed to allocate MTLTexture from IOSurface 0x23.
2026-12-15 12:56:25.046 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] nil linear texture from buffer: [b:1223c0000 o:0000 l:120000], w:384 h:384 bpr:3072 bpi:1179648
2026-12-15 12:39:50.331 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] MTLCommandBuffer 0x9a1, protection 0x0, label com.apple.coreanimation.command-buffer, error = SYSMEM pass build failed (2)
2026-12-15 12:56:25.033 E  WindowServer[169:8f06] [com.apple.SkyLight:default] Detected command buffer completion failure.  Error code = 0x1
2026-12-15 12:40:02.000 E  ControlCenter[10308:55e4] [com.apple.renderbox:error] unable to create texture: [96, 64, 1], 253, 3
2026-12-15 12:40:02.100 E  com.apple.dock.extra[10338:56dd] [com.apple.renderbox:error] unable to create texture: [224, 224, 1], 253, 3
2026-12-15 12:53:16.771 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] Failed to allocate 262144-byte Metal buffer
2026-12-15 12:53:16.792 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] MTLCommandBuffer 0x9b0, protection 0x0, label (null), error = PianoA830 render aperture exhausted
2026-12-15 12:55:33.385 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] MTLCommandBuffer 0x9c0, protection 0x0, label (null), error = missing render BO range
2026-12-15 12:36:58.485 E  WindowServer[169:28f] [com.apple.coreanimation:Metal] MTLCommandBuffer 0x9d0, protection 0x0, label (null), error = attribute 0 used_mask names components the format has not
2026-12-15 12:56:46.100 F  WindowServer[169:28f] [com.apple.SkyLight:default] MTLTexture creation failed
2026-12-15 12:57:01.000 F  Finder[512:9a] [com.unixnu.piano.direct:failure] Direct timeout site=present count=1
"""
DISPLAY = "2026-12-15 12:40:10.000 Df kernel[0:2f3] (PianoA830) PianoA830: R3b DISPLAY at-us=132218990 period-us=10000362 submitted=1107 shown=1083 dropped=0\n"
MARKER = f"2026-12-15 12:45:00.000 Df logger[4242:51] {MARK}\n"
# The reading tools' own lines carry every pattern text (log logs its arguments; sudo its COMMAND=): never counted.
TOOLS = ("2026-12-15 12:45:03.000 Df log[4300:60] [com.apple.log:] log run noninteractively, args: '/usr/bin/log' 'show' "
         "'--predicate' 'eventMessage CONTAINS \"nil linear texture\" OR eventMessage CONTAINS \"unable to create texture\" OR "
         f"eventMessage CONTAINS \"{MARK}\"'\n"
         "2026-12-15 12:45:03.100 Df sudo[4299:61] leo : COMMAND=/bin/sh -c 'Failed to allocate MTLTexture; SYSMEM pass build failed'\n")
CLEAN = ("2026-12-15 12:45:01.000 Df WindowServer[169:28f] [com.apple.SkyLight:default] move_cursor: reset cursor display\n"
         "2026-12-15 12:45:02.000 E  Safari[900:12] [com.apple.Metal:default] Failed to allocate something unrelated\n")
GOOD_WS = {"ips": 0, "runs": (1, 1), "up_s": 4000}


def lines(*texts):
    return "".join(texts).splitlines()


class Patterns(unittest.TestCase):
    def test_known_positive_snippet_fails_every_kind(self):
        graded = G["count"](lines(FAILING, DISPLAY, MARKER, TOOLS), MARK)
        for name, _, _, _ in G["PATTERNS"]:
            self.assertGreaterEqual(graded["counts"][name], 1, name)
        self.assertEqual(graded["counts"]["ca-metal-alloc"], 3)   # MTLTexture, from IOSurface, Metal buffer
        self.assertEqual(graded["counts"]["renderbox-texture"], 2)
        self.assertEqual((graded["display"], graded["markers"]), (1, 1))
        status, why = G["verdict"](graded, 600, 300, ws=GOOD_WS)
        self.assertEqual(status, "FAIL")
        self.assertIn("skylight-cb-completion=1 (WindowServer 1)", why)
        self.assertIn("direct-timeout=1 (Finder 1)", why)

    def test_clean_desktop_passes(self):
        graded = G["count"](lines(DISPLAY, MARKER, TOOLS, CLEAN), MARK)
        self.assertFalse(any(graded["counts"].values()), graded["counts"])
        self.assertEqual(G["verdict"](graded, 310, 300, ws=GOOD_WS)[0], "PASS")

    def test_tools_own_lines_never_count(self):
        graded = G["count"](lines(TOOLS), MARK)
        self.assertFalse(any(graded["counts"].values()))
        self.assertEqual(graded["markers"], 0)   # the marker text inside log's own argument line is not the marker

    def test_scopes(self):
        other = ("2026-12-15 12:50:00.000 E  Finder[512:9a] [com.apple.SkyLight:default] Detected command buffer completion failure.  Error code = 0x1\n"
                 "2026-12-15 12:50:01.000 E  Finder[512:9a] [com.apple.coreanimation:Metal] Failed to allocate MTLTexture from IOSurface 0x2.\n")
        graded = G["count"](lines(other), MARK)
        self.assertEqual(graded["counts"]["skylight-cb-completion"], 0)       # SkyLight's line counts from WindowServer only
        self.assertEqual(graded["counts"]["ca-metal-alloc"], 1)               # CA Metal allocation failures count anywhere
        self.assertEqual(graded["other"]["skylight-cb-completion@Finder"], 1)
        self.assertEqual(G["count"](lines(CLEAN), MARK)["counts"]["ca-metal-alloc"], 0)   # another subsystem's "Failed to allocate"

    def test_void_without_known_positives_or_window(self):
        clean = G["count"](lines(MARKER, CLEAN), MARK)
        self.assertEqual(G["verdict"](clean, 400, 300, ws=GOOD_WS)[0], "VOID")          # no R3b DISPLAY
        self.assertEqual(G["verdict"](G["count"](lines(DISPLAY), MARK), 400, 300, ws=GOOD_WS)[0], "VOID")   # no marker
        both = G["count"](lines(DISPLAY, MARKER), MARK)
        self.assertEqual(G["verdict"](both, 120, 300, ws=GOOD_WS)[0], "VOID")           # window too short
        self.assertEqual(G["verdict"](both, 400, 300, 50001, 40000, ws=GOOD_WS)[0], "VOID")   # read cut
        self.assertEqual(G["verdict"](both, 400, 300, ws={"ips": None, "runs": (1, 1), "up_s": 900})[0], "VOID")

    def test_windowserver_crash_or_restart_fails(self):
        both = G["count"](lines(DISPLAY, MARKER), MARK)
        self.assertEqual(G["verdict"](both, 400, 300, ws=dict(GOOD_WS, ips=1))[0], "FAIL")
        self.assertEqual(G["verdict"](both, 400, 300, ws=dict(GOOD_WS, runs=(1, 2)))[0], "FAIL")
        self.assertEqual(G["verdict"](both, 400, 300, ws=dict(GOOD_WS, up_s=200))[0], "FAIL")
        # A failure with no known-positive is still a FAIL (a count above zero is never "not measured").
        self.assertEqual(G["verdict"](G["count"](lines(FAILING), MARK), 400, 300, ws=GOOD_WS)[0], "FAIL")

    def test_predicate(self):
        pred = G["predicate"](MARK)
        for _, process, scope, text in G["PATTERNS"]:
            self.assertIn(f'eventMessage CONTAINS "{text}"', pred)
        self.assertIn('(process == "WindowServer" AND eventMessage CONTAINS "Detected command buffer completion failure")', pred)
        self.assertIn('subsystem == "com.apple.coreanimation" AND category == "Metal" AND eventMessage CONTAINS "Failed to allocate"', pred)
        self.assertIn('processID == 0 AND eventMessage CONTAINS "R3b DISPLAY"', pred)
        self.assertIn(f'(process == "logger" AND eventMessage CONTAINS "{MARK}")', pred)
        self.assertNotIn("'", pred)

    @unittest.skipUnless(Path("/usr/bin/log").exists(), "no unified log on this host")
    def test_predicate_parses_with_log_show(self):
        result = subprocess.run(["/usr/bin/log", "show", "--last", "2s", "--style", "compact", "--predicate", G["predicate"](MARK)],
                                capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr[-400:])

    def test_etime(self):
        self.assertEqual(G["etime_seconds"]("05:07"), 307)
        self.assertEqual(G["etime_seconds"]("01:00:00"), 3600)
        self.assertEqual(G["etime_seconds"]("2-00:00:01"), 172801)
        self.assertIsNone(G["etime_seconds"](""))


class FakeTransport:
    def __init__(self, dock_etime, log_body, ws_runs=("3", "3"), ws_pids=("169", "169"), ips="0", now=100000):
        self.calls, self.dock_etime, self.body, self.runs, self.pids, self.ips, self.now = [], dock_etime, log_body, ws_runs, ws_pids, ips, now

    def desktop(self, i):
        return (f"console=leo\nnow={self.now + i * 400}\ndock=700\ndock_etime={self.dock_etime}\nws={self.pids[i]}\n"
                f"ws_etime=02:00:00\nws_runs={self.runs[i]}\n")

    def settled(self, what, command, timeout, sudo=False):
        self.calls.append((what, command, sudo))
        if what == "desktop":
            return 0, self.desktop(0), 1, 0
        if what == "marker":
            return 0, f"now={self.now + 302}\n", 1, 0
        return 0, (self.desktop(1) + f"ws_ips={self.ips}\nlogshow_rc=0\ntotal={len(self.body.splitlines())}\n"
                   "direct-bytes: 0123456789abcdef /private/var/ngpu/addons/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal\n"
                   f"== log\n{self.body}"), 1, 0


class Flow(unittest.TestCase):
    def run_gate(self, transport):
        slept = []
        with tempfile.TemporaryDirectory() as tmp:
            status, why, _ = G["gate"](transport, 300, Path(tmp), sleep=slept.append, nonce="0123456789ab")
            self.assertTrue((Path(tmp) / "ws-direct-gate.log").is_file())
        return status, why, slept

    def test_young_desktop_waits_then_reads_as_root(self):
        transport = FakeTransport("01:40", DISPLAY + MARKER + CLEAN)
        status, why, slept = self.run_gate(transport)
        self.assertEqual(slept, [202])
        self.assertEqual(status, "PASS", why)
        what, command, sudo = transport.calls[-1]
        self.assertTrue(sudo)
        self.assertIn('--start "$(date -r 99900 ', command)            # the Dock's start: now - 100 s
        self.assertIn("-newermt", command)
        self.assertIn(G["predicate"](MARK), command)
        self.assertIn(G["DIRECT_BYTES"], command)
        with tempfile.TemporaryDirectory() as tmp:
            status, why, graded = G["gate"](FakeTransport("01:40", DISPLAY + MARKER), 300, Path(tmp), sleep=lambda s: None, nonce="0123456789ab")
            self.assertEqual(graded["direct_bytes"], ["0123456789abcdef /private/var/ngpu/addons/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"])
            self.assertEqual(G["report"](status, why, graded, Path(tmp)), 0)
            self.assertIn("direct bytes 0123456789abcdef", (Path(tmp) / "ws-direct-gate.txt").read_text())

    def test_old_desktop_window_is_bounded(self):
        transport = FakeTransport("3:00:00", DISPLAY + MARKER)
        status, why, slept = self.run_gate(transport)
        self.assertEqual((status, slept), ("PASS", []), why)
        self.assertIn('--start "$(date -r 99100 ', transport.calls[-1][1])   # 900 s back, not the desktop's 3 h

    def test_failing_desktop_and_restart(self):
        self.assertEqual(self.run_gate(FakeTransport("10:00", DISPLAY + MARKER + FAILING))[0], "FAIL")
        status, why, _ = self.run_gate(FakeTransport("10:00", DISPLAY + MARKER, ws_runs=("3", "4")))
        self.assertEqual(status, "FAIL")
        self.assertIn("runs 3 -> 4", why)
        self.assertEqual(self.run_gate(FakeTransport("10:00", DISPLAY + MARKER, ws_pids=("169", "9001")))[0], "FAIL")
        self.assertEqual(self.run_gate(FakeTransport("10:00", DISPLAY + MARKER, ips="1"))[0], "FAIL")

    def test_login_window_is_void(self):
        transport = FakeTransport("10:00", "")
        transport.desktop = lambda i: "console=root\nnow=100000\ndock=\n"
        self.assertEqual(self.run_gate(transport)[0], "VOID")


class Cli(unittest.TestCase):
    def test_count_mode_exit_codes(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad, good = Path(tmp) / "bad.log", Path(tmp) / "good.log"
            bad.write_text(FAILING + DISPLAY + MARKER)
            good.write_text(DISPLAY + MARKER + CLEAN + TOOLS)
            run = lambda f: subprocess.run(["python3", str(TOOL), "--count", str(f), MARK, "--window-s", "400"],
                                           capture_output=True, text=True, timeout=60)
            first, second = run(bad), run(good)
            self.assertEqual(first.returncode, 1, first.stdout)
            self.assertIn("WS-DIRECT-GATE FAIL", first.stdout)
            self.assertEqual(second.returncode, 0, second.stdout)
            self.assertIn("WS-DIRECT-GATE PASS", second.stdout)


if __name__ == "__main__":
    unittest.main()
