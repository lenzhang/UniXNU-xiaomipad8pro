#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The helper as a proof boot starts it on the tablet, with options and offering the engine (aneflavour.h; the installed one: test_aneinstalled.py): the program piano-aned-helper itself, in a folder with its children, with a
stand-in for the kext (anekext_sim.c). Every other suite drives the core from a simulator and never starts this program.

ANEHELPER_KIT=<folder>: a kit's own programs, started where they are (build-kit.sh does this with every kit it makes).
Without it the program is built here (ASan + UBSan). That needs PianoAneControl.h: from ANEHELPER_CONTROL_DIR, else from
package/PianoAne of this checkout."""
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import hostbuild
import judge_sweep as judge
import test_anecore as core
import test_anedsp as dsp

KIT = os.environ.get("ANEHELPER_KIT", "")
CONTROL = Path(os.environ.get("ANEHELPER_CONTROL_DIR") or hostbuild.SRC.parents[3] / "package/PianoAne")


@unittest.skipUnless((CONTROL / "PianoAneControl.h").is_file(), "no PianoAneControl.h (ANEHELPER_CONTROL_DIR)")
class Program(unittest.TestCase):
    layout, compiled = core.Core.layout, core.Core.compiled

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        t = Path(cls.tmp.name)
        include = ("-I", str(CONTROL), "-DPIANO_ANE_TEST_OPTIONS")
        cls.kext = str(t / "anekext_sim.dylib")
        hostbuild.build(cls.kext, ("tests/anekext_sim.c",), mode=hostbuild.FAST, include=include, link=("-dynamiclib", "-framework", "IOKit"))
        if KIT:
            cls.folders = [Path(KIT) / "helper", Path(KIT) / "helper-test"]
            return
        cls.folders = [t / "helper"]
        cls.folders[0].mkdir()
        hostbuild.build(cls.folders[0] / "piano-aned-helper", hostbuild.HELPER, include=include, link=("-framework", "IOKit"))
        hostbuild.build(cls.folders[0] / "piano-ane-cpu", hostbuild.CPU_CHILD)
        hostbuild.build(cls.folders[0] / "piano-ane-dsp", hostbuild.DSP_CHILD)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def start(self, folder, plan="", layout=None, options=()):
        """The program from this folder until it has ended: exit status, the kext's side, its log, its last route table.
        plan: the stand-in's KEXT_SIM_PLAN. layout(folder): the program's files, returns its cache identifier and the
        compiled file the create arguments name (None: none; default: test_anecore.py's layout)."""
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            cid, file = layout(d) if layout else (self.layout(d), None)
            env = dict(os.environ, DYLD_INSERT_LIBRARIES=self.kext, KEXT_SIM_ID=cid, KEXT_SIM_PLAN=plan, KEXT_SIM_FILE=file or "", ASAN_OPTIONS="detect_leaks=0")
            r = subprocess.run([str(folder / "piano-aned-helper"), "--store", str(d / "store"), "--daemon-root", str(d / "aned"), "--log", str(d / "log"), "--routes", str(d / "routes"), *options, *(("--without-dsp",) if KIT and "--without-dsp" not in options else ())],
                               env=env, capture_output=True, text=True, timeout=300)
            log, routes = ((d / n).read_text() if (d / n).exists() else "" for n in ("log", "routes"))
            return r.returncode, r.stdout, log + r.stderr, routes

    def served(self, folder, layout=None, route="input-graph", options=()):
        status, kext, log, routes = self.start(folder, layout=layout, options=options)
        said = kext + log
        self.assertEqual(status, 0, said)
        # The proof line of the create's opens: one per create, what the kernel answered (here not root: its own identity).
        self.assertEqual(re.findall(r"model opens: .*", log), ["model opens: helper uid=%d, files opened with its own identity" % os.geteuid()], said)
        self.assertIn("kext: ready=1 type=0xd0 arch=h16", kext, said)
        self.assertIn("kext: create status=0x0", kext, said)
        self.assertIn("kext: request status=0x0 reply=64 values=right", kext, said)
        # The pipeline with shared events (the kext answered the calls, announced them, and held B until A's end signal),
        # then R, refused after the helper took it: each one's failure message set at its announcement (state not done),
        # then each reported by Complete without output and its own final message, outputs there, the end signal set by
        # then. Exactly one message each: the kext sent none of the failure messages.
        failure = " failure message set result=0xe00002c9 words=13 state=0 target=right transaction=right\n"
        self.assertIn("kext: wait answered and held for M, signal answered\n"
                      "kext: wait" + failure + "kext: signal" + failure +
                      "kext: signal complete status=0x0 reply=0 final=0\n"
                      "kext: signal message result=0x0 words=13 state=4 target=right values=right signalled=1\n"
                      "kext: wait complete status=0x0 reply=0 final=0\n"
                      "kext: wait message result=0x0 words=13 state=4 target=right values=right signalled=1\n"
                      "kext: refused" + failure +
                      "kext: refused complete status=0x0 reply=0 final=0\n"
                      "kext: refused message result=0xe00002c2 words=13 state=0 target=right values=- signalled=1\n"
                      "kext: destroy status=0x0", kext, said)
        self.assertIn("kext: messages signal=1 wait=1 refused=1\n", kext, said)
        self.assertNotIn("failure message sent", kext, said)
        self.assertNotIn("nobody", kext, said)
        self.assertRegex(kext, r"kext: closed maps=(\d+) unmaps=\1\n", said)
        self.assertRegex(log, r"(?m)^cpu-proof up: child pid=\d+", said)
        if "ran=cpu" in log:                                  # the DSP serves what it covers; the CPU child starts when it is needed
            self.assertRegex(log, r"(?m)^cpu up: child pid=\d+", said)
        self.assertRegex(log, r"exit handled=7 announced=3 transport-errors=0", said)
        self.assertIn("route=%s creates=1 requests=4 failed=1" % route, routes, said)
        return log, routes

    def test_from_its_own_folder(self):
        for folder in self.folders:
            with self.subTest(folder=folder.name):
                log, routes = self.served(folder)
                # The kit's DSP child finds no driver on a Mac: its helper is started with --without-dsp then.
                if not KIT:
                    self.assertEqual(re.findall(r"(?m)^dsp proof: pass (\d) of 4 ", log), ["1", "2", "3", "4"], log)
                    self.assertRegex(log, r"(?s)\ngate: fastrpc serving after 0\.\d s: stage=8 .*\ndsp up: .*\nready ane-type=0xd0 arch=h16 rc=0x0\n")
                    self.assertRegex(routes, r"(?m)^dsp state=up starts=1 lost=0 builds=1 runs=[1-9]", log)

    def test_two_procedures_request_one(self):
        """A two-procedure ML Program through the product helper and the stand-in kext: created, opened, and a request
        to procedure 1 (main_ane_16) is answered with that procedure's tensors and output shape (D2, D3)."""
        for folder in self.folders:
            with self.subTest(folder=folder.name):
                status, kext, log, routes = self.start(folder, plan="two", layout=lambda d: (core.Core.flex_program(self, d)[0], None))
                said = kext + log
                self.assertEqual(status, 0, said)
                self.assertIn("kext: create status=0x0", kext, said)
                self.assertIn("kext: request status=0x0 reply=64 values=right", kext, said)
                self.assertRegex(kext, r"kext: closed maps=(\d+) unmaps=\1\n", said)
                self.assertRegex(log, r"(?m)^create pid=\d+ process=aned id=\w+ status=0x0 handle=0x\w+ ")
                self.assertRegex(log, r"(?m)^request pid=\d+ process=aned handle=0x\w+ id=\w+ ran=cpu procedure=1 name=main_ane_16 ")
                self.assertIn("route=mil-source creates=1 requests=1 failed=0", routes, said)
                if (folder / "piano-ane-dsp").exists():
                    self.assertIn("cpu_because=its configuration is being translated", routes, said)

    def test_old_programs_are_compiled_again(self):
        """Before the engine is offered: the daemon's programs without the compiler's input and without a store entry are
        removed; the one with its input stays and is served."""
        def layout(d):
            cid = self.layout(d)
            self.layout(d / "before", with_graph=False)
            cache = "aned/27X1/ModelAssetsCache/com.example.models"
            for p in (d / "before" / cache).iterdir():
                p.rename(d / cache / p.name)
            return cid, None
        for folder in self.folders:
            with self.subTest(folder=folder.name):
                log, _ = self.served(folder, layout)
                self.assertRegex(log, r"(?m)^daemon cache: 1 old program without the compiler's input removed, to be compiled again\nready ")

    def test_ended_with_calls_held_and_in_flight(self):
        # SIGTERM while F is in flight (its surfaces being mapped) and H is held for an event that never comes: the
        # helper's exit ends F by an error Complete, the kext's sweep at the close ends H; each client hears of each call
        # by exactly one message, the failure message set at its announcement, after its end signal. N's client named no
        # target: nothing could be set, it is lost (the kext's events_lost).
        for folder in self.folders:
            with self.subTest(folder=folder.name):
                status, kext, log, _ = self.start(folder, plan="exit")
                said = kext + log
                self.assertEqual(status, 0, said)
                failure = " failure message set result=0xe00002c9 words=13 state=0 target=right transaction=right\n"
                self.assertIn("kext: bare open status=0x0", kext, said)
                self.assertIn("kext: held" + failure + "kext: flight" + failure, kext, said)
                self.assertIn("kext: flight complete status=0xe00002c9 reply=0 final=1\n"
                              "kext: flight failure message sent signalled=1\n", kext, said)
                self.assertIn("kext: held failure message sent signalled=1\n"
                              "kext: nobody lost (no failure message)\n"
                              "kext: messages held=1 flight=1 nobody=0\n", kext, said)
                self.assertNotIn(" message result=", kext, said)
                self.assertNotIn("nobody waits", kext, said)
                self.assertNotIn("nobody needs", kext, said)
                self.assertRegex(log, r"announce pid=\d+ process=aned: no completion target from its open, no failure message set", said)
                self.assertRegex(log, r"exit handled=4 announced=3 transport-errors=0", said)

    def test_a_program_compiled_ahead_of_time(self):
        # W-168: a framework's compiled file with the network beside it (as 27.3's cnn_frame_enhancer_96p): served by the CPU
        # child, the network is the route's source (the sweep judge's key); one without its weight file (as AppleDepth's
        # and FRC's): refused, by a reason the judge files under its existing class. The judge's own patterns read this
        # binary's route table.
        for folder in self.folders:
            with self.subTest(folder=folder.name):
                log, routes = self.served(folder, layout=lambda d: self.compiled(d), route="compiled")
                row = re.search(r"(?m)^route=compiled .* source=(\S+)(.*)$", routes).groups()
                self.assertTrue(row[0].endswith("/Thing.framework/Versions/A/Resources/thing.espresso.net"), routes)
                if (folder / "piano-ane-dsp").exists():
                    self.assertEqual(row[1], " cpu_because=not translated: compiled ahead of time", routes)
                status, kext, log, routes = self.start(folder, layout=lambda d: self.compiled(d, weights=False))
                self.assertIn("kext: create status=0xe00002c7", kext, kext + log)
                with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
                    f.write(routes)
                    f.flush()
                    told = judge.reasons([f.name])
                key = "System/Library/PrivateFrameworks/Thing.framework/Resources/thing.espresso.net"
                self.assertEqual(told.get(key), "compiled ahead of time, no compiler input (thing.H16.espresso.hwx): "
                                                 "no weight file thing.espresso.weights beside the network", routes)
                self.assertEqual(judge.named({"why": told[key]}), "compiled ahead of time, no network to read")

    def test_back_on_the_dsp_after_a_loss(self):
        """W-169 (the tablet rows F1, F2, F5) as a class test, slow (about 110 s): the PRODUCT helper with the product's delays
        (retry 30 s, hold 60 s, idle end 30 s), its DSP child stopped and killed while it computes request 10, and the same
        client asking every 0.2 s until 70 s after that. No child is started by the clock; the first request after the hold
        (past the retry delay) starts it and runs on the CPU, the next ones are the DSP's: d+c+d+. Then the client rests
        32 s: the DSP child ends after 30 s without a call (W-120), in order (state idle, no loss).
        The DSP child is the product's on the model of the DSP."""
        if KIT:
            self.skipTest("a kit's DSP child finds no DSP on a Mac")
        status, kext, log, routes = self.start(self.folders[0], plan="loss", layout=lambda d: (self.layout(d, extra=dsp.two_stages, network=dsp.network()), None))
        said = kext + log + routes
        self.assertEqual(status, 0, said)
        where = re.search(r"kext: where=(\S*)", kext)
        self.assertTrue(where, said)
        self.assertRegex(where.group(1), r"^d{9}c+d+$", said)
        back = float(re.search(r"back_after_s=([-\d.]+)", kext).group(1))
        self.assertTrue(59 < back < 70, said)                                         # the product's hold: 60 s
        woke = re.search(r"(?s)\ndsp down: the child ended \(signal 9\); the first call after 30.0 s starts it again(?:(?!\ndsp (?!session|proof)).)*"
                         r"\ndsp wake: a call ([\d.]+) s after the child went down; it starts again(?:(?!\ndsp (?!session|proof)).)*\ndsp up: child pid=", log)
        self.assertTrue(woke, said)
        self.assertTrue(60 <= float(woke.group(1)) < 62, said)                         # the first call after the hold: no child before it
        self.assertRegex(routes, r"(?m)^route=input-graph creates=1 requests=\d+ failed=0 .* fallbacks=1 ", said)
        self.assertEqual(len(re.findall(r"(?m)^dsp idle: no call for 30\.\d s; the child ends, a second call within 30 s starts it again$", log)), 1, said)
        self.assertRegex(routes, r"(?m)^dsp state=idle starts=2 lost=1 .* idle_calls=0 idle_call_age_s=- because=idle end: no call for 30 s$", said)
        print("loss (product delays): %s back_after_s=%.1f, woken by the call %.1f s after the loss" % (
            re.sub(r"(.)\1+", lambda m: "%s x%d " % (m.group(1), len(m.group(0))), where.group(1)), back, float(woke.group(1))))

    def test_without_the_dsp_child(self):
        with tempfile.TemporaryDirectory() as d:
            for name in ("piano-aned-helper", "piano-ane-cpu"):
                shutil.copy2(self.folders[0] / name, d)
            log, routes = self.served(Path(d).resolve(), options=("--without-dsp",))
            self.assertNotRegex(log + routes, r"(?m)^dsp ")

    def test_without_the_cpu_child(self):
        with tempfile.TemporaryDirectory() as d:
            shutil.copy2(self.folders[0] / "piano-aned-helper", d)
            status, kext, log, _ = self.start(Path(d))
            self.assertEqual(status, 0, log)                      # nothing for it here: not started again before an update
            self.assertIn("no piano-ane-cpu beside this binary", log)
            self.assertNotIn("ready=1", kext)


if __name__ == "__main__":
    unittest.main()
