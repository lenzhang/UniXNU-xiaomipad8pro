#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""page-scroll.sh on the host: made-up traces with known answers, and stand-ins for every command that would touch the tablet."""
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "page-scroll.sh"
WS, WEB, VSYNC = 400, 500, 11111   # process numbers; one refresh at 90 Hz in us

STAND_IN = r'''#!/bin/bash
name=${0##*/}; echo "$name $*" >> "$FAKE/calls"
case "$name" in
  id) [ "${1:-}" = -u ] && [ $# = 1 ] && echo "${FAKE_UID:-0}" || echo 501 ;;
  stat) echo somebody ;;
  launchctl) shift 2; exec "$@" ;;
  sudo) shift 2; exec "$@" ;;
  getconf) echo "$FAKE/spool/" ;;
  defaults) echo made.up.touch ;;
  pgrep) case "$2" in WindowServer) echo 400 ;; "System Settings") [ -e "$FAKE/settings" ] && echo 9 ;; *) echo 10 ;; esac ;;
  sleep) exec /bin/sleep 0.02 ;;
  ps) cat "$FAKE/ps" ;;
  sysctl)
    case "$*" in
      *touch_inject=*) ;;
      *touch_inject) [ -e "$FAKE/muted" ] && last="refused 1: touch is muted" || last="played 3: 410 frames"
                     echo "touch=1 inject=1 played=3 refused=0 last=\"$last\"" ;;
      "-b machdep.piano_trace_gpu") cat "$FAKE/gpu" ;;
      "-b machdep.piano_trace_display") cat "$FAKE/display" ;;
      *piano_gpu_state) echo "skin_dC=355 cap_mhz=1100 bind=none" ;;
      *idle_state) echo "selected_hz=90" ;;
      *piano_gpu_frames) echo "now_us=1" ;;
    esac ;;
esac
'''


def ring(entries, capacity):
    """What the kernel hands out: the header, then the ring itself (the oldest entry is at next % capacity once it is full)."""
    body = [(0, 0, 0, 0, 0)] * capacity
    for number, entry in enumerate(entries):
        body[number % capacity] = entry
    ticks = lambda us: int(us * 19.2)   # a 19.2 MHz counter: numer / denom = 625 / 12 ns
    head = struct.pack("<8I2Q", 827479109, 1, 24, capacity, 0, 625, 12, 0, len(entries), 0)
    return head + b"".join(struct.pack("<Q4I", ticks(t), *rest) for t, *rest in body)


def scene(slow_busy, slow=True):
    """100 pictures in time (1 job of 5 ms each), then 20 that take 5 refreshes with 6 jobs, the GPU busy for slow_busy of that time."""
    gpu, display, now, fence, hold = [(0, 3, 1100, 0, 0)], [], 1000, 0, 0
    intervals = [1] * 100 + ([5] * 20 if slow else [])
    display.append((now, 21, 0, 3, int(VSYNC * 19.2)))
    for refreshes in intervals:
        gap, jobs = refreshes * VSYNC, 1 if refreshes == 1 else 6
        each = 5000 if jobs == 1 else gap * slow_busy / jobs
        hold += 1
        display.append((now + 100, 16, 0, hold, 0))
        for job in range(jobs):
            fence += 1
            start = now + 10 + job * (gap - 20) / jobs
            gpu += [(start, 1, fence, WS, 0), (start + each - 20, 2, fence, 0, 0)]
        display.append((now + gap * 0.8, 27, hold, 0, 0))
        now += gap
        display.append((now, 21, 0, 3, int(VSYNC * 19.2)))
    return gpu, display, now


def samples(end, slow_from, slow_cpu):
    """now, then the CPU seconds of WindowServer, WebKit.GPU, the pages and the touch page: 30 % while fluent, slow_cpu after."""
    used = lambda t: (0.3 * min(t, slow_from) + slow_cpu * max(t - slow_from, 0)) / 1000000
    lines = [f"{t} {used(t):.3f} 0 0 0" for t in range(0, int(end), 250000)]
    return "\n".join(lines) + "\n"


