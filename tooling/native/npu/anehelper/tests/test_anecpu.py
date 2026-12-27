#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The CPU child under failure (ASan + UBSan): it dies, hangs or refuses at every point of its work, for one client and
for several at once. The rule: a client gets the right answer, or a refusal at its create; a request fails only when no
child computes it, and then later creates are refused.

Every round has other input values and its line has a digest of all bytes of all outputs; the digests of an undisturbed
run are the reference. Limits and waits go by the pace of this Mac (hostpace.py)."""
import json
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import hostbuild
import hostpace
import test_anecore as core

ROUNDS = 6
X = [((i * 37) % 29 - 14) / 8 for i in range(24)]
CLEAN = "left descriptors=0 shared_mappings=0 children=0"


class Child(unittest.TestCase):
    layout, sim = core.Core.layout, core.Core.sim

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = str(Path(cls.tmp.name) / "anecore_sim")
        hostbuild.build(cls.exe, ("tests/anecore_sim.c",) + hostbuild.CORE)
        hostbuild.build(Path(cls.tmp.name) / "piano-ane-cpu", hostbuild.CPU_CHILD, include=hostbuild.INJECT)
        cls.pace = cls.measure()
        with tempfile.TemporaryDirectory() as d:
            self = cls()
            cls.good = self.digests(self.sim(d, self.layout(d), "ok", X, ANECORE_SIM_ROUNDS=str(ROUNDS)))
        assert len(set(cls.good)) == ROUNDS

    @classmethod
    def measure(cls, up=hostpace.UP, work=hostpace.WORK, **env):
        """The pace of this Mac: a healthy create and request, with the helper's own limits."""
        self = cls()

        def run():
            with tempfile.TemporaryDirectory() as d:
                return self.sim(d, self.layout(d), "ok", X, ANECORE_SIM_ROUNDS="1", **env)
        return hostpace.Pace(run, up, work)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def digests(self, out):
        got = re.findall(r"^round=(\d+) client=\d+ status=0x0 outputs=([0-9a-f]{16})$", out, re.M)
        self.assertEqual(sorted({int(n) for n, _ in got}), list(range(ROUNDS)), out)
        return [v for _, v in got]

    def run_in(self, d, cid, inject="", settings="", once=False, case="ok", rounds=ROUNDS, **env):
        if once:                                                       # the child can remove files only here
            mark = Path(d) / "store" / "run" / "once"
            mark.parent.mkdir(parents=True, exist_ok=True)
            mark.write_text("")
            inject += ":" + str(mark)
        e = {"ANECORE_SIM_ROUNDS": str(rounds), "ANE_CPU_INJECT": inject, "ANECORE_SIM_SET": settings, "ANECORE_SIM_PATIENCE": "%.0f" % self.pace.wait(120, 6)}
        e.update(env)
        out = self.sim(d, cid, case, X, **e)
        self.assertTrue(out.rstrip().endswith(CLEAN), out[-1500:])
        self.assertNotRegex(out, "still_mapped=[1-9]")
        if once:
            self.assertFalse(mark.exists(), "the failure was not made\n" + out)
        return out

    def served(self, inject="", settings="", once=False, **env):
        """All rounds are answered, with the bytes of the undisturbed run."""
        with tempfile.TemporaryDirectory() as d:
            out = self.run_in(d, self.layout(d), inject, settings, once, **env)
        self.assertEqual(self.digests(out), self.good, out)
        self.assertIn("requests=%d failed=0" % ROUNDS, out)
        return out

    def test_undisturbed(self):
        out = self.served()
        self.assertRegex(out, r"(?m)^cpu state=up starts=1 lost=0 builds=1 runs=%d programs=1 " % ROUNDS)
        self.assertRegex(out, r"(?m)^cpu-proof state=\w+ starts=1 lost=0 builds=1 runs=0 programs=0 ")
        self.assertIn("repeats=0", out)

    # ---- a proof goes wrong

    def test_child_ends_in_a_proof(self):
        # How it ended is said when that is known within 20 ms.
        for action, said in (("abort", r"the child ended( \(signal 6\))?$"), ("kill", r"the child ended( \(signal 9\))?$"), ("exit", r"the child ended( \(exit 9\))?$"),
                             ("hang", "no answer in time to a build")):
            with self.subTest(action), tempfile.TemporaryDirectory() as d:
                cid = self.layout(d)
                # Two creates of one program: the first is refused, the second is not even tried, for a minute.
                out = self.run_in(d, cid, "prove:1:" + action, "proof_limit_s=%g" % self.pace.limit(0.5) if action == "hang" else "", ANECORE_SIM_PROGRAMS="2")
                self.assertEqual(out.count("create status=0xe00002c7 handle=0"), 2, out)
                self.assertRegex(out, r"(?m)reason=the system runtime: " + said)
                self.assertRegex(out, r"handle=0x0 the system runtime: .* \(tried again in \d+ s\)")
                self.assertRegex(out, r"(?m)^cpu-proof state=\w+ starts=1 lost=1 ")
                self.assertRegex(out, r"(?m)^cpu state=resting starts=0 ")                  # the child that serves others knows nothing of it
                # Nothing is kept of it: the next helper finds out anew.
                self.assertEqual(self.digests(self.run_in(d, cid)), self.good)

    def test_runtime_refuses_a_proof(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            self.assertIn("reason=the system runtime: prove: injected", self.run_in(d, cid, "prove:0:error"))
            # That is an answer about the program: it stays with the folder, and no child is asked again.
            out = self.run_in(d, cid)
            self.assertIn("reason=the system runtime: prove: injected", out)
            self.assertIn("cpu-proof state=resting starts=0", out)
        with tempfile.TemporaryDirectory() as d:                                            # no memory says nothing about the program
            cid = self.layout(d)
            self.assertIn("create status=0xe00002bd", self.run_in(d, cid, "prove:0:nomem"))
            self.assertEqual(self.digests(self.run_in(d, cid)), self.good)

    def test_child_does_not_start(self):
        for action in ("error", "abort", "exit", "hang"):
            with self.subTest(action):
                settings = "cpu.open_limit_s=%g,cpu-proof.open_limit_s=%g,cpu.retry_s=0.05,cpu-proof.retry_s=0.05" % ((self.pace.limit(0.3),) * 2)
                self.served("open:1:" + action, settings, once=True)                        # once: the call waits for the next child
                with tempfile.TemporaryDirectory() as d:
                    out = self.run_in(d, self.layout(d), "open:0:" + action, settings)      # never: the create ends all the same
                    self.assertIn("create status=0xe00002c7", out)
                    self.assertRegex(out, "reason=the system runtime: (injected|the child ended before it was ready|the child was not ready in time)")
                    self.assertRegex(out, r"(?m)^cpu-proof state=\w+ starts=3 lost=0 ")
        with tempfile.TemporaryDirectory() as d:
            out = self.run_in(d, self.layout(d), ANECORE_SIM_CPU="/nonexistent/piano-ane-cpu")
            self.assertIn("cpu off: no child: No such file or directory", out)
            self.assertRegex(out, "reason=the CPU child: no child")

    # ---- a request goes wrong

    def test_child_ends_in_a_request(self):
        """The request is run again, alone, in the second child: the client sees nothing of it but time."""
        for point in ("build", "run"):
            for action in ("abort", "kill", "exit", "hang", "error"):
                with self.subTest(point + " " + action):
                    out = self.served("%s:1:%s" % (point, action), "cpu_limit_s=%g,proof_limit_s=%g" % (self.pace.limit(0.4), self.pace.limit(0.5) if (point, action) == ("build", "hang") else 60), once=True)
                    self.assertRegex(out, r"(?m)^cpu state=\w+ starts=\d+ lost=%d " % (action != "error"))
                    self.assertRegex(out, r"(?m)^cpu-proof state=\w+ starts=\d+ lost=0 ")
                    if point == "run":
                        self.assertRegex(out, r"run again alone: (the child ended|run: injected|no answer in time to a run)")

    def test_child_ends_after_its_answer(self):
        """The answer and the child's end are read together: the answer counts, and its outputs are still there."""
        out = self.served("ran:0:kill", "cpu.retry_s=0.05", ANECORE_SIM_LATE="%.0f" % (self.pace.limit(0.3) * 1e3))
        self.assertIn("repeats=0", out)
        self.assertRegex(out, r"(?m)^cpu state=\w+ starts=\d+ lost=[1-9]")

    def test_no_child_computes_it(self):
        for action, settings in (("abort", ""), ("error", ""), ("hang", "cpu_limit_s=%g" % self.pace.limit(0.3))):
            with self.subTest(action), tempfile.TemporaryDirectory() as d:
                out = self.run_in(d, self.layout(d), "run:0:" + action, settings, rounds=1)
                self.assertIn("round=0 client=0 status=0xe00002c9", out)
                self.assertRegex(out, "status=0xe00002c9 not computed: (the child ended|run: injected|no answer in time)")
                self.assertIn("outputs_untouched=2 of 2", out)
                self.assertRegex(out, "route=refused .* reason=not computed: ")             # later creates are refused

    def test_child_dies_while_idle(self):
        out = self.served(settings="cpu.retry_s=0.05", ANECORE_SIM_KILL_CHILD="cpu:3")
        self.assertIn("sim: child killed", out)
        self.assertRegex(out, r"(?m)^cpu state=up starts=2 lost=1 builds=2 ")
        self.assertIn("repeats=0", out)

    # ---- a file that brings the runtime down, for real

    def test_network_that_ends_the_runtime(self):
        """The system runtime aborts its process over a layer type it does not know. That is a refused create, for this
        program; another client's program is answered all the while."""
        bad = core.two_outputs()
        bad.layers[1] = {"type": "nothing_like_it", "name": "out_9", "top": "out_9", "bottom": "x"}
        with tempfile.TemporaryDirectory() as d:
            out = self.run_in(d, self.layout(d) + "," + self.layout(d, model="bad.mlmodelc", network=bad), ANECORE_SIM_BURST="1")
            self.assertEqual(self.digests(out), self.good)
            self.assertRegex(out, r"status=0xe00002c7 handle=0x0 ms=\d+ the system runtime: the child ended")
            self.assertRegex(out, r"(?m)^cpu state=up starts=1 lost=0 ")
            self.assertRegex(out, r"(?m)^cpu-proof state=\w+ starts=\d lost=1 ")

    # ---- several clients

    def test_clients_at_the_same_time(self):
        with tempfile.TemporaryDirectory() as d:
            out = self.run_in(d, self.layout(d), ANECORE_SIM_PROGRAMS="5", ANECORE_SIM_BURST="1")
        self.assertEqual(self.digests(out), [v for v in self.good for _ in range(5)])
        self.assertRegex(out, r"(?m)^cpu state=up starts=1 lost=0 builds=5 runs=%d programs=5 " % (5 * ROUNDS))

    def test_crash_under_one_of_several_clients(self):
        for action in ("abort", "hang"):
            with self.subTest(action), tempfile.TemporaryDirectory() as d:
                out = self.run_in(d, self.layout(d), "run:7:" + action, "cpu_limit_s=%g,cpu.retry_s=0.05" % self.pace.limit(0.4), once=True, ANECORE_SIM_PROGRAMS="4", ANECORE_SIM_BURST="1")
                self.assertEqual(self.digests(out), [v for v in self.good for _ in range(4)], out)
                # One child fell; until the next one is wanted and up, the child that computes alone serves everyone.
                self.assertRegex(out, r"(?m)^cpu state=\w+ starts=[12] lost=1 ")
                # (That one rests when it has no program 1 s after its start, so how often it starts is a question of time.)
                self.assertRegex(out, r"(?m)^cpu-proof state=\w+ starts=\d+ lost=0 ")
                self.assertNotIn("cpu-proof down:", out)
                self.assertRegex(out, r"requests=%d failed=0 .* repeats=[1-4] " % (4 * ROUNDS))

    def test_a_hanging_proof_does_not_hold_up_requests(self):
        """One program is proven and in use; another client's create hangs in its proof: the first one's requests go on."""
        limit = self.pace.wait(4, 0.4)
        with tempfile.TemporaryDirectory() as d:
            good = self.layout(d)
            self.run_in(d, good)                                                            # now proven
            other = self.layout(d, model="other.mlmodelc", network=core.two_outputs(scale=5.0))
            out = self.run_in(d, good + "," + other, "prove:1:hang", "proof_limit_s=%g" % limit, ANECORE_SIM_BURST="1")
            first, second = (float(re.search(r"client %d model \d answered after (\d+) ms" % k, out).group(1)) for k in (0, 1))
            self.assertLess(first, second)
            self.assertGreater(second, limit * 1e3 - 100)                                              # it did hang until its limit
            self.assertRegex(out, r"create status=0xe00002c7 .* extended=[1-9]")            # its caller was told to go on waiting
            self.assertEqual(self.digests(out), self.good)

    # ---- memory

    def test_eviction_and_release(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.run_in(d, cid, settings="cpu.max_programs=2", ANECORE_SIM_PROGRAMS="4")
            self.assertEqual(self.digests(out), self.good)
            m = re.search(r"(?m)^cpu state=up starts=1 lost=0 builds=(\d+) runs=\d+ programs=(\d+) ", out)
            self.assertEqual(m.group(2), "2", out)
            self.assertGreaterEqual(int(m.group(1)), 4 + ROUNDS - 2)
            out = self.run_in(d, cid, settings="cpu.budget=1", ANECORE_SIM_PROGRAMS="3", ANECORE_SIM_BURST="1")
            self.assertEqual(self.digests(out), [v for v in self.good for _ in range(3)])   # over any budget the last program stays, and everyone is served
            # A program that is not used gives its memory back, and with the last one the child goes.
            out = self.run_in(d, cid, settings="cpu.release_s=0.1", ANECORE_SIM_UNTIL="cpu:state=resting", rounds=2)
            self.assertRegex(out, r"(?m)^cpu state=up starts=2 lost=0 builds=2 runs=2 ")

    # ---- a caller goes away

    def test_cancel(self):
        for inject in ("", "run:1:hang"):                                                   # before the child has it, and while the child has it
            with self.subTest(inject), tempfile.TemporaryDirectory() as d:
                cid = self.layout(d)
                # Before: then for as long as the child would take to compute it. While (the mark is gone): then until the child is lost for it.
                when = {"ANECORE_SIM_CANCEL_AT": str(Path(d) / "store" / "run" / "once"), "ANECORE_SIM_UNTIL": "cpu: lost=1 "} if inject else {"ANECORE_SIM_PAUSE_MS": "%.0f" % (self.pace.wait(2.5, 0.4) * 1e3)}
                out = self.run_in(d, cid, inject, "cpu_limit_s=%g,cpu.retry_s=0.05" % self.pace.limit(0.4), once=bool(inject), case="cancel", rounds=1, **when)
                self.assertEqual(out.count("cpu down: no answer in time to a run"), bool(inject), out)
                self.assertIn("cancelled completes=1 still_mapped=0 bytes_written=0 pending=0", out)
                self.assertIn("request pid=200 process=app: its caller stopped waiting", out)
                self.assertEqual(self.digests(self.run_in(d, cid)), self.good)

    def test_cancelled_create(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            out = self.run_in(d, cid, case="cancel-create", ANECORE_SIM_UNTIL="cpu-proof: builds=1 ")       # until its proof is done
            self.assertIn("cancelled completes=1 pending=0", out)
            self.assertIn("later completes=1 output=untouched", out)
            self.assertIn("(its caller is gone)", out)
            self.assertIn("cpu-proof state=resting starts=0", self.run_in(d, cid))          # the work was not in vain

    # ---- what the child can reach

    def test_confinement(self):
        """The child's own rules, seen from inside: a small program under the same profile cannot do what a client's file might ask for."""
        text = (hostbuild.SRC / "anecpu_child.c").read_text()
        profile = "".join(json.loads('"' + s + '"') for s in re.findall(r'^\s+"((?:\(|\(allow).*?)"(?:,|$)', text[text.index('snprintf(text, sizeof text,'):text.index("sandbox_init(text")], re.M))
        self.assertIn("(deny mach-lookup)", profile)
        self.assertTrue(profile.startswith("(version 1)"))
        with tempfile.TemporaryDirectory() as d:
            store = str(Path(d).resolve() / "store")
            Path(store).mkdir()
            (Path(d) / "secret").write_text("s")
            (Path(store) / "own").write_text("s")
            rules = profile.replace("%s", store)

            def allowed(*command):
                return subprocess.run(["/usr/bin/sandbox-exec", "-p", rules.replace("(deny process-exec*)", ""), *command], capture_output=True).returncode == 0
            self.assertTrue(allowed("/bin/cat", store + "/own"))
            self.assertFalse(allowed("/bin/cat", str(Path(d).resolve() / "secret")))
            self.assertTrue(allowed("/usr/bin/touch", store + "/new"))
            self.assertFalse(allowed("/usr/bin/touch", str(Path(d).resolve() / "new")))
            self.assertFalse(allowed("/usr/bin/touch", "/private/tmp/piano-ane-cpu-test"))
            look = ("import ctypes, sys; c = ctypes.CDLL(None); p = ctypes.c_uint(); sys.exit(c.bootstrap_look_up(ctypes.c_uint.in_dll(c, 'bootstrap_port'), b'com.apple.appleneuralengine', ctypes.byref(p)) != 0)")
            self.assertEqual(subprocess.run([sys.executable, "-I", "-S", "-c", look]).returncode, 0)
            self.assertFalse(allowed(sys.executable, "-I", "-S", "-c", look))
            self.assertTrue(allowed(sys.executable, "-I", "-S", "-c", "0"))


if __name__ == "__main__":
    unittest.main()
