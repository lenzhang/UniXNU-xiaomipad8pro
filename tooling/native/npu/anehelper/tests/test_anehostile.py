#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Files, clients and children that mean harm, through the whole helper (ASan + UBSan). A client chooses the names, the
sizes and the kinds of its files, and what a runtime makes of them runs in a child that may then say anything: none of it
may stop the helper, be taken for the helper's own notes, or reach another client. Limits go by the pace of this Mac
(hostpace.py)."""
import contextlib
import itertools
import os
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
from test_anegraph_c import half_bits, unit

X = [0.25 * i - 2 for i in range(24)]
REFUSED = "create status=0xe00002c7 handle=0"


def fnv_twins(count, bits=19):
    """So many names of six letters whose FNV-1a hashes end in the same bits: a table that takes its slots from them puts
    all on one. A step of that hash can be undone, so the names are met from both ends."""
    letters, mask, prime = b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", (1 << bits) - 1, 16777619
    back, ends = pow(prime, -1, 1 << bits), {}
    for a, b, c in itertools.product(letters, repeat=3):
        h = 0
        for ch in (c, b, a):
            h = (h * back & mask) ^ ch
        ends.setdefault(h, []).append(bytes((a, b, c)))
    out = []
    for start in itertools.product(letters, repeat=3):
        h = 2166136261
        for ch in start:
            h = (h ^ ch) * prime & mask
        out += [(bytes(start) + e).decode() for e in ends.get(h, ())]
        if len(out) >= count:
            return out[:count]
    raise AssertionError("too few names")


def names(count):
    """As many ordinary ones."""
    return ["v%05d" % i for i in range(count)]


@contextlib.contextmanager
def disk_image(files):
    """A read-only disk image with these files, mounted; yields the image's file and the mount point."""
    with tempfile.TemporaryDirectory() as d:
        d = Path(d).resolve()
        for name, data in files.items():
            (d / "content" / name).parent.mkdir(parents=True, exist_ok=True)
            (d / "content" / name).write_bytes(data)
            os.chmod(d / "content" / name, 0o644)
        (d / "mount").mkdir()
        tool = lambda *a: subprocess.run(["hdiutil", *map(str, a)], check=True, capture_output=True)  # noqa: E731
        tool("create", "-quiet", "-layout", "NONE", "-fs", "HFS+", "-srcfolder", d / "content", "-format", "UDRO", d / "image.dmg")
        tool("attach", "-quiet", "-readonly", "-nobrowse", "-noautofsck", "-noverify", "-mountpoint", d / "mount", d / "image.dmg")
        try:
            yield d / "image.dmg", d / "mount"
        finally:
            tool("detach", "-quiet", "-force", d / "mount")