class Verdicts(unittest.TestCase):
    """The reader alone, cut out of the script."""

    def read(self, gpu, display, cpu, gpu_capacity=4096):
        text = SCRIPT.read_text()
        program = text.split("<<'AWK'\n", 1)[1].split("\nAWK\n", 1)[0]
        with tempfile.TemporaryDirectory() as folder:
            at = Path(folder)
            (at / "r.awk").write_text(program)
            (at / "g").write_bytes(ring(gpu, gpu_capacity))
            (at / "d").write_bytes(ring(display, 4096))
            (at / "s").write_text(cpu)
            done = subprocess.run(["awk", "-v", f"display={at}/d", "-v", f"gpu={at}/g", "-v", f"samples={at}/s", "-v", f"ws={WS}",
                                   "-f", at / "r.awk"], capture_output=True, text=True)
        self.assertEqual(done.stderr, "")
        return done.stdout

    def row(self, text, name):
        return next(line for line in text.splitlines() if line.strip().startswith(name)).split(name)[1].split()

    def test_gpu(self):
        gpu, display, end = scene(0.95)
        text = self.read(gpu, display, samples(end, 101 * VSYNC, 0.4))
        self.assertIn("VERDICT GPU", text)
        self.assertIn("90 Hz, 121 pictures", text)
        fluent, slow = self.row(text, "in time"), self.row(text, "3-16 (slow)")
        self.assertEqual(fluent[:4], ["100", "11.1", "1.0", "0.0"])
        self.assertEqual(slow[:4], ["20", "55.6", "6.0", "0.0"])
        self.assertEqual(fluent[4:7], ["5.0", "45%", "1100"])
        self.assertAlmostEqual(float(slow[7]), 55.6 * 0.8 - 0.1, delta=0.2)

    def test_cpu(self):
        gpu, display, end = scene(0.3)
        text = self.read(gpu, display, samples(end, 101 * VSYNC, 0.95))
        self.assertIn("VERDICT CPU", text)
        self.assertRegex(text, r"CPU, slow .*WindowServer +[89]\d%")
        self.assertRegex(text, r"CPU, fluent .*WindowServer +3\d%")

    def test_wait(self):
        gpu, display, end = scene(0.3)
        self.assertIn("VERDICT WAIT", self.read(gpu, display, samples(end, 101 * VSYNC, 0.2)))

    def test_not_slow(self):
        gpu, display, end = scene(0.3, slow=False)
        self.assertIn("VERDICT not slow", self.read(gpu, display, samples(end, end, 0.2)))

    def test_ring_that_went_round(self):
        gpu, display, end = scene(0.95)
        text = self.read(gpu, display, samples(end, 101 * VSYNC, 0.4), gpu_capacity=300)
        self.assertIn("VERDICT GPU", text)   # the lost start is left out, not counted as idle
        self.assertEqual(self.row(text, "in time")[5], "45%")

    def test_other_process(self):
        gpu, display, end = scene(0.95)
        gpu = [(t, k, a, WEB if k == 1 and a % 2 else b, c) for t, k, a, b, c in gpu]
        slow = self.row(self.read(gpu, display, samples(end, 101 * VSYNC, 0.4)), "3-16 (slow)")
        self.assertEqual(slow[2:4], ["3.0", "3.0"])

    def test_no_trace(self):
        self.assertIn("NO TRACE", self.read([], [], ""))


