#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The page's judgement of made-up runs (node), the codecs strings and the page put together from made-up clips. Two seconds."""
import importlib.util
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("make_page", HERE / "make-page.py")
make_page = importlib.util.module_from_spec(spec)
spec.loader.exec_module(make_page)

RUNS = '''
const run = (name, work) => { const j = new Judge(name); let now = 100, time = 5;
  const play = (seconds, pictures, { clock = true, ...state } = {}) => { for (let i = 0; i < seconds * 20; i++) {
    now += 0.05; if (clock) time += 0.05; if (pictures) j.picture(); j.look(now, time, state); } };
  work(play, j, at => { time = at; }); console.log(name + ": " + j.verdict()); return j; };
const all = [
  run("plays", play => play(3, true)),
  run("picture stands", play => { play(2, true); play(0.8, false); play(1, true); }),
  run("short gap", play => { play(2, true); play(0.4, false); play(1, true); }),
  run("all stands", play => { play(2, true); play(2, false, { clock: false }); play(1, true); }),
  run("hidden", play => { play(2, true); play(3, false, { seen: false }); play(1, true); }),
  run("paused", play => { play(2, true); play(3, false, { paused: true, clock: false }); play(1, true); }),
  run("gaps on both sides of a seek", (play, j, jump) => { play(2, true); play(0.4, false); jump(20); j.restart(); play(0.4, false); play(1, true); }),
  run("jump back without an event", (play, j, jump) => { play(2, true); jump(0); play(2, true); }),
  run("error", (play, j) => { play(2, true); j.error("media error 3"); }),
  run("never began", play => play(0.5, true)),
];
console.log(title(all.slice(0, 1), true)); console.log(title(all, true)); console.log(title(all, false));
'''
WANTED = '''plays: ok
picture stands: PICTURE STOOD 0.85 s, sound went on
short gap: ok
all stands: ALL STOOD 2.00 s
hidden: ok
paused: ok
gaps on both sides of a seek: ok
jump back without an event: ok
error: ERROR media error 3
never began: DID NOT PLAY
PASS 1/1
FAIL 4/10: picture stands: PICTURE STOOD 0.85 s, sound went on
running, 10 steps done, 4 bad
'''


class Page(unittest.TestCase):
    def node(self, text, *arguments):
        return subprocess.run(["node", *arguments, "-"], input=text, capture_output=True, text=True, check=True).stdout

    def test_judge(self):
        self.assertEqual(self.node((HERE / "judge.js").read_text() + RUNS), WANTED)

    def test_codecs(self):
        self.assertEqual(make_page.codec(b"....avcC\x01\x64\x00\x28\xff"), "avc1.640028")
        self.assertEqual(make_page.codec(b"hvcC\x01\x01\x60\x00\x00\x00" + bytes(6) + b"\x78"), "hvc1.1.6.L120.B0")
        self.assertRaises(ValueError, make_page.codec, b"nothing")

    def test_page(self):
        names = [*make_page.PICTURES, "sound", "plain-720", "plain-1080"]
        text = make_page.page({name: {"type": "video/mp4", "seconds": 6, "data": "AAAA"} for name in names})
        script = text.split("<script>")[1].split("</script>")[0]
        self.node(script, "--check")
        for name in names:      # every clip that is made is played, and the page names no other
            self.assertGreaterEqual(script.count(f'"{name}"') + script.count(f"CLIPS.{name}"), 2, name)
        self.assertNotIn("/*", script.split("const main")[0].replace("/*JUDGE*/", "/*"))


if __name__ == "__main__":
    unittest.main()