class Hostile(unittest.TestCase):
    layout, read, ml_program, served = core.Core.layout, core.Core.read, core.Core.ml_program, core.Core.served
    convolution, pixels = core.Core.convolution, core.Core.pixels
    E5, SHAPE, KERNEL = core.Core.E5, core.Core.SHAPE, core.Core.KERNEL

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = str(Path(cls.tmp.name) / "anecore_sim")
        hostbuild.build(cls.exe, ("tests/anecore_sim.c",) + hostbuild.CORE)
        hostbuild.build(Path(cls.tmp.name) / "piano-ane-cpu", hostbuild.CPU_CHILD, include=hostbuild.INJECT)
        cls.pace = cls.measure()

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

    def sim(self, root, cid, case="ok", x=None, limit=300, **env):
        """The simulator's whole output. It has to end by itself; limit only ends a test that found a stall."""
        root = Path(root)
        args = [self.exe, str(root / "aned"), str(root / "store"), cid, str(root / "out"), case]
        for i, v in enumerate(() if x is None else x if isinstance(x, tuple) else (x,)):
            (root / ("%d.f32" % i)).write_bytes(struct.pack("<%df" % len(v), *v))
            args.append(str(root / ("%d.f32" % i)))
        try:
            r = subprocess.run(args, capture_output=True, text=True, timeout=self.pace.wait(limit, 4) if hasattr(self, "pace") else limit, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0", **env))
        except subprocess.TimeoutExpired:
            self.fail("the helper does not come back")
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        return r.stdout

    def name_weights(self, bundle, name, head=None):
        """The model's weight file under another name, with other bytes in its header."""
        old, new = bundle / "weights" / "weight.bin", bundle / name
        new.parent.mkdir(parents=True, exist_ok=True)
        data = old.read_bytes()
        old.unlink()
        new.write_bytes((head + data[len(head):]) if head else data)
        text = (bundle / "model.mil").read_text()
        (bundle / "model.mil").write_text(text.replace("weights/weight.bin", name))

    # ---- names

    # A weight file whose header is also the helper's note "ran 1 procedure, in 999999 s, with one output of 1 x 2 x 3 x 4".
    FORGED = b"ran1\2\0\0\0\n999999 1\n1 2 3 4\n"

    def test_a_weight_file_is_not_the_helpers_note(self):
        for name in ("proof", "PROOF"):
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                cid, bundle = self.ml_program(d)
                self.name_weights(bundle, name, self.FORGED)
                self.assertIn(REFUSED, self.sim(d, cid, ANE_CPU_INJECT="prove:0:abort"))
                # Nothing is known about this network, so the next helper has to find out.
                out = self.sim(d, cid, x=X)
                self.assertRegex(out, r"(?m)^cpu-proof state=\w+ starts=1 lost=0 builds=1 ")
                self.served(d, out, X)
                # And with the proof of the first one still at work the second one is not served either.
                with tempfile.TemporaryDirectory() as e:
                    cid, bundle = self.ml_program(e)
                    self.name_weights(bundle, name, self.FORGED)
                    out = self.sim(e, cid, ANE_CPU_INJECT="prove:0:hang", ANECORE_SIM_SET="proof_limit_s=%g" % self.pace.wait(1, 0.4), ANECORE_SIM_BURST="1", ANECORE_SIM_PROGRAMS="2")
                    self.assertEqual(out.count(REFUSED), 2, out)

    def test_any_name_of_a_weight_file_is_served(self):
        """A model may call its weights whatever it likes: right values, from the runtime's first answer and from the kept one."""
        for name in ("proof", "Proof", "cache", "cache/w.bin", "net", "net/proof", "mil-source"):
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                cid, bundle = self.ml_program(d)
                self.name_weights(bundle, name)
                for _ in range(2):
                    self.served(d, self.sim(d, cid, x=X), X)

    def test_a_file_a_graph_names_is_not_the_helpers(self):
        """The compiler's input may name a weight file anywhere: called like one of the store's own files it is still that file."""
        x = [float((7 * i) % 256) for i in range(48)]
        want = [v * f + b for (k, f, b) in ((2, 0.5, 10), (1, 0.25, 20), (0, 2, 30)) for v in x[12 * k:12 * k + 12]]
        for name in ("net.plist", "mil-source", "net.additional.weights.old"):
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                (Path(d) / "client").mkdir()
                cid = self.layout(d, network=core.two_outputs(shape=(1, 3, 3, 4)), extra=lambda net: self.pixels(net, Path(d) / "client" / name))
                for _ in range(2):
                    self.assertIn("request status=0x0", self.sim(d, cid, x=x))
                    self.assertEqual(self.read(d, "out_9", 36), [core.f16(v * 2) for v in want])
                kept = sorted(q.name for q in (Path(d) / "store" / cid).iterdir())
                self.assertEqual([q for q in kept if not re.fullmatch("weights-[0-9A-F]{40}", q)], ["net.additional.weights", "net.plist"])

    # ---- kinds of files

    def test_a_pipe_in_the_place_of_a_file(self):
        """Opened and never written to, a pipe would hold whoever reads it for ever."""
        x = [1.0] * 48
        with tempfile.TemporaryDirectory() as d:
            w = Path(d) / "m.weights"
            cid = self.layout(d, network=core.two_outputs(shape=(1, 3, 3, 4)), extra=lambda net: self.pixels(net, w))
            w.unlink()                                                      # after the compiler had read it
            os.mkfifo(w)
            os.chmod(w, 0o644)
            out = self.sim(d, cid, x=x, limit=60)
            self.assertIn("reason=input x: colour matrix not readable", out)
        for name in ("net", "shape", "weights"):
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                cid = self.layout(d, network=self.convolution())
                f = Path(d) / "models" / "two.mlmodelc" / ("model.espresso." + name)
                f.unlink()
                os.mkfifo(f)
                self.assertIn(REFUSED, self.sim(d, cid, limit=60))
        for name in ("model.mil", "weights/weight.bin"):
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                cid, bundle = self.ml_program(d)
                (bundle / name).unlink()
                os.mkfifo(bundle / name)
                self.assertIn(REFUSED, self.sim(d, cid, limit=60))

    def test_a_file_that_cannot_be_removed(self):
        """A client's file flags must not come with the copy: the store could not be cleaned."""
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, network=self.convolution())
            f = Path(d) / "models" / "two.mlmodelc" / "model.espresso.weights"
            os.chflags(f, 2)                                                # UF_IMMUTABLE
            try:
                self.assertIn("request status=0x0", self.sim(d, cid, x=[1.0] * 24))
                self.assertEqual({q.stat().st_flags for q in (Path(d) / "store").rglob("*")}, {0})
            finally:
                os.chflags(f, 0)

    # ---- work that a file makes

    def cost(self, root, cid, **env):
        """The simulator's output, the seconds of processor time it took with its children, and the most memory one of them had."""
        root = Path(root)
        with open(root / "log", "w+") as log:
            p = subprocess.Popen([self.exe, str(root / "aned"), str(root / "store"), cid, str(root / "out"), "ok"], stdout=log, stderr=log, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0", **env))
            _, status, used = os.wait4(p.pid, 0)
            p.returncode = os.waitstatus_to_exitcode(status)
            log.seek(0)
            out = log.read()
        self.assertEqual(p.returncode, 0, out[-3000:])
        return out, used.ru_utime + used.ru_stime, used.ru_maxrss

    MANY = 40000

    def compare(self, one):
        """one(names) is the output and the cost with so many names: chosen ones may cost no more than ordinary ones."""
        easy, hard = one(names(self.MANY)), one(fnv_twins(self.MANY))
        for out, _, _ in (easy, hard):
            self.assertIn("request status=0x0", out)
        self.assertLess(hard[1], 3 * easy[1] + 1)

    def test_names_that_share_a_hash(self):
        def older(chosen):
            with tempfile.TemporaryDirectory() as d:
                net = core.two_outputs()
                net.layers += [{"type": "activation", "top": n, "bottom": "x"} for n in chosen]             # not between the program's tensors: the runtime never sees them
                return self.cost(d, self.layout(d, network=net))

        def program(chosen):
            with tempfile.TemporaryDirectory() as d:
                cid, bundle = self.ml_program(d)
                text = (bundle / "model.mil").read_text()
                at = text.index("            tensor<fp16")
                more = "".join('            tensor<fp16, []> %s = const()[val = tensor<fp16, []>(1)];\n' % n for n in chosen)
                (bundle / "model.mil").write_text(text[:at] + more + text[at:])
                return self.cost(d, cid)
        for one in (older, program):
            with self.subTest(one.__name__):
                self.compare(one)

    def test_a_graph_of_many_units(self):
        """Our own reading, for the DSP: every unit looks up its input, the last one before it or the first of all."""
        def chain(first):
            def extra(net):
                for i in range(self.MANY):
                    net.add("u%d" % i, unit("GOC", "x" if first or not i else "u%d" % (i - 1), {"BiasScalar": 0}, OutputChannels=2))
            with tempfile.TemporaryDirectory() as d:
                return self.cost(d, self.layout(d, extra=extra), ANECORE_SIM_DSP="/usr/bin/false", ANECORE_SIM_UP_MS="0")
        easy, hard = chain(False), chain(True)
        for out, _, _ in (easy, hard):
            self.assertIn("request status=0x0", out)
            self.assertNotIn("not translated", out)
        self.assertLess(hard[1], 3 * easy[1] + 1)

    def test_a_configuration_named_again_and_again(self):
        """Each time would write the shapes of all the program's inputs: a small file that fills the memory."""
        ports = ["in_%03d" % i for i in range(200)]
        with tempfile.TemporaryDirectory() as d:
            def extra(net):
                net.net["Inputs"] = ports
                for n in ports:
                    net.net[n] = dict(net.net["x"])
                net.procedures = [{"Name": "0@" + k, "OperationList": [{"Name": "net", "Operation": "net"}],
                                   "InputList": [{"BatchSize": 1, "InputName": n, "InputNameUnescaped": n, "InputChannels": 2, "InputHeight": 3, "InputWidth": 4, "InputInterleave": 1, "InputType": "Float16",
                                                  "InputRowStride": 64, "InputPlaneStride": 192} for n in ports],
                                   "OutputList": [{"OutputName": "out_9@output", "OutputNameUnescaped": "out_9", "OutputInterleave": 1, "OutputType": "Float16", "OutputRowStride": 64, "OutputPlaneStride": 192}]}
                                  for k in ("default", "wide")]
            net = core.Espresso([dict(core.scalar("*", "x", "out_9", 1.0), bottom=",".join(ports))], {n: (1, 2, 3, 4) for n in ports + ["out_9"]}, configurations={"wide": {}})
            cid = self.layout(d, network=net, extra=extra)
            f = Path(d) / "models" / "two.mlmodelc" / "model.espresso.net"
            text = f.read_text()
            at = text.index('"wide"')
            f.write_text(text[:at] + '"wide":{},' * 15000 + text[at:])
            out, _, memory = self.cost(d, cid)
            self.assertIn("reason=the network has the configuration wide twice", out)
            self.assertLess(memory, 400 << 20)

    def test_shared_memory_names_that_are_taken(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertIn("request status=0x0", self.sim(d, self.layout(d), x=X, ANECORE_SIM_TAKE_NAMES="1"))

    def hooked(self):
        """The simulator with the calls that a test wants to hold up or to foresee under its own names."""
        exe = Path(self.tmp.name) / "hooked"
        if not exe.is_file():
            hostbuild.build(exe, ("tests/anecore_sim.c",) + hostbuild.CORE, include=("-Dopenat=sim_openat", "-Darc4random_buf=sim_random"))
        return str(exe)

    def test_a_shared_memory_name_that_exists_is_not_the_last_word(self):
        self.exe = self.hooked()
        with tempfile.TemporaryDirectory() as d:
            self.assertIn("request status=0x0", self.sim(d, self.layout(d), x=X, ANECORE_SIM_TAKE_NAMES="1", ANECORE_SIM_SAME_RANDOM="3"))

    # ---- a file that takes its time

    def test_a_slow_file_holds_up_its_own_create_only(self):
        """The reader of a client's file waits until everyone else has been served, however many clients do that."""
        self.exe = self.hooked()
        for slow in (1, 3):
            with self.subTest(slow), tempfile.TemporaryDirectory() as d:
                ids = [self.layout(d, model="slow%d.mlmodelc" % i, network=core.two_outputs(scale=2.0 + i)) for i in range(slow)] + [self.layout(d, network=core.two_outputs(scale=9.0))]
                out = self.sim(d, ",".join(ids), x=X, ANECORE_SIM_BURST="1", ANECORE_SIM_SLOW="slow/model.espresso.net", ANECORE_SIM_ROUNDS="1")
                self.assertNotIn("the service loop waits", out)
                self.assertIn("sim: 1 answered while %d wait for a file" % slow, out)
                self.assertGreaterEqual(len(re.findall(r"create status=0x0 .* extended=[1-9]", out)), slow, out)        # they were told to go on waiting
                self.assertEqual(out.count("request status=0x0"), slow + 1)
                for i in range(slow + 1):
                    self.assertEqual(self.read(d, "%d-out_9" % i, 24), [core.f16(v * (9.0 if i == slow else 2.0 + i)) for v in X])

    # ---- the disk

    def test_the_store_does_not_grow_without_end(self):
        """A megabyte of weights in each network, a limit of three and a half: the oldest go while the helper runs."""
        def model(d, i):
            net = self.convolution()
            net.blobs = (self.KERNEL[:16], bytes([i]) * (1 << 20))
            return self.layout(d, model="m%d.mlmodelc" % i, network=net)
        folders = lambda d: sorted((Path(d) / "store" / "run").iterdir(), key=lambda q: q.stat().st_mtime_ns)  # noqa: E731
        with tempfile.TemporaryDirectory() as d:
            ids = [model(d, i) for i in range(6)]
            out = self.sim(d, ",".join(ids), ANECORE_SIM_FORGET="1", ANECORE_SIM_SET="store_limit=3500000")
            self.assertEqual(out.count("create status=0x0"), 6)
            left = folders(d)
            self.assertEqual(len(left), 3, left)
            self.assertEqual({q.name for q in (Path(d) / "store").iterdir()} - set(ids), {"run", "cache"})            # no leftovers
            self.assertEqual([bytes([i]) in (q / "net" / "model.espresso.weights").read_bytes()[-1:] for i, q in zip((3, 4, 5), left)], [True] * 3)
            # What went is made again when it is asked for, and what is used is not the oldest any more.
            out = self.sim(d, ids[3] + "," + ids[0], ANECORE_SIM_FORGET="1", ANECORE_SIM_SET="store_limit=3500000")
            self.assertRegex(out, r"cpu-proof state=\w+ starts=\d+ lost=0 builds=1 ")
            self.assertEqual([(q / "net" / "model.espresso.weights").read_bytes()[-1] for q in folders(d)], [5, 3, 0])

    def test_what_is_in_use_stays_in_the_store(self):
        with tempfile.TemporaryDirectory() as d:
            ids = [self.layout(d, model="m%d.mlmodelc" % i, network=core.two_outputs(scale=2.0 + i)) for i in range(4)]
            # One program at a time in the child: each request builds its program from the folder again.
            out = self.sim(d, ",".join(ids), x=X, ANECORE_SIM_SET="store_limit=1,cpu.max_programs=1", ANECORE_SIM_ROUNDS="12")
            self.assertEqual(out.count("request status=0x0"), 12)
            self.assertIn("lost=0 builds=1", out)
            for i in range(4):
                self.assertEqual(self.read(d, "%d-out_9" % i, 24), [core.f16(core.f16(v * (1 + (8 + i) / 8)) * (2.0 + i)) for v in X])

    # ---- one client's program, another's trouble

    def test_a_program_that_does_not_fit_its_network(self):
        """Two programs of one network. The stated rows of one are too short for its output: that is this program's fault
        alone, whichever of them comes first, and in the helper's next life too."""
        def short(net):
            net.net["out_9@output"].update({"OutputRowStride": 4})
        for first in ("right", "wrong"):
            with self.subTest(first), tempfile.TemporaryDirectory() as d:
                right, wrong = self.layout(d), self.layout(d, key=core.KEY + " ", extra=short)
                order = (right, wrong, right, wrong, right) if first == "right" else (wrong, right, wrong)
                for cid in order:
                    out = self.sim(d, cid, x=X)
                    if cid == right:
                        self.assertIn("request status=0x0", out, out)
                    else:
                        self.assertRegex(out, "reason=.*output out_9@output: shape 1 x 2 x 3 x 4 does not fit the stated surface")
                out = self.sim(d, wrong + "," + right, ANECORE_SIM_BURST="1")
                self.assertEqual((out.count(REFUSED), out.count("create status=0x0 handle=set")), (1, 1), out)

    # ---- a child that says anything

    def short(self):
        return {"ANECORE_SIM_SET": "cpu_limit_s=%g" % self.pace.limit(0.3), "ANECORE_SIM_PATIENCE": "%.0f" % self.pace.wait(60, 4)}

    def test_time_as_a_child_tells_it(self):
        """A run is given 20 times what the first one took, by the helper's clock: a child cannot buy time with a number."""
        liar = str(Path(self.tmp.name) / "liar")
        hostbuild.build(liar, ("tests/anechild_liar.c",))
        for says in ("99999", "1e8"):
            with self.subTest(says), tempfile.TemporaryDirectory() as d:
                out = self.sim(d, self.layout(d), x=X, ANECORE_SIM_CPU=liar, LIAR_SECONDS=says, **self.short())
                self.assertIn("run again alone: no answer in time to a run", out)
                self.assertIn("request status=0xe00002c9", out)
        for says in ("nan", "-nan", "-1", "inf", "1e300"):
            with self.subTest(says), tempfile.TemporaryDirectory() as d:
                out = self.sim(d, self.layout(d), x=X, ANECORE_SIM_CPU=liar, LIAR_SECONDS=says, **self.short())
                self.assertIn(REFUSED, out)
                self.assertIn("reason=the system runtime: an answer that is not understood", out)

    def test_a_failed_run_of_an_answered_call_goes_by_its_message(self):
        """A call the kext answered (it names shared events): a run that fails after it started is reported by the completion
        message (state not done, the status as its result), never by an error Complete, which would end the call without one."""
        liar = str(Path(self.tmp.name) / "liar")
        hostbuild.build(liar, ("tests/anechild_liar.c",))
        with tempfile.TemporaryDirectory() as d:
            out = self.sim(d, self.layout(d), "events-answered", x=X, ANECORE_SIM_CPU=liar, LIAR_SECONDS="99999", **self.short())
            self.assertIn("run again alone: no answer in time to a run", out)
            self.assertIn("request status=0x0 reply=0 completes=1 message=1 target=1 transaction=1 handle=1 state=0 event=0 result=0xe00002c9 list_reads=0\n"
                          "failure message set=1 result=0xe00002c9 target=1 transaction=1 handle=1 state=0", out)

    # ---- the helper stops

    def test_the_helper_stops_with_programs_at_work(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d)
            for programs, at_work in ((1, 1), (3, 3), (6, 3)):
                out = self.sim(d, cid, x=X, ANE_CPU_INJECT="run:0:hang", ANECORE_SIM_PROGRAMS=str(programs), ANECORE_SIM_BURST="1", ANECORE_SIM_LEAVE=str(at_work))
                self.assertIn("leaves with at_work=%d" % at_work, out)
                self.assertEqual(out.count("left with status=0xe00002c9 completes=1"), programs, out)
                self.assertTrue(out.rstrip().endswith("left descriptors=0 shared_mappings=0 children=0"), out[-600:])

    # ---- a volume that is a client's

    def test_a_model_on_a_disk_image(self):
        """Read-only does not mean that its bytes stay: a client can change or cut the image's file. So the weights are copied."""
        with tempfile.TemporaryDirectory() as made:
            self.convolution().write(Path(made))
            files = {"two.mlmodelc/" + q.name: q.read_bytes() for q in Path(made).iterdir()}
        with disk_image(files) as (_, volume), tempfile.TemporaryDirectory() as d:
            d = Path(d)
            (d / "models").symlink_to(volume)
            net = self.convolution()
            net.write = lambda *a: None                                     # it is there
            cid = self.layout(d, network=net, model="two.mlmodelc", src_text=str(volume / "two.mlmodelc"), source=str(volume / "two.mlmodelc"))
            out = self.sim(d, cid, x=[1.0] * 24)
            self.assertEqual([q for q in (d / "store").rglob("*") if q.is_symlink()], [])
            self.assertIn("request status=0x0", out, out)
            self.assertEqual(self.read(d, "out_9", 24), [3.0] * 12 + [5.0] * 12)

    def test_a_graphs_weights_on_a_disk_image(self):
        """What the compiler's input names is mapped in the helper, for the DSP: a mapping of a volume that its owner can
        detach by force ends the process at the next touch. The copy is all that is used, with the volume there and gone."""
        far = 2 << 20
        with tempfile.TemporaryDirectory() as d:
            with disk_image({"w.bin": bytes(far) + struct.pack("<4e", 1, 2, 3, 4)}) as (_, volume):
                def extra(net):
                    net.net["Weights"] = [str(volume / "w.bin"), "net.additional.weights"]
                    net.net["out_9"] = dict(unit("Conv", "x", {"KernelWidth": 1, "KernelHeight": 1, "KernelIndex": 0, "KernelOffset": far, "KernelType": "Float16", "KernelMode": "Dense",
                                                               "Type": "Conv", "KernelGroupReuse": False}, OutputChannels=2), Name="out_9", UnescapedName="out_9")
                cid = self.layout(d, extra=extra)
                no_dsp = {"ANECORE_SIM_DSP": "/usr/bin/false", "ANECORE_SIM_UP_MS": "0"}         # a child that never comes up: the graph is read all the same
                there = self.sim(d, cid, x=X, **no_dsp)
            gone = self.sim(d, cid, x=X, **no_dsp)
            for out in (there, gone):
                self.assertIn("request status=0x0", out)
                self.assertNotIn("not translated", out)
            copies = list((Path(d) / "store" / cid).glob("weights-*"))
            self.assertEqual([q.stat().st_size for q in copies], [far + 8])


if __name__ == "__main__":
    unittest.main()
