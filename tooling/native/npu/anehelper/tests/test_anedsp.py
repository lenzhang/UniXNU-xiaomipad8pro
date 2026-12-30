#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The helper's requests through the DSP child (ASan + UBSan): our skeleton's own code, on the model of the DSP's units and
shell (../../dsp-skel/tests/model), stands in for the DSP.

Every round of the simulator has other input values and prints a digest of all bytes of all output surfaces. The same
rounds are run once without a DSP (the system's runtime in the CPU child) and once with a healthy one. The model's network
file and the compiler's input graph made from it differ by a small constant here: the digest then says which of the two
computed a reply, and a reply made of a failed run's memory (the child fills it with a pattern before each run) matches
neither.

ANEDSP_GRAPHS=<folder> adds real graphs: a folder as ane_h16_sim.dylib leaves it (aned/, store/) after a request of a
system framework, optionally with NAME.f32 files for the graphs' inputs. A graph's input that another graph of the folder
has as an output gets that output, as in the real request; any other gets a fixed pattern.

Limits and waits go by the pace of this Mac (hostpace.py); the real graphs have limits from their own times.
"""
import os
import plistlib
import re
import struct
import subprocess
import tempfile
import unittest
from array import array
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import hostbuild
import hostpace
import test_anecore as core
import test_anemil_reference as reference
from test_anegraph_c import unit

ROUNDS = 8
X = [((i * 37) % 29 - 14) / 8 for i in range(24)]
CLEAN = "left descriptors=0 shared_mappings=0 children=0"


def network():
    """What the model's file says: out_9 = 1.75 x, out_10 = 1.5 x + 0.25, each reached in two steps from the inner value x."""
    S = core.scalar
    return core.Espresso([S("*", "picture", "x", 7.0), S("*", "x", "m", 3.5), S("*", "m", "out_9", 0.5), S("*", "x", "t", 1.5), S("+", "t", "out_10", 0.25)],
                         {k: (1, 2, 3, 4) for k in ("picture", "x", "m", "out_9", "t", "out_10")})


def two_stages(net):
    """What the compiler's input says: out_9 = 1.75 x + 1/8, out_10 = 1.5 x + 3/8."""
    h = core.half_bits
    net.net["Units"].clear()
    net.add("m", unit("GOC", "x", {"BiasScalar": h(0.25), "ScaleScalar": h(3.5)}, OutputChannels=2))
    net.add("t", unit("GOC", "x", {"BiasScalar": h(0.0), "ScaleScalar": h(1.5)}, OutputChannels=2))
    net.add("out_9", unit("GOC", "m", {"BiasScalar": h(0.0), "ScaleScalar": h(0.5)}, OutputChannels=2))
    net.add("out_10", unit("GOC", "t", {"BiasScalar": h(0.375), "ScaleScalar": h(1.0)}, OutputChannels=2))


def refused_unit(net):
    """The same with a pooling the skeleton does not have (an average that leaves uneven padding out)."""
    two_stages(net)
    net.net["out_10"] = unit("Pooling", "t", {"AverageCountExcludePadding": True, "KernelHeight": 2, "KernelWidth": 2, "Step": [1, 1], "Type": "Avg",
                                              "PadTop": 1, "PadBot": 0, "PadLeft": 1, "PadRight": 0, "PaddingMode": "Zero"})


class Served(unittest.TestCase):
    layout, sim, read, served, ml_program = core.Core.layout, core.Core.sim, core.Core.read, core.Core.served, core.Core.ml_program
    SHAPE = core.Core.SHAPE

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        t = Path(cls.tmp.name)
        cls.exe, cls.child, cls.product, cls.timed_child = (str(t / n) for n in ("anecore_sim", "child", "product_child", "timed_child"))
        hostbuild.build(t / "piano-ane-cpu", hostbuild.CPU_CHILD, include=hostbuild.INJECT)
        hostbuild.build(cls.exe, ("tests/anecore_sim.c",) + hostbuild.CORE)
        hostbuild.build(cls.child, hostbuild.DSP_CHILD, include=hostbuild.INJECT)
        hostbuild.build(cls.product, hostbuild.DSP_CHILD)
        hostbuild.build(cls.timed_child, ("tests/anechild_timed.c",))
        # The worst of both kinds of children: the DSP child is started in every one of these runs too.
        cls.pace = cls.measure(ANECORE_SIM_DSP=cls.child)
        cls.cpu, cls.dsp = (cls.reference(d) for d in (False, True))

    @classmethod
    def measure(cls, up=hostpace.UP, work=hostpace.WORK, **env):
        """The pace of this Mac: a healthy create and request, with the helper's own limits."""
        self = cls()

        def run():
            with tempfile.TemporaryDirectory() as d:
                return self.sim(d, self.layout(d, extra=two_stages, network=network()), "ok", X, ANECORE_SIM_ROUNDS="1", **env)
        return hostpace.Pace(run, up, work)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def reference(cls, dsp):
        self = cls()
        with tempfile.TemporaryDirectory() as d:
            env = {"ANECORE_SIM_DSP": cls.product} if dsp else {}
            out = self.sim(d, self.layout(d, extra=two_stages, network=network()), "ok", X, ANECORE_SIM_ROUNDS=str(ROUNDS), **env)
            self.assertIn("ran=%s" % ("dsp" if dsp else "cpu"), out, out)
            return self.digests(out)

    def digests(self, out):
        got = re.findall(r"^round=(\d+) client=\d+ status=0x0 outputs=([0-9a-f]{16})$", out, re.M)
        self.assertEqual([int(n) for n, _ in got], list(range(ROUNDS)), out)       # every request was answered, without an error
        return [v for _, v in got]

    def serve(self, inject="", settings="", once=False, graph=two_stages, child=None, **env):
        """Run the rounds; returns where each one was computed ("d" / "c", by its bytes) and the simulator's text."""
        with tempfile.TemporaryDirectory() as d:
            if once:
                (Path(d) / "once").write_text("")
                inject += ":" + str(Path(d) / "once")
            e = {"ANECORE_SIM_DSP": child or self.child, "ANECORE_SIM_ROUNDS": str(ROUNDS), "ANE_DSP_INJECT": inject,
                 "ANECORE_SIM_SET": ",".join(filter(None, (settings, "dsp_limit_s=%g" % self.pace.limit(3)))),       # the first of a name counts; 3: the product's
                 "ANECORE_SIM_PATIENCE": "%.0f" % self.pace.wait(120, 6)}
            e.update(env)
            out = self.sim(d, self.layout(d, extra=graph, network=network()), "ok", X, **e)
        where = ""
        for i, v in enumerate(self.digests(out)):
            self.assertIn(v, (self.cpu[i], self.dsp[i]), "round %d is neither the CPU's nor the DSP's result\n%s" % (i, out))
            where += "c" if v == self.cpu[i] else "d"
        self.assertIn("surfaces still_mapped=0", out)
        self.assertTrue(out.rstrip().endswith(CLEAN), out[-1500:])
        self.assertIn("requests=%d failed=0" % ROUNDS, out)
        self.assertRegex(out, r"dsp=%d/[\d.]+ cpu=%d/" % (where.count("d"), where.count("c")))
        return where, out

    ALL_CPU, ALL_DSP = "c" * ROUNDS, "d" * ROUNDS

    # ---- a program with configurations (an ML Program's procedures main_ane_<width>): each is a graph of its own

    def configurations(self, d, widths, rounds, again="", model={}, **env):
        cid = core.Core.flex_program(self, d, widths, **model)[0]
        x = [0.25 * (i % 61) - 7 for i in range(8 * max(widths))]
        out = self.sim(d, cid, "ok", x, ANECORE_SIM_DSP=self.product, ANECORE_SIM_ROUNDS=str(rounds), ANECORE_SIM_SET="dsp_limit_s=%g" % self.pace.limit(3),
                       ANECORE_SIM_PATIENCE="%.0f" % self.pace.wait(120, 6), **dict(env, **({"ANECORE_SIM_AGAIN": again} if again else {})))
        self.assertEqual(len(re.findall(r"(?m)^round=\d+ client=\d+ status=0x0 ", out)), rounds, out)
        self.assertIn("requests=%d failed=0" % rounds, out)
        self.assertIn("surfaces still_mapped=0", out)
        self.assertTrue(out.rstrip().endswith(CLEAN), out[-1500:])
        return x, out

    def test_a_configuration_is_translated_when_it_is_asked_for(self):
        """The first request of a configuration has its answer from the CPU, the next one from the DSP; a program created
        later has the configuration that was used ready before its first request."""
        with tempfile.TemporaryDirectory() as d:
            x, out = self.configurations(d, (8, 16), 2, ANECORE_SIM_PROCEDURE="1", ANECORE_SIM_UNTIL="dsp:programs=1 ", again="dsp:builds=2 ")
            self.assertRegex(out, r"ran=cpu procedure=1 name=main_ane_16 .* because=its configuration is being translated\n")
            self.assertRegex(out, r"ran=dsp procedure=1 name=main_ane_16 ")
            self.assertRegex(out, r" dsp=1/[\d.]+ cpu=1/")
            self.assertRegex(out, r"(?m)^dsp state=up starts=1 lost=0 builds=2 runs=\d+ ")
            got = struct.unpack("<128f", (Path(d) / "out" / "y.f32").read_bytes())
            for a, b in zip(got, x):                                     # the last round's inputs are 1 + 1/8 times x
                self.assertAlmostEqual(a, 2 * 1.125 * b, delta=0.01 * max(1, abs(2.25 * b)))

    def test_only_the_configurations_in_use_are_held(self):
        """Eight configurations in turn, three times: six graphs are held, and every answer is right all the same."""
        widths = (8, 16, 24, 32, 40, 48, 56, 64)
        with tempfile.TemporaryDirectory() as d:
            x, out = self.configurations(d, widths, 24, ANECORE_SIM_SHARE="8", ANECORE_SIM_UNTIL="files:busy=0 waiting=0 ")
            self.assertRegex(out, r"(?m)^dsp state=up starts=1 lost=0 .* programs=[1-6] ")
            for k, w in enumerate(widths):
                got = struct.unpack("<%df" % (8 * w), (Path(d) / "out" / ("%d-y.f32" % k)).read_bytes())
                gain = 1 + (16 + k) / 8
                for a, b in zip(got, x):
                    self.assertAlmostEqual(a, 2 * gain * b, delta=0.01 * max(1, abs(2 * gain * b)))
            # Six in turn fit: each graph is translated for its first request and the DSP computes its second.
        with tempfile.TemporaryDirectory() as d:
            _, out = self.configurations(d, widths[:6], 12, ANECORE_SIM_SHARE="6", ANECORE_SIM_UNTIL="files:busy=0 waiting=0 ")
            self.assertRegex(out, r" dsp=6/[\d.]+ cpu=6/")

    def test_a_configuration_that_is_not_translated(self):
        """Its requests stay on the CPU, and it is read once."""
        with tempfile.TemporaryDirectory() as d:
            _, out = self.configurations(d, (8, 16), 3, ANECORE_SIM_PROCEDURE="1", ANECORE_SIM_UNTIL="files:busy=0 waiting=0 ", model={"first": "sin(x = x)"})
            self.assertRegex(out, r" dsp=0/[\d.]+ cpu=3/")
            self.assertIn("cpu_because=not translated: operation sin is not served", out)

    # ---- the CPU child is chosen for a configuration when its measured steady run is clearly faster

    def steady(self, cpu_ms, dsp_ms, build_ms=0, rounds=4, procedure=1, single=False):
        """Rounds with the timed child: a build sleeps build_ms, a run sleeps cpu_ms in the CPU child or dsp_ms in the DSP
        child, and each reports the time it slept. Returns the simulator's text."""
        with tempfile.TemporaryDirectory() as d:
            if single:
                cid, x, extra = self.layout(d, extra=two_stages, network=network()), X, {}
            else:
                widths = (8, 16)
                cid = core.Core.flex_program(self, d, widths)[0]
                x = [0.25 * (i % 61) - 7 for i in range(8 * widths[procedure])]
                extra = {"ANECORE_SIM_PROCEDURE": str(procedure), "ANECORE_SIM_UNTIL": "dsp:programs=1 "}
            out = self.sim(d, cid, "ok", x, ANECORE_SIM_DSP=self.timed_child, ANECORE_SIM_CPU=self.timed_child,
                           ANECORE_SIM_ROUNDS=str(rounds), ANECORE_SIM_PATIENCE="%.0f" % self.pace.wait(120, 6),
                           ANECORE_SIM_SET="dsp_limit_s=%g" % self.pace.limit(3),
                           ANE_CHILD_CPU_MS=str(cpu_ms), ANE_CHILD_DSP_MS=str(dsp_ms), ANE_CHILD_BUILD_MS=str(build_ms), **extra)
        self.assertEqual(len(re.findall(r"(?m)^round=\d+ client=\d+ status=0x0 ", out)), rounds, out)
        self.assertIn("surfaces still_mapped=0", out)
        self.assertTrue(out.rstrip().endswith(CLEAN), out[-1500:])
        return out

    def ran_by(self, out, procedure=1, name="main_ane_16"):
        return re.findall(r"(?m)^request .* ran=(cpu|dsp) procedure=%d name=%s " % (procedure, name), out)

    def test_a_quicker_cpu_takes_the_configuration(self):
        """The CPU's first run (37 ms) against the DSP's (69 ms): every later request of that configuration runs on the
        CPU child, and the log gives both measured times once. (36 and 48: at the ratio's bound it still qualifies.)"""
        for cpu_ms, dsp_ms in ((37, 69), (36, 48)):
            with self.subTest(cpu_ms=cpu_ms, dsp_ms=dsp_ms):
                out = self.steady(cpu_ms, dsp_ms)
                self.assertEqual(self.ran_by(out), ["cpu", "dsp", "cpu", "cpu"], out)
                self.assertRegex(out, r" dsp=1/[\d.]+ cpu=3/")
                self.assertEqual(re.findall(r"(?m)^route id=\S+ procedure=1 name=main_ane_16 to=cpu cpu_ms=([\d.]+) dsp_ms=([\d.]+)$", out),
                                 [("%.2f" % cpu_ms, "%.2f" % dsp_ms)], out)
                self.assertRegex(out, r"ran=cpu procedure=1 name=main_ane_16 compute_ms=" + re.escape("%.2f" % cpu_ms) + " ")

    def test_the_dsp_stays_when_it_is_faster(self):
        """The CPU's run (37 ms) is slower than the DSP's (11 ms), and the DSP's build took 200 ms: the warm build is not
        a run, and every request after the first translation stays on the DSP."""
        out = self.steady(37, 11, build_ms=200)
        self.assertEqual(self.ran_by(out), ["cpu", "dsp", "dsp", "dsp"], out)
        self.assertRegex(out, r" dsp=3/[\d.]+ cpu=1/")
        self.assertNotIn("route id=", out)

    def test_a_marginal_difference_keeps_the_dsp(self):
        """Faster by 9 ms (the quarter met); faster by 11 ms with less than a quarter (100 against 111); faster by exactly
        10 ms (30 against 40, not more than 10): the DSP stays."""
        for cpu_ms, dsp_ms in ((20, 29), (100, 111), (30, 40)):
            with self.subTest(cpu_ms=cpu_ms, dsp_ms=dsp_ms):
                out = self.steady(cpu_ms, dsp_ms)
                self.assertEqual(self.ran_by(out), ["cpu", "dsp", "dsp", "dsp"], out)
                self.assertRegex(out, r" dsp=3/[\d.]+ cpu=1/")
                self.assertNotIn("route id=", out)

    def test_without_a_cpu_run_the_dsp_stays(self):
        """A program of one configuration: its requests go to the DSP, so the CPU's time is never measured; the DSP stays
        however slow its run (200 ms, the CPU would say 1 ms)."""
        out = self.steady(1, 200, rounds=3, procedure=0, single=True)
        self.assertEqual(self.ran_by(out, 0, "net"), ["dsp", "dsp", "dsp"], out)
        self.assertRegex(out, r" dsp=3/[\d.]+ cpu=0/")
        self.assertNotIn("route id=", out)

    def test_the_two_executors_can_be_told_apart(self):
        for a, b in zip(self.cpu, self.dsp):
            self.assertNotEqual(a, b)
        self.assertEqual(len(set(self.cpu + self.dsp)), 2 * ROUNDS)

    def test_healthy(self):
        for child in (self.child, self.product):
            where, out = self.serve(child=child)
            self.assertEqual(where, self.ALL_DSP)
            self.assertIn("dsp state=up starts=1 lost=0 builds=1 runs=8 programs=1", out)
            self.assertIn("fallbacks=0", out)
            self.assertRegex(out, r"dsp_bytes=[1-9]\d* dsp_nodes=([1-9]\d*)/\1 ")
            self.assertNotIn("cpu_because", out)
            self.assertEqual(out.count("ran=dsp procedure=0 name=net compute_ms="), 4)          # a line for the first four requests
        _, out = self.serve(child=self.product, NPU_MODEL="slow")                              # each graph takes 0.2 s
        times = re.findall(r"ran=dsp procedure=0 name=net compute_ms=(\S+) total_ms=(\S+)", out)
        self.assertEqual(len(times), 4, out)
        for compute, total in times:
            self.assertTrue(200 <= float(compute) <= float(total), out)
        print("round trip with a small graph:", re.search(r"^rounds (.*)$", out, re.M).group(1))

    def test_mil_program_cache_warm_hit_and_corruption(self):
        """An ML Program's lowered graph and the DSP's compiled plan with packed weights persist: the next helper loads
        both without rebuilding, yields the same digests, and a truncated entry rebuilds cleanly."""
        with tempfile.TemporaryDirectory() as d:
            cid = core.Core.flex_program(self, d, (8,))[0]
            x = [0.25 * (i % 61) - 7 for i in range(8 * 8)]
            env = {"ANECORE_SIM_DSP": self.product, "ANECORE_SIM_ROUNDS": str(ROUNDS), "ANECORE_SIM_SET": "dsp_limit_s=%g" % self.pace.limit(3),
                   "ANECORE_SIM_PATIENCE": "%.0f" % self.pace.wait(120, 6)}
            out = self.sim(d, cid, "ok", x, **env)
            first = self.digests(out)
            self.assertEqual(len(first), ROUNDS, out)
            self.assertIn("graph cache id=%.16s proc=0 miss" % cid, out)
            self.assertIn("dsp cache: miss", out)
            self.assertIn("dsp cache: stored", out)
            cache = Path(d) / "store" / "cache"
            graphs, plans = list(cache.rglob("graph-*.bin")), list(cache.rglob("dsp-*.bin"))
            self.assertEqual((len(graphs), len(plans)), (1, 1))
            # warm hit: neither the lowered graph nor the packed plan is built again; the outputs are the same
            out = self.sim(d, cid, "ok", x, **env)
            self.assertEqual(self.digests(out), first)
            self.assertIn("graph cache id=%.16s proc=0 hit" % cid, out)
            self.assertIn("dsp cache: hit", out)
            # truncated entries: misses, clean rebuilds, identical bytes, then hits again
            for f in graphs + plans:
                data = f.read_bytes()
                f.write_bytes(data[:len(data) // 2])
            out = self.sim(d, cid, "ok", x, **env)
            self.assertEqual(self.digests(out), first)
            self.assertIn("graph cache id=%.16s proc=0 miss" % cid, out)
            self.assertIn("dsp cache: miss", out)
            out = self.sim(d, cid, "ok", x, **env)
            self.assertEqual(self.digests(out), first)
            self.assertIn("dsp cache: hit", out)

    def test_ml_program_graph_cache_version_and_digest(self):
        """A cold ML Program graph and plan are persisted; a warm helper hits both; truncating the graph entry rebuilds
        only it; a changed model.mil is a new digest; another build version evicts the old folder and rebuilds."""
        x = [0.25 * i - 2 for i in range(24)]
        with tempfile.TemporaryDirectory() as d:
            cid, bundle = self.ml_program(d)
            env = {"ANECORE_SIM_DSP": self.product, "ANECORE_SIM_SET": "dsp_limit_s=%g" % self.pace.limit(3),
                   "ANECORE_SIM_PATIENCE": "%.0f" % self.pace.wait(120, 6)}
            out = self.sim(d, cid, "ok", x, **env)
            self.served(d, out, x)
            self.assertIn("graph cache id=%.16s proc=0 miss" % cid, out)
            self.assertIn("dsp cache: miss", out)
            cold = (Path(d) / "out" / "y.f32").read_bytes()
            cache = Path(d) / "store" / "cache"
            graphs, plans = list(cache.rglob("graph-*.bin")), list(cache.rglob("dsp-*.bin"))
            self.assertEqual((len(graphs), len(plans)), (1, 1))
            self.assertRegex(graphs[0].name, r"^graph-[0-9a-f]{64}\.bin$")
            self.assertEqual(list(cache.rglob("*.new")), [])
            # warm hit: neither the graph nor the plan is rebuilt; the output bytes are the same
            out = self.sim(d, cid, "ok", x, **env)
            self.served(d, out, x)
            self.assertIn("graph cache id=%.16s proc=0 hit" % cid, out)
            self.assertIn("dsp cache: hit", out)
            self.assertEqual((Path(d) / "out" / "y.f32").read_bytes(), cold)
            # truncate only the graph entry: the graph is rebuilt, the plan still hits, output unchanged
            data = graphs[0].read_bytes()
            graphs[0].write_bytes(data[:len(data) // 2])
            out = self.sim(d, cid, "ok", x, **env)
            self.served(d, out, x)
            self.assertIn("graph cache id=%.16s proc=0 miss" % cid, out)
            self.assertIn("dsp cache: hit", out)
            self.assertEqual((Path(d) / "out" / "y.f32").read_bytes(), cold)
            # a changed model.mil is a new digest: misses, the new output; the old entries are not used
            milp = bundle / "model.mil"
            milp.write_text(milp.read_text().replace("mul(x = t, y = w)", "add(x = t, y = w)"))
            out = self.sim(d, cid, "ok", x, **env)
            self.assertIn("graph cache id=%.16s proc=0 miss" % cid, out)
            self.assertIn("dsp cache: miss", out)
            self.assertEqual(self.read(d, "y", 24), [v + (3 if i < 12 else 5) for i, v in enumerate(x)])
            # another build version evicts the old folder and starts clean
            out = self.sim(d, cid, "ok", x, ANECORE_SIM_CACHE_VERSION="another-build", **env)
            self.assertIn("graph cache id=%.16s proc=0 miss" % cid, out)
            self.assertIn("dsp cache: miss", out)
            self.assertEqual(len([p for p in cache.iterdir() if p.is_dir()]), 1)
            self.assertEqual(self.read(d, "y", 24), [v + (3 if i < 12 else 5) for i, v in enumerate(x)])
            out = self.sim(d, cid, "ok", x, ANECORE_SIM_CACHE_VERSION="another-build", **env)
            self.assertIn("graph cache id=%.16s proc=0 hit" % cid, out)
            self.assertIn("dsp cache: hit", out)
            # back to the build's version: the other folder was evicted, so a clean miss and rebuild
            out = self.sim(d, cid, "ok", x, **env)
            self.assertIn("graph cache id=%.16s proc=0 miss" % cid, out)
            self.assertIn("dsp cache: miss", out)
            self.assertEqual(len([p for p in cache.iterdir() if p.is_dir()]), 1)
            self.assertEqual(self.read(d, "y", 24), [v + (3 if i < 12 else 5) for i, v in enumerate(x)])

    # ---- the session cannot open

    def test_session_cannot_open(self):
        def case(action):
            return self.serve("open:0:" + action, "dsp.open_limit_s=%g,dsp.retry_s=0.05" % self.pace.limit(0.4), ANECORE_SIM_PAUSE_MS="40", ANECORE_SIM_UP="dsp:state=down")
        actions = ("error", "abort", "exit", "kill", "hang")
        with ThreadPoolExecutor(3) as pool:
            results = list(pool.map(case, actions))
        for action, (where, out) in zip(actions, results):
            with self.subTest(action):
                self.assertEqual(where, self.ALL_CPU)
                self.assertEqual(out.count("dsp down:"), 1, out)            # said once, however often it is tried
                self.assertNotIn("dsp up:", out)
                self.assertIn("fallbacks=0", out)
                self.assertRegex(out, "cpu_because=(injected|the child ended before it was ready|the child was not ready in time)")

    def test_session_opens_later(self):
        where, out = self.serve("open:1:abort", "dsp.retry_s=0.1", once=True, ANECORE_SIM_RECOVER="1", ANECORE_SIM_UP_MS="0")
        self.assertRegex(where, "^c*d{3,}$")                             # how long the CPU is wanted depends on how fast the first create is
        self.assertIn("dsp state=up starts=2 lost=0", out)

    # ---- the translation refuses a unit; the device rejects one

    def test_refused_unit(self):
        where, out = self.serve(graph=refused_unit)
        self.assertEqual(where, self.ALL_CPU)
        self.assertIn("dsp state=up starts=1 lost=0 builds=0 runs=0 programs=0 bytes=0", out)       # no fault of the session
        self.assertIn("cpu_because=not translated: unit out_10: an average without its uneven padding", out)

    def test_library_aborts_in_the_translation(self):
        where, out = self.serve("build:0:abort", "dsp.retry_s=0.05,dsp.hold_s=0.05", ANECORE_SIM_PAUSE_MS="60")
        self.assertEqual(where, self.ALL_CPU)
        self.assertRegex(out, r"dsp down: the child ended( \((signal 6|exit 70)\))?; ")       # how it ended is said when that is known within 20 ms
        where, out = self.serve("build:1:abort", "dsp.retry_s=0.05,dsp.hold_s=0.05", once=True, ANECORE_SIM_RECOVER="2")
        self.assertRegex(where, "^c+d{3,}$")

    # ---- the allocation fails

    def test_allocation_refused(self):
        where, out = self.serve("build:0:nomem")
        self.assertEqual(where, self.ALL_CPU)
        self.assertIn("cpu_because=memory: injected", out)
        self.assertIn("lost=0", out)                                                 # the session stays
        where, out = self.serve("build:1:nomem", "dsp.hold_s=0.2", once=True, ANECORE_SIM_PAUSE_MS="100")
        self.assertRegex(where, "^c+d+$")                                            # and the program is tried again

    def test_allocation_refused_gives_up_the_oldest_program(self):
        where, out = self.serve("build:2:nomem", once=True, ANECORE_SIM_PROGRAMS="2")
        self.assertEqual(where, self.ALL_DSP)
        self.assertRegex(out, r"dsp state=.* builds=[3-9] runs=\d+ programs=2 ")

    # ---- a run fails in the middle, the backend dies, a run never ends

    def test_run_fails(self):
        for action in ("error", "abort", "exit", "kill"):
            with self.subTest(action):
                where, out = self.serve("run:3:" + action, "dsp.retry_s=0.05,dsp.hold_s=0.05", once=True, ANECORE_SIM_RECOVER="4")
                self.assertRegex(where, "^ddc+d{3,}$", out)
                self.assertEqual(len(re.findall(r"(?m)^dsp wake: a call [\d.]+ s after the child went down; it starts again$", out)), 1, out)      # one call
                self.assertRegex(out, r"dsp down: (injected|the child ended)")
                self.assertIn("lost=1", out)
                self.assertIn("fallbacks=1", out)
                where, out = self.serve("run:3:" + action)                           # with the product's delays: the CPU from there on
                self.assertEqual(where, "dd" + "c" * (ROUNDS - 2))
                self.assertRegex(out, "cpu_because=(injected|the child ended)")

    def test_every_run_fails(self):
        where, out = self.serve("run:0:abort", "dsp.retry_s=0.02,dsp.hold_s=0.02", ANECORE_SIM_PAUSE_MS="100")
        self.assertEqual(where, self.ALL_CPU)
        self.assertLess(int(re.search(r"fallbacks=(\d+)", out).group(1)), ROUNDS)    # it is asked less and less often

    def test_time_out(self):
        limit = min(self.pace.limit(0.3), 3)             # a build has three times as long, and at 10 s the child ends by itself
        for point in ("run:3", "build:1"):
            with self.subTest(point):
                where, out = self.serve(point + ":hang", "dsp_limit_s=%g" % limit)
                self.assertEqual(where, "dd" + "c" * (ROUNDS - 2) if point == "run:3" else self.ALL_CPU)
                self.assertIn("no answer in time to a ", out)
                slowest = float(re.search(r"slowest_ms=([\d.]+)", out).group(1))
                # The limit, then the CPU: not the 3 s a child has to leave. Seen by how it ended, if that was known within 20 ms.
                if not re.search(r"dsp down: no answer in time to a \w+ \(signal 9\);", out):
                    self.assertLess(slowest, limit * (1 if point == "run:3" else 3) * 1e3 + 2500)
                self.assertGreater(slowest, limit * 1e3 if point == "run:3" else 0)
                self.assertLess(int(re.search(r"shutdown_ms=(\d+)", out).group(1)), 2500)     # killed at once: not given the 3 s to leave

    def test_child_dies_while_idle(self):
        where, out = self.serve(ANECORE_SIM_KILL_CHILD="dsp:3")
        self.assertEqual(where, "ddd" + "c" * (ROUNDS - 3))
        self.assertRegex(out, r"dsp down: the child ended( \(signal 9\))?; ")
        self.assertIn("fallbacks=0", out)
        where, out = self.serve(settings="dsp.retry_s=0.05", ANECORE_SIM_KILL_CHILD="dsp:3", ANECORE_SIM_RECOVER="4")
        self.assertRegex(where, "^dddc+d{3,}$")

    def test_the_system_sleeps_during_a_run(self):
        """An hour asleep is no hour of work: the run that was in the child's hands is waited for, the child is not lost. The
        clock of the hooked build jumps; the child is stopped meanwhile, so the helper runs first after the wake."""
        exe = str(Path(self.tmp.name) / "hooked_clock")
        hostbuild.build(exe, ("tests/anecore_sim.c",) + hostbuild.CORE, include=("-Dclock_gettime=sim_clock_gettime",))
        self.addCleanup(setattr, self, "exe", self.exe)
        self.exe = exe
        where, out = self.serve(ANECORE_SIM_ASLEEP="dsp:3")
        self.assertIn("sim: asleep with at_work=1 stopped=1", out)
        self.assertEqual(where, "d" * ROUNDS, out)
        self.assertRegex(out, r"(?m)^dsp state=up starts=1 lost=0 builds=1 runs=%d " % ROUNDS)

    def test_children_that_do_not_leave_share_one_limit(self):
        # Two children up, both stopped when the helper ends: 3 s for both together, then they are killed.
        where, out = self.serve("run:3:error", once=True, ANECORE_SIM_STUCK="1")
        stuck, ms = int(re.search(r"sim: stuck children=(\d+)", out).group(1)), int(re.search(r"shutdown_ms=(\d+)", out).group(1))
        self.assertGreaterEqual(stuck, 2, out)
        self.assertTrue(3000 <= ms < 3000 + 1e3 * self.pace.wait(1.5, 0.3), out)
        print("shutdown with %d stuck children: %d ms" % (stuck, ms))

    # ---- the child ends when idle (W-120); a second call wakes it, after a loss one call does

    def test_idle_child_ends_and_a_second_call_starts_it(self):
        # The client is away for 4 s before round 3: after 2.5 s (idle) without a call the child ends, in order. Round 3 is the
        # CPU's and only leaves its time; round 4, within 2.5 s of it, is the CPU's too and starts the child (not after a
        # loss's delays: these are the product's, 30 s retry and 60 s hold), round 5 on are the DSP's again, the program
        # built again. (2.5 s: longer than any create's proof here, which comes between the child's start and its first call.)
        idle_s, late = self.pace.wait(2.5, 0.4), self.pace.wait(0.5, 0.1)
        settings, away, said = "dsp.idle_s=%g" % idle_s, "3:%.0f" % ((idle_s + 3 * late) * 1e3), re.escape("%g" % idle_s)
        where, out = self.serve(settings=settings, ANECORE_SIM_IDLE=away, ANECORE_SIM_RECOVER="4")
        self.assertEqual(where, "dddccddd", out)
        idle = re.findall(r"(?m)^dsp idle: no call for ([\d.]+) s; the child ends, a second call within " + said + " s starts it again$", out)
        self.assertEqual(len(idle), 1, out)
        self.assertLess(float(idle[0]), idle_s + late, out)                                # by the clock, not at the next event
        self.assertEqual(out.count("\ndsp idle call: served elsewhere, the child stays ended until a call within %g s of this one\n" % idle_s), 1, out)
        wake = re.findall(r"(?m)^dsp wake: a second call while idle, ([\d.]+) s after the one before; the child starts again$", out)
        self.assertEqual(len(wake), 1, out)
        self.assertLess(float(wake[0]), idle_s, out)
        self.assertNotIn("dsp down:", out)
        self.assertRegex(out, r"(?m)^request pid=\d+ process=app handle=\S+ id=\S+ ran=cpu procedure=0 name=net compute_ms=\S+ total_ms=\S+ "
                              r"because=idle end: no call for " + said + " s; 1 call since, none within " + said + " s of the one before$")
        self.assertRegex(out, r"(?m)^dsp state=up starts=2 lost=0 builds=2 runs=6 programs=1 .* idle_calls=1 idle_call_age_s=[\d.]+$")
        self.assertIn("fallbacks=0", out)
        took = [float(v) for v in re.findall(r"^took round=\d+ ms=([\d.]+)$", out, re.M)]
        print("idle end: DSP before %.2f ms; on the CPU: the first request that finds the child idle %.2f ms, the second (starts it) %.2f ms; "
              "the next on the DSP (program built again) %.2f ms, then %.2f ms" % tuple(took[2:7]))
        # Without waiting for the child: the requests in its start are the CPU's, each answered once.
        where, out = self.serve(settings=settings, ANECORE_SIM_IDLE=away)
        self.assertRegex(where, "^dddcc+d*$", out)
        took = [float(v) for v in re.findall(r"^took round=\d+ ms=([\d.]+)$", out, re.M)]
        print("idle end, no wait: %s (ms: %s)" % (where, " ".join("%.2f" % v for v in took[3:])))

    def test_a_slow_client_leaves_the_dsp_asleep(self):
        # A request every 2.4 s, idle time 1.5 s: each finds the child idle, none within 1.5 s of the one before; all on the
        # CPU after the first, and the child is never started again. (Round 0 may find it idle already: the create's proof.)
        where, out = self.serve(settings="dsp.idle_s=1.5", ANECORE_SIM_PAUSE_MS="2400")
        self.assertRegex(where, "^d?c+$", out)
        n = where.count("c")
        self.assertRegex(out, r"(?m)^dsp state=idle starts=1 lost=0 .* idle_calls=%d idle_call_age_s=[\d.]+ "
                              r"because=idle end: no call for 1.5 s; %d calls since, none within 1.5 s of the one before$" % (n, n))
        self.assertEqual(len(re.findall(r"(?m)^dsp idle: ", out)), 1, out)
        self.assertEqual(len(re.findall(r"(?m)^dsp idle call: ", out)), 1, out)           # the first after the idle end; the others are counted
        self.assertNotIn("dsp wake:", out)
        self.assertEqual(len(re.findall(r"(?m)^dsp up: ", out)), 1, out)

    def test_after_a_loss_one_call_starts_the_child(self):
        # The failed run of round 2 replaces the child (a loss: the program is held 1 s, longer than the CPU takes for round 2;
        # retry 0.05 s, idle time 2.5 s). The client is away for twice the hold before round 4: no child is started by the
        # clock in that time (one would be up at round 4, as the hold is over). Round 4 finds it down past the hold and the
        # retry: one call (a loss is not a quiet client) starts it, on the CPU; round 5 on are the DSP's. (2.5 s: longer than
        # the create's proof, as in the idle test.)
        hold = self.pace.wait(1, 0.4)
        where, out = self.serve("run:3:error", "dsp.idle_s=%g,dsp.retry_s=0.05,dsp.hold_s=%g" % (2.5 * hold, hold), once=True, ANECORE_SIM_IDLE="4:%.0f" % (2 * hold * 1e3), ANECORE_SIM_RECOVER="5")
        self.assertEqual(where, "ddcccddd", out)
        self.assertRegex(out, r"(?s)\ndsp down: injected(?: \(exit 0\))?; the first call after 0.1 s starts it again"
                              r"(?:(?!\ndsp (?!session|proof)).)*\ndsp wake: a call [\d.]+ s after the child went down; it starts again(?:(?!\ndsp (?!session|proof)).)*\ndsp up: ")
        self.assertGreaterEqual(float(re.search(r"wake: a call ([\d.]+) s", out).group(1)), 2 * hold - 0.1)
        self.assertEqual(out.count("\ndsp wake: "), 1, out)
        self.assertNotIn("dsp idle", out)
        self.assertRegex(out, r"(?m)^dsp state=up starts=2 lost=1 ")
        self.assertIn("fallbacks=1", out)

    def test_a_held_program_starts_nothing(self):
        # After the loss (round 2) the program is held 9 s; round 3 comes after the retry delay (0.3 s) and runs on the CPU
        # without starting the child, as do the rest. (Idle with a held program needs two models: the clients of one share
        # its hold. The same check, aneworker.c wake(), stands before both rules.)
        where, out = self.serve("run:3:error", "dsp.retry_s=0.05,dsp.hold_s=%g" % self.pace.wait(9, 1.5), once=True, ANECORE_SIM_IDLE="3:300")     # idle time: the product's
        self.assertEqual(where, "dd" + "c" * (ROUNDS - 2), out)
        self.assertNotIn("dsp wake:", out)
        self.assertRegex(out, r"(?m)^dsp state=down starts=1 lost=1 .* idle_calls=0 idle_call_age_s=- because=injected(?: \(exit 0\))?$")

    # ---- memory

    def test_eviction(self):
        size = int(re.search(r"dsp_bytes=(\d+)", self.serve()[1]).group(1))
        for settings, held in (("dsp.max_programs=2", 2), ("dsp.budget=%d" % (size * 5 // 2), 2), ("dsp.budget=%d" % (size // 2), 1)):
            with self.subTest(settings):
                where, out = self.serve(settings=settings, ANECORE_SIM_PROGRAMS="4")
                self.assertEqual(where, self.ALL_DSP)
                m = re.search(r"dsp state=.* builds=(\d+) runs=\d+ programs=(\d+) bytes=(\d+)", out)
                self.assertEqual(int(m.group(2)), held)
                self.assertEqual(int(m.group(3)), held * size)
                self.assertGreaterEqual(int(m.group(1)), 4 + ROUNDS - held)          # rounds take turns: the next program is always the one given up
        where, out = self.serve(ANECORE_SIM_PROGRAMS="4")
        self.assertEqual(where, self.ALL_DSP)
        self.assertRegex(out, r"dsp state=.* builds=4 runs=\d+ programs=4 ")

    def test_unused_program_gives_its_memory_back(self):
        where, out = self.serve(settings="dsp.release_s=0.03", ANECORE_SIM_PAUSE_MS="80")
        self.assertEqual(where, self.ALL_DSP)
        self.assertGreaterEqual(int(re.search(r"dsp state=.* builds=(\d+)", out).group(1)), ROUNDS - 1)

    # ---- two clients

    def test_two_clients(self):
        where, out = self.serve(ANECORE_SIM_PROGRAMS="2")
        self.assertEqual(where, self.ALL_DSP)
        self.assertRegex(out, r"dsp state=.* builds=2 runs=\d+ programs=2 ")
        # The child dies under one client's request: that one and the other client's next are both answered.
        where, out = self.serve("run:4:abort", ANECORE_SIM_PROGRAMS="2")
        self.assertEqual(where, "ddd" + "c" * (ROUNDS - 3))
        where, out = self.serve("run:4:abort", "dsp.retry_s=0.05,dsp.hold_s=0.05", once=True, ANECORE_SIM_PROGRAMS="2", ANECORE_SIM_RECOVER="4")
        self.assertRegex(where, "^dddc+d{3,}$")
        self.assertIn("programs=2", out)

    # ---- files that are not there

    def test_missing_child(self):
        where, out = self.serve(child="/nonexistent/piano-ane-dsp")
        self.assertEqual(where, self.ALL_CPU)
        self.assertEqual(out.count("dsp off: no child"), 1)
        self.assertIn("dsp state=off starts=0", out)

    # ---- the tablet's side: no library, no driver, another skeleton, a DSP that computes wrong or dies

    def test_the_dsp_does_not_open(self):
        cases = {"nofile": "libpiano_npu_skel.so did not open: ", "nodriver": "libpiano_npu_skel.so did not open: ", "version": "not the version this was built with",
                 "novtcm": "no matrix unit or no memory for it", "nohmx": "no matrix unit or no memory for it"}
        with ThreadPoolExecutor(3) as pool:
            results = list(pool.map(lambda m: self.serve(child=self.product, NPU_MODEL=m, ANECORE_SIM_UP="dsp:state=down"), cases))
        for (model, why), (where, out) in zip(cases.items(), results):
            with self.subTest(model):
                self.assertEqual(where, self.ALL_CPU)
                self.assertRegex(out, "dsp down: .*" + re.escape(why))
                self.assertNotIn("dsp proof: ", out)

    def test_probe_by_hand(self):
        for model, status, said in (("", 0, r"\Askeleton 0x10017/.*\npass 1 of 4 .*\npass 2 of 4 .*\npass 3 of 4 .*\npass 4 of 4 .*\nPASS\n\Z"), ("nofile", 1, r"\AFAIL: libpiano_npu_skel.so did not open"),
                                    ("wrong@2", 1, r"(?s)\Askeleton .*\nFAIL: pass 2 of 4")):
            with self.subTest(model):
                r = subprocess.run([self.product, "--probe"], capture_output=True, text=True, env=dict(os.environ, NPU_MODEL=model, ASAN_OPTIONS="detect_leaks=0"))
                self.assertEqual(r.returncode, status, r.stdout + r.stderr)
                self.assertRegex(r.stdout, said)

    def test_the_dsp_fails_the_proof(self):
        # The proof's four programs are the session's first graphs: 1 to 4.
        cases = {"wrong": "differs", "wrong@2": "differs", "wrong@3": "differs", "wrong@4": "differs", "fail@2": "the DSP call ended with|refuses", "abort@1": "the DSP call ended with", "abort@3": "the DSP call ended with"}
        with ThreadPoolExecutor(3) as pool:
            results = list(pool.map(lambda m: self.serve(child=self.product, NPU_MODEL=m, ANECORE_SIM_UP="dsp:state=down"), cases))
        for (model, why), (where, out) in zip(cases.items(), results):
            with self.subTest(model):
                self.assertEqual(where, self.ALL_CPU)
                self.assertRegex(out, r"dsp down: pass \d of 4 .*(%s)" % why)
                self.assertNotIn("dsp up:", out)

    def test_a_program_the_dsp_computes_wrong_is_refused(self):
        # Good at the proof, wrong from the program's own first run on: the check at the build finds it; no reply is wrong.
        where, out = self.serve(child=self.product, NPU_MODEL="wrong@5")
        self.assertEqual(where, self.ALL_CPU)
        self.assertIn("dsp up:", out)
        self.assertRegex(out, r"cpu_because=not translated: output \d differs from the CPU's by")

    def test_the_dsp_dies_during_requests(self):
        # Graphs 1 to 4 are the proof, 5 is the program's check, 6 and 7 are rounds; the DSP process dies in the 8th.
        where, out = self.serve(child=self.product, NPU_MODEL="abort@8")
        self.assertEqual(where, "dd" + "c" * (ROUNDS - 2))
        self.assertIn("lost=1", out)

    def test_a_child_that_cannot_start(self):
        # A child whose own dynamic libraries are missing ends before main; false(1) stands for it (no crash report).
        where, out = self.serve(child="/usr/bin/false", ANECORE_SIM_UP="dsp:state=down")
        self.assertEqual(where, self.ALL_CPU)
        self.assertIn("dsp down: the child ended before it was ready", out)


def load_tests(loader, tests, pattern):
    """ANEDSP_PART=2/3: every third case, from the second on (run-anehelper-host.sh runs the parts side by side)."""
    part, parts = (int(v) for v in os.environ.get("ANEDSP_PART", "1/1").split("/"))
    return unittest.TestSuite([t for suite in tests for t in suite][part - 1::parts])


def floats(path):
    a = array("f")
    a.frombytes(path.read_bytes())
    return a


GRAPHS = Path(os.environ.get("ANEDSP_GRAPHS", "/nonexistent"))


@unittest.skipUnless((GRAPHS / "store").is_dir(), "ANEDSP_GRAPHS names no simulator folder")
class RealGraphs(unittest.TestCase):
    """Optimized builds without sanitizers: the graphs are large. The synthetic cases above are the ones for memory errors."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        t = Path(cls.tmp.name)
        cls.exe, cls.child = str(t / "sim"), str(t / "child")
        hostbuild.build(cls.exe, ("tests/anecore_sim.c",) + hostbuild.CORE, mode=hostbuild.FAST)
        hostbuild.build(t / "piano-ane-cpu", hostbuild.CPU_CHILD, mode=hostbuild.FAST)
        hostbuild.build(cls.child, hostbuild.DSP_CHILD, mode=hostbuild.FAST, include=hostbuild.INJECT + ("-DPIANO_ANE_DSP_WORK_SECONDS=200",))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_one(self, entry, inputs, out, inject=None, settings="dsp_limit_s=150", **env):
        out.mkdir(exist_ok=True)
        e = dict(os.environ, ANECORE_SIM_ROUNDS="3", ANECORE_SIM_PATIENCE="600", **env)
        if inject is not None:
            e.update(ANECORE_SIM_DSP=self.child, ANE_DSP_INJECT=inject, ANECORE_SIM_SET=settings)
        r = subprocess.run([self.exe, str(GRAPHS / "aned"), str(GRAPHS / "store"), entry, str(out), "ok", *map(str, inputs)], capture_output=True, text=True, env=e)
        self.assertEqual(r.returncode, 0, r.stdout[-1500:] + r.stderr[-1500:])
        digests = re.findall(r"^round=\d client=0 status=0x0 outputs=([0-9a-f]{16})$", r.stdout, re.M)
        self.assertEqual(len(digests), 3, r.stdout[-3000:])
        self.assertTrue(r.stdout.rstrip().endswith(CLEAN), r.stdout[-600:])
        self.assertIn("surfaces still_mapped=0", r.stdout)
        return digests, r.stdout

    def test_graphs(self):
        t = Path(self.tmp.name)
        have, todo = {f.stem: f for f in GRAPHS.glob("*.f32")}, []
        for d in sorted((GRAPHS / "store").iterdir()):
            if (d / "net.plist").is_file():
                p = plistlib.loads((d / "net.plist").read_bytes())
                todo.append((d.name, p[p["Networks"][0]]))
        made = {o.split("@")[0] for _, n in todo for o in n["Outputs"]}
        while todo:
            # a graph whose inputs do not wait for another graph's output
            entry, net = next(((e, n) for e, n in todo if all(i in have or i not in made for i in n["Inputs"])), todo[0])
            todo = [x for x in todo if x[0] != entry]
            name, names = entry[65:73], sorted(net["Inputs"], key=str.encode)                # the program's own order
            for i in names:
                if i not in have:
                    q = net[i]
                    count = q["InputChannels"] * q["InputHeight"] * q["InputWidth"]
                    have[i] = t / (name + "-" + i.replace("/", "_") + ".f32")
                    have[i].write_bytes(struct.pack("<%df" % count, *(((k * 7919) % 1009) / 1009 for k in range(count))))
            inputs = [have[i] for i in names]
            with self.subTest(name):
                cpu, _ = self.run_one(entry, inputs, t / (name + "-cpu"))
                dsp, said = self.run_one(entry, inputs, t / (name + "-dsp"), "")
                self.assertRegex(said, r"ran=dsp dsp=3/\S+ cpu=0/")
                limit = max(8, 6 * float(re.search(r"slowest_ms=(\S+)", said).group(1)) / 1e3)
                nodes = re.search(r"dsp_nodes=\S+", said).group(0)
                worst = 1.0
                for o in net["Outputs"]:
                    plain = o.split("@")[0].replace("/", "_") + ".f32"
                    a, b = (floats(t / (name + s) / plain) for s in ("-cpu", "-dsp"))
                    worst = min(worst, 1.0 if a == b else reference.cosine(a, b))
                    have.setdefault(o.split("@")[0], t / (name + "-cpu") / plain)
                self.assertGreaterEqual(worst, 0.995)

                def fail(case):
                    inject, limit = case
                    return inject, *self.run_one(entry, inputs, t / (name + "-" + inject.replace(":", "")), inject, "dsp_limit_s=%d" % limit, ANECORE_SIM_UP_MS="2000")
                cases = [("run:2:error", 150), ("run:2:abort", 150), ("run:2:kill", 150), ("run:2:hang", limit), ("build:1:abort", 150), ("build:0:nomem", 150), ("open:0:abort", 150)]
                with ThreadPoolExecutor(3) as pool:
                    for inject, got, said in pool.map(fail, cases):
                        self.assertEqual(got, ([dsp[0]] if inject.startswith("run") else [cpu[0]]) + cpu[1:], inject + said[-2500:])
                        # by the counters too: a graph with one small output can give the same bytes on both
                        self.assertRegex(said, r"dsp=1/\S+ cpu=2/\S+ fallbacks=1 " if inject.startswith("run") else r"dsp=0/\S+ cpu=3/\S+ fallbacks=[01] ")
                print("%s: %d units, %d outputs, lowest cosine %.6f, %s; seven failures answered with the CPU's bytes%s" %
                      (name, len(net["Units"]), len(net["Outputs"]), worst, nodes, "" if cpu[0] != dsp[0] else " (the DSP path gives the same bytes)"))


if __name__ == "__main__":
    unittest.main()