class WholeRun(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.at = Path(folder.name)
        (self.at / "bin").mkdir()
        (self.at / "spool").mkdir()
        for name in "id stat launchctl sudo getconf defaults pgrep sleep ps sysctl open killall".split():
            tool = self.at / "bin" / name
            tool.write_text(STAND_IN)
            tool.chmod(0o755)
        gpu, display, _ = scene(0.95)
        (self.at / "gpu").write_bytes(ring(gpu, 32768))
        (self.at / "display").write_bytes(ring(display, 16384))
        (self.at / "ps").write_text("1:02.50 /System/Library/WindowServer\n0:01.00 /x/com.apple.WebKit.GPU\n")

    def run_it(self, **more):
        done = subprocess.run(["bash", SCRIPT, self.at / "out"], capture_output=True, text=True, timeout=60,
                              env={"PATH": f"{self.at}/bin:/usr/bin:/bin", "FAKE": str(self.at), **more})
        calls = self.at / "calls"
        return done, calls.read_text() if calls.exists() else ""

    def test_all_rounds_and_clean_up(self):
        done, calls = self.run_it()
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        self.assertEqual(done.stdout.count("VERDICT GPU"), 3)
        self.assertIn("NO PASSES", done.stdout)
        self.assertIn("90 Hz; skin 355 dC; GPU ceiling 1100 MHz (none)", done.stdout)
        self.assertEqual(calls.count("touch_inject="), 6)
        switches = [line for line in calls.splitlines() if "trace_gpu_on=" in line]
        self.assertIn("trace_gpu_on=0", switches[-1])
        self.assertEqual(list((self.at / "spool").iterdir()), [])
        self.assertIn("killall -q System Settings", calls)
        for line in calls.splitlines():
            if "touch_inject=" in line:
                script = line.split("touch_inject=")[1]
                self.assertLess(len(script), 2048)
                self.assertLessEqual(len(script.split()), 64)

    def test_time_on_the_tablet(self):
        _, calls = self.run_it()
        waits = [float(line.split()[1]) for line in calls.splitlines() if line.startswith("sleep ") and line != "sleep 0.25"]
        self.assertLess(sum(waits), 45)   # leaves 10 s of the runner's 55 for everything else

    def test_open_settings_stay_open(self):
        (self.at / "settings").touch()
        self.assertNotIn("killall", self.run_it()[1])

    def test_refused_fingers(self):
        (self.at / "muted").touch()
        done, calls = self.run_it()
        self.assertEqual(done.returncode, 1)
        self.assertIn("the fingers did not play: refused 1: touch is muted", done.stderr)
        self.assertIn("trace_gpu_on=0", [line for line in calls.splitlines() if "trace_gpu_on=" in line][-1])

    def test_not_root(self):
        done, calls = self.run_it(FAKE_UID="501")
        self.assertEqual(done.returncode, 1)
        self.assertNotIn("sysctl", calls)

    def test_someone_elses_switch_is_kept(self):
        (self.at / "muted").touch()
        other = self.at / "spool" / "piano-gpu-profile.WindowServer"
        other.write_text("token=other set=cp\n")
        self.run_it()
        self.assertTrue(other.exists())

    def test_passes_are_summed(self):
        program = SCRIPT.read_text().split("  awk '/^pass /{", 1)[1].split("' \"$out/passes.txt\"", 1)[0]
        lines = ("pass 0 t_ms=1 mode=sysmem size=2800x1869 draws=3 tiles=0 chunk_us=2000 fence=1 fs=blur\n"
                 "pass 1 t_ms=2 mode=sysmem size=2800x1869 draws=3 tiles=0 chunk_us=4000 fence=2 fs=blur\n"
                 "frame 0 kind=x fence=2\npass 2 t_ms=3 mode=gmem size=64x64 draws=1 tiles=1 chunk_us=1000 fence=3 fs=copy\n")
        done = subprocess.run(["awk", "/^pass /{" + program], input=lines, capture_output=True, text=True)
        self.assertEqual(sorted(done.stdout.splitlines()), ["1 1 1.00 gmem 64x64 1 copy", "6 2 3.00 sysmem 2800x1869 3 blur"])


if __name__ == "__main__":
    unittest.main()
