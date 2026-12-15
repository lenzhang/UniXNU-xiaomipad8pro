# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for tooling/regress/gb-perf-gate.py (synthetic runner folders, no tablet)."""
import importlib.util
import io
import json
import os
import signal
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("gbgate", os.path.join(HERE, "..", "gb-perf-gate.py"))
gbgate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gbgate)

WL = {"Background Blur": 5520, "Face Tracking": 5379, "Super Resolution": 19279, "Horizon Detection": 5522,
      "Photo Filter": 6575, "Video Filter": 17964, "RAW": 17344, "Feature Matching": 11444, "Path Tracer": 8838,
      "Particle Physics": 7561, "Fluid Simulation": 9407}


def upload(path, doc):
    body = (b"--0xKhTmLbOuNdArY\r\nContent-Disposition: form-data; name=\"document\"\r\n\r\n"
            + json.dumps(doc).encode() + b"\r\n--0xKhTmLbOuNdArY--\r\n")
    with open(path, "wb") as f:
        f.write(body)


def cpu_doc(sc, mc, mcw=None):
    secs = [{"name": "Single-Core", "workloads": []}]
    if mcw:
        secs.append({"name": "Multi-Core", "workloads": [{"name": n, "score": v} for n, v in mcw.items()]})
    return {"score": sc, "multicore_score": mc, "sections": secs}


def gpu_doc(score, wl):
    return {"score": score, "sections": [{"name": "GPU", "workloads": [{"name": n, "score": s} for n, s in wl.items()]}]}


def part(d, nn, tag, doc, chill="REACHED", settle="SETTLE", top5="WindowServer 3.1;top 8.0 ;kernel_task 6.0",
         latch=0, xprotect=None):
    os.makedirs(d, exist_ok=True)
    if doc is not None:
        upload(os.path.join(d, f"{nn}b-gb71-{tag}-upload.bin"), doc)
    with open(os.path.join(d, f"{nn}-chill-{tag}.txt"), "w") as f:
        f.write(f"[chill:{tag}] {chill} elapsed=120s die_max_C=41.0 gpu_raw_C=36.0 gpu_filt_C=36.0 batt_C=32.0 "
                f"skin_C=32.0\n")
        if settle == "SETTLE":
            f.write(f"SETTLE {tag}: max cpufreq hot_dC=590 <= 600 after 40 s\n")
        elif settle:
            f.write(f"SETTLE-TIMEOUT {tag}: max cpufreq hot_dC=640 after 300 s (run continues, WARM label)\n")
        f.write(f"POST-TEMPS {tag} die_max_C=70.0\n")
    with open(os.path.join(d, f"{nn}-quiet-{tag}.txt"), "w") as f:
        f.write(f"[quiet 16:00:00] 3.   TOP5 {top5}\n")
        if xprotect is not None:
            f.write(f"[quiet 16:00:00] 3.   XPROTECT {xprotect}\n")
        f.write("[quiet 16:00:00] 3. QUIET: start the test\n")
    with open(os.path.join(d, f"{nn}c-cp-timing-{tag}.log"), "w") as f:
        for i in range(20):
            f.write(f"GS at_us={i} lvl=5 mhz=443 why=demand latched={1 if i < latch else 0}\n")
    with open(os.path.join(d, f"{nn}-power-{tag}.txt"), "w") as f:
        f.write("AC attached; not charging\n")


def folder(root, name, cpu=(2280, 7330), gpu=None, **kw):
    d = os.path.join(root, name)
    os.makedirs(d, exist_ok=True)
    open(os.path.join(d, "00-driver.log"), "w").close()
    if cpu is not None:
        part(d, "04", "score-cpu1-DL_inst", cpu_doc(*cpu, kw.get("mcw")), **kw.get("cpu_kw", {}))
    g = dict(WL) if gpu is None else gpu
    if g is not False:
        part(d, "05", "score1-DL_inst", gpu_doc(kw.get("gpu_score", 9330), g), **kw.get("gpu_kw", {}))
    return d


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name
        self.ref = os.path.join(self.root, "ref.json")
        ref = {"pad1": {"cpu": {"label": "S36p36", "source": "x", "set": "t", "sc": 2276, "mc": 7322},
                        "gpu": {"label": "V4B", "source": "y", "set": "t", "score": 9329, "workloads": dict(WL)}}}
        with open(self.ref, "w") as f:
            json.dump(ref, f)

    def tearDown(self):
        self.tmp.cleanup()

    def grade(self, dirs, final=True, do_raise=False):
        return gbgate.grade("pad1", dirs, self.ref, "KIT", final=final, do_raise=do_raise)


class GradeTests(Base):
    def test_clean_pass(self):
        v, why, out, _ = self.grade([folder(self.root, "a")])
        self.assertEqual(v, "PASS", why)

    def test_cpu_mc_below_3pct_fails(self):
        v, why, _, _ = self.grade([folder(self.root, "a", cpu=(2276, 7050))])
        self.assertEqual(v, "FAIL")
        self.assertIn("CPU MC 7050", why)

    def test_cpu_within_3pct_passes(self):
        v, why, _, _ = self.grade([folder(self.root, "a", cpu=(2220, 7110))])
        self.assertEqual(v, "PASS", why)

    def test_gpu_workload_zero_fails(self):
        g = dict(WL, **{"Path Tracer": 0})
        v, why, _, _ = self.grade([folder(self.root, "a", gpu=g)])
        self.assertEqual(v, "FAIL")
        self.assertIn("Path Tracer = 0", why)

    def test_gpu_workload_6pct_fails_4pct_passes(self):
        v, why, _, _ = self.grade([folder(self.root, "a", gpu=dict(WL, **{"RAW": int(17344 * 0.94)}))])
        self.assertEqual(v, "FAIL")
        self.assertIn("GPU RAW", why)
        v, why, _, _ = self.grade([folder(self.root, "b", gpu=dict(WL, **{"RAW": int(17344 * 0.96)}))])
        self.assertEqual(v, "PASS", why)

    def test_missing_workload_fails(self):
        g = dict(WL)
        del g["Fluid Simulation"]
        v, why, _, _ = self.grade([folder(self.root, "a", gpu=g)])
        self.assertEqual(v, "FAIL")
        self.assertIn("Fluid Simulation missing", why)

    def test_warm_start_void_then_fail(self):
        d = folder(self.root, "a", gpu_kw={"chill": "TIMEOUT"})
        v, why, _, _ = self.grade([d], final=False)
        self.assertEqual(v, "VOID")
        self.assertIn("WARM-START", why)
        v, why, _, _ = self.grade([d], final=True)
        self.assertEqual(v, "FAIL")
        self.assertIn("counts as FAIL", why)

    def test_settle_timeout_and_latch_are_void(self):
        v, why, _, _ = self.grade([folder(self.root, "a", cpu_kw={"settle": "TIMEOUT"})], final=False)
        self.assertEqual(v, "VOID")
        self.assertIn("SETTLE-TIMEOUT", why)
        v, why, _, _ = self.grade([folder(self.root, "b", gpu_kw={"latch": 3})], final=False)
        self.assertEqual(v, "VOID")
        self.assertIn("VOID-LATCH", why)

    def test_void_rerun_valid_passes(self):
        a = folder(self.root, "a", gpu_kw={"latch": 2})
        b = folder(self.root, "b", cpu=None)
        v, why, _, s = self.grade([a, b])
        self.assertEqual(v, "PASS", why)
        self.assertEqual(s["cpu"]["dir"], a)
        self.assertEqual(s["gpu"]["dir"], b)

    def test_zero_in_void_run_fails_at_once(self):
        a = folder(self.root, "a", gpu=dict(WL, **{"Path Tracer": 0}), gpu_kw={"latch": 5})
        v, why, _, _ = self.grade([a], final=False)
        self.assertEqual(v, "FAIL")
        self.assertIn("a 0 is not thermal", why)

    def test_spinner_void_windowserver_measured(self):
        v, why, _, _ = self.grade([folder(self.root, "a", cpu_kw={"top5": "mds_stores 45.0;WindowServer 3"})],
                                  final=False)
        self.assertEqual(v, "VOID")
        self.assertIn("SPIN mds_stores=45%", why)
        v, why, out, s = self.grade([folder(self.root, "b", cpu_kw={"top5": "WindowServer 38.5;top 8"})])
        self.assertEqual(v, "PASS", why)
        self.assertEqual(s["cpu"]["evidence"]["windowserver_pct"], 38.5)

    def test_xprotect_recorded_and_full_core_is_spin(self):
        # Recorded when idle (PASS), "not recorded" from an older quiet check, VOID when Apple's scanner holds a core
        # outside TOP5's view (12-15: XProtectRemediatorAdload 99.9 % on an idle S41 desktop); never killed, only marked.
        v, why, out, s = self.grade([folder(self.root, "a", cpu_kw={"xprotect": "0.0 6 -"})])
        self.assertEqual(v, "PASS", why)
        self.assertEqual(s["cpu"]["evidence"]["xprotect"], "0 % (6 proc)")
        self.assertIn("XProtect pre-run: 0 % (6 proc)", "\n".join(out))
        v, why, _, s = self.grade([folder(self.root, "b")])
        self.assertEqual(v, "PASS", why)
        self.assertEqual(s["cpu"]["evidence"]["xprotect"], "not recorded")
        v, why, _, _ = self.grade([folder(self.root, "c", cpu_kw={"xprotect": "99.9 7 XProtectRemediatorAdload"})],
                                  final=False)
        self.assertEqual(v, "VOID")
        self.assertIn("SPIN XProtect=99.9%", why)
        # Already a TOP5 spinner: one SPIN reason, not two.
        v, why, _, _ = self.grade([folder(self.root, "d", cpu_kw={"top5": "XProtectRemediatorAdload 99.0;WindowServer 3",
                                                                  "xprotect": "99.9 7 XProtectRemediatorAdload"})],
                                  final=False)
        self.assertEqual(v, "VOID")
        self.assertEqual(why.count("SPIN"), 1, why)

    def test_quiet_fail_is_void(self):
        d = folder(self.root, "a", cpu=None)
        with open(os.path.join(d, "00-driver.log"), "w") as f:
            f.write("QUIET-FAIL score-cpu1-DL_inst: test not started\n")
        v, why, _, _ = self.grade([d], final=False)
        self.assertEqual(v, "VOID")
        self.assertIn("QUIET-FAIL", why)

    def test_raise_needs_2pct_on_both_cpu_scores(self):
        # +1.5 % on both: noise, no raise
        _, _, _, s = self.grade([folder(self.root, "a", cpu=(2310, 7431))], do_raise=True)
        self.assertNotIn("cpu", s["raised"])
        # SC +3 %, MC +1 %: no raise
        _, _, _, s = self.grade([folder(self.root, "b", cpu=(2345, 7395))], do_raise=True)
        self.assertNotIn("cpu", s["raised"])
        self.assertEqual(json.load(open(self.ref))["pad1"]["cpu"]["sc"], 2276)
        # both >= +2 %: raised, old values in the history
        _, _, _, s = self.grade([folder(self.root, "c", cpu=(2325, 7470))], do_raise=True)
        self.assertIn("cpu", s["raised"])
        ref = json.load(open(self.ref))["pad1"]["cpu"]
        self.assertEqual((ref["sc"], ref["mc"]), (2325, 7470))
        self.assertEqual(ref["history"][0]["sc"], 2276)

    def test_raise_needs_2pct_on_gpu_total(self):
        _, _, _, s = self.grade([folder(self.root, "a", gpu_score=9500)], do_raise=True)   # +1.8 %
        self.assertNotIn("gpu", s["raised"])
        self.assertEqual(json.load(open(self.ref))["pad1"]["gpu"]["score"], 9329)

    def test_raise_keeps_workloads_unless_3pct_higher(self):
        g = dict(WL)
        g["Path Tracer"] = int(8838 * 1.05)        # +5 %: taken
        g["Fluid Simulation"] = int(9407 * 1.025)  # +2.5 %: old value kept
        g["Particle Physics"] = int(7561 * 0.97)   # -3 %: old value kept
        _, why, _, s = self.grade([folder(self.root, "a", gpu=g, gpu_score=9600)], do_raise=True)
        self.assertIn("gpu", s["raised"], why)
        ref = json.load(open(self.ref))["pad1"]["gpu"]
        self.assertEqual(ref["score"], 9600)
        self.assertEqual(ref["workloads"]["Path Tracer"], int(8838 * 1.05))
        self.assertEqual(ref["workloads"]["Fluid Simulation"], 9407)
        self.assertEqual(ref["workloads"]["Particle Physics"], 7561)
        self.assertEqual(ref["history"][0]["score"], 9329)

    def test_no_gpu_raise_when_a_workload_fails(self):
        g = dict(WL, **{"RAW": int(17344 * 0.90)})
        v, _, _, s = self.grade([folder(self.root, "a", gpu=g, gpu_score=9700)], do_raise=True)
        self.assertEqual(v, "FAIL")
        self.assertNotIn("gpu", s["raised"])

    def test_thresholds_unchanged_after_raise(self):
        # a raise does not move the FAIL thresholds: -3 % CPU, -5 % per workload against the (kept) values
        self.grade([folder(self.root, "a", cpu=(2325, 7470))], do_raise=True)
        v, why, _, _ = self.grade([folder(self.root, "b", cpu=(2325, int(7470 * 0.965)))])
        self.assertEqual(v, "FAIL")
        self.assertIn("CPU MC", why)
        v, why, _, _ = self.grade([folder(self.root, "c", cpu=(2325, int(7470 * 0.975)))])
        self.assertEqual(v, "PASS", why)


class KnownTests(Base):
    def setUp(self):
        super().setUp()
        with redirect_stdout(io.StringIO()):
            gbgate.main(["known-add", "pad1", "Path Tracer", "--cond", "zero", "--kits", "S36p40",
                         "--fixed-in", "S36p41", "--reason", "ICB texture slot 0 unbound", "--ref", self.ref])

    def g(self, dirs, kit, final=True):
        return gbgate.grade("pad1", dirs, self.ref, kit, final=final)

    def test_known_zero_only_is_fail_known_for_named_kit_only(self):
        d = folder(self.root, "a", gpu=dict(WL, **{"Path Tracer": 0}))
        v, why, out, s = self.g([d], "S36p40")
        self.assertEqual(v, "FAIL-KNOWN", why)
        self.assertTrue(any(ln.startswith("KNOWN-FIXED-IN S36p41 ICB texture slot 0 unbound") for ln in out))
        v, why, _, _ = self.g([d], "S36p41")   # never hides the same failure on a later kit
        self.assertEqual(v, "FAIL")
        self.assertIn("Path Tracer = 0", why)

    def test_known_plus_other_failure_fails(self):
        d = folder(self.root, "a", cpu=(2276, 7000), gpu=dict(WL, **{"Path Tracer": 0}))
        v, why, _, _ = self.g([d], "S36p40")
        self.assertEqual(v, "FAIL")
        self.assertIn("CPU MC", why)
        self.assertIn("KNOWN-FIXED-IN S36p41", why)

    def test_known_zero_in_void_run_still_reruns(self):
        d = folder(self.root, "a", gpu=dict(WL, **{"Path Tracer": 0}), gpu_kw={"latch": 3})
        v, why, _, _ = self.g([d], "S36p40", final=False)
        self.assertEqual(v, "VOID", why)

    def test_main_exit_code_4(self):
        d = folder(self.root, "a", gpu=dict(WL, **{"Path Tracer": 0}))
        with redirect_stdout(io.StringIO()) as buf:
            rc = gbgate.main(["grade", "pad1", d, "--ref", self.ref, "--kit", "S36p40"])
        self.assertEqual(rc, 4)
        self.assertTrue(buf.getvalue().startswith("GB-PERF-GATE FAIL-KNOWN"))


FAKE_RUNNER = r"""#!/bin/bash
set -eu
env | grep -E '^(PAD|VA|VB|ARM_ENV_inst|SLICES|CPU_RUNS|SCORE_PAIRS|SCORE_ARMS|SETTLE_HOT_DC|SETTLE_MAX_S|CHILL_DIE_C|LOCK_PREHELD|KEEP_LOCK)=' | sort > "$RUN_DIR.env"
python3 - "$RUN_DIR" "$CPU_RUNS" "$SCORE_PAIRS" <<'PY'
import sys, importlib.util, os
spec = importlib.util.spec_from_file_location("t", os.environ["GBTEST"])
t = importlib.util.module_from_spec(spec); spec.loader.exec_module(t)
d, cpu, gpu = sys.argv[1], sys.argv[2] == "1", sys.argv[3] == "1"
first = not os.path.exists(os.path.join(os.path.dirname(d), "attempt1.done"))
t.folder(os.path.dirname(d), os.path.basename(d), cpu=(2280, 7330) if cpu else None,
         gpu=None if gpu else False, gpu_kw={"latch": 4} if first else {})
open(os.path.join(os.path.dirname(d), "attempt1.done"), "w").close()
PY
"""


class RunTests(Base):
    def test_run_reruns_void_gpu_only(self):
        runner = os.path.join(self.root, "runner.sh")
        with open(runner, "w") as f:
            f.write(FAKE_RUNNER)
        os.chmod(runner, os.stat(runner).st_mode | stat.S_IEXEC)
        out = os.path.join(self.root, "gate")
        os.environ["GBTEST"] = os.path.abspath(__file__)
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = gbgate.main(["run", "pad1", "--out", out, "--runner", runner, "--ref", self.ref, "--kit", "S36p40"])
        self.assertEqual(rc, 0, buf.getvalue())
        env1 = open(os.path.join(out, "attempt1.env")).read()
        env2 = open(os.path.join(out, "attempt2.env")).read()
        self.assertIn("PIANO_ALT_NAM_EXEC=-", env1)
        self.assertIn("SETTLE_HOT_DC=600", env1)
        self.assertIn("SCORE_ARMS=A", env1)
        self.assertIn("CPU_RUNS=1", env1)
        self.assertIn("CPU_RUNS=0", env2)
        self.assertIn("SCORE_PAIRS=1", env2)
        self.assertNotIn("LOCK_PREHELD", env1)
        self.assertTrue(buf.getvalue().startswith("GB-PERF-GATE PASS"))
        self.assertTrue(os.path.exists(os.path.join(out, "gb-perf-gate.json")))


MCW = {"File Compression": 7230, "Navigation": 6100, "HTML5 Browser": 5200, "PDF Renderer": 6900, "Photo Library": 5400,
       "Clang": 8800, "Text Processing": 3100, "Photo Editor": 5733}


class KnownOpenTests(Base):
    """Coordinator 12-15 18:3x: Photo Editor MC -74 % since the S36p38/39 userland, KNOWN-OPEN for S36p40/S36p41 only."""
    def setUp(self):
        super().setUp()
        with open(self.ref) as f:
            ref = json.load(f)
        ref["pad1"]["cpu"]["mc_workloads"] = dict(MCW)
        ref["no_raise_kits"] = ["S36p40", "S36p41"]
        with open(self.ref, "w") as f:
            json.dump(ref, f)
        with redirect_stdout(io.StringIO()):
            rc = gbgate.main(["known-add", "pad1", "Photo Editor", "--kind", "cpu", "--section", "mc", "--cond", "below",
                              "--kits", "S36p40,S36p41", "--open", "--reason", "Photo Editor MC -74 % since S38/39 userland",
                              "--ref", self.ref])
        self.assertEqual(rc, 0)

    def run_folder(self, scale_other, name="a1", gpu_score=9330):
        mcw = {n: (1472 if n == "Photo Editor" else round(v * scale_other)) for n, v in MCW.items()}
        return folder(self.root, name, cpu=(2276, 5913), mcw=mcw, gpu_score=gpu_score)

    def g(self, dirs, kit, do_raise=False):
        return gbgate.grade("pad1", dirs, self.ref, kit, do_raise=do_raise)

    def test_photo_editor_only_is_fail_known_for_named_kits(self):
        d = self.run_folder(0.99)
        v, why, out, _ = self.g([d], "S36p41")
        self.assertEqual(v, "FAIL-KNOWN", why)
        self.assertIn("KNOWN-OPEN Photo Editor MC -74 % since S38/39 userland", why)
        v, why, _, _ = self.g([d], "S36p42")          # expired: a hard FAIL on the next kit
        self.assertEqual(v, "FAIL", why)
        self.assertNotIn("KNOWN-OPEN", why)

    def test_other_workloads_down_still_fail(self):
        d = self.run_folder(0.95)                       # the uniform -5 % is not covered by the row
        v, why, _, _ = self.g([d], "S36p41")
        self.assertEqual(v, "FAIL", why)
        self.assertIn("still beyond the limit", why)

    def add_uniform(self):
        with redirect_stdout(io.StringIO()):
            rc = gbgate.main(["known-add", "pad1", "*", "--kind", "cpu", "--section", "all", "--cond", "uniform",
                              "--bound", "7", "--kits", "S36p40,S36p41", "--open",
                              "--reason", "CPU uniform -5 % (lead: c1 never at 4320 MHz)", "--ref", self.ref])
        self.assertEqual(rc, 0)

    def test_uniform_bounded_row(self):
        self.add_uniform()
        d = folder(self.root, "u5", cpu=(2162, 5913),
                   mcw={n: (1472 if n == "Photo Editor" else round(v * 0.951)) for n, v in MCW.items()})
        v, why, _, _ = self.g([d], "S36p41")           # the S40 shape: SC -5 %, PE -74 %, the rest -4.9 %
        self.assertEqual(v, "FAIL-KNOWN", why)
        self.assertIn("KNOWN-OPEN Photo Editor MC -74 % since S38/39 userland + KNOWN-OPEN CPU uniform -5 %", why)
        self.assertIn("KNOWN-OPEN CPU uniform -5 % (lead: c1 never at 4320 MHz) (CPU SC 2162", why)
        v, why, _, _ = self.g([d], "S36p42")           # both rows expire at S36p42
        self.assertEqual(v, "FAIL", why)
        self.assertNotIn("KNOWN-OPEN", why)
        d8 = folder(self.root, "u8", cpu=(2090, 5800),  # SC -8.2 %: beyond the -7 % bound
                    mcw={n: (1472 if n == "Photo Editor" else round(v * 0.92)) for n, v in MCW.items()})
        v, why, _, _ = self.g([d8], "S36p41")
        self.assertEqual(v, "FAIL", why)
        self.assertIn("beyond the known-open bound -7 %", why)

    def test_no_raise_kits(self):
        d = self.run_folder(1.0, gpu_score=9800)        # GPU total +5 %: would raise
        with open(self.ref) as f:
            ref = json.load(f)
        ref["pad1"]["known"] = []
        with open(self.ref, "w") as f:
            json.dump(ref, f)
        _, _, out, summary = self.g([d], "S36p41", do_raise=True)
        self.assertFalse(summary.get("raised"))
        self.assertTrue(any("no reference raise: S36p41" in ln for ln in out))


# --- fail-closed (coordinator 12-15 17:5x: S36p40's gate was HUP'd mid-Metal and the post logged a clean exit) --------

GATE = os.path.join(HERE, "..", "gb-perf-gate.py")

FULL_RUNNER = r"""#!/bin/bash
python3 - "$RUN_DIR" <<'PY'
import sys, importlib.util, os
spec = importlib.util.spec_from_file_location("t", os.environ["GBTEST"])
t = importlib.util.module_from_spec(spec); spec.loader.exec_module(t)
d = sys.argv[1]
t.folder(os.path.dirname(d), os.path.basename(d), cpu=None if os.environ.get("NO_CPU") else (2280, 7330),
         gpu=False if os.environ.get("NO_GPU") else None)
PY
[ -n "${SELF_HUP:-}" ] && kill -HUP $$
exit 0
"""

HANG_RUNNER = r"""#!/bin/bash
trap 'echo restored > "$RUN_DIR.restored"; exit 143' TERM
mkdir -p "$RUN_DIR"; echo started > "$RUN_DIR.started"
for i in $(seq 1 600); do sleep 0.1; done
"""


class FailClosedTests(Base):
    def runner(self, body):
        path = os.path.join(self.root, "runner.sh")
        with open(path, "w") as f:
            f.write(body)
        os.chmod(path, os.stat(path).st_mode | stat.S_IEXEC)
        os.environ["GBTEST"] = os.path.abspath(__file__)
        return path

    def run_gate(self, runner, *extra):
        buf = io.StringIO()
        out = os.path.join(self.root, "gate")
        with redirect_stdout(buf):
            rc = gbgate.main(["run", "pad1", "--out", out, "--runner", runner, "--ref", self.ref, "--kit", "K",
                              "--no-raise", *extra])
        return rc, buf.getvalue(), out

    def check(self, out):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = gbgate.main(["check", out, "--ref", self.ref])
        return rc, buf.getvalue()

    def test_missing_verdict_is_void(self):
        out = os.path.join(self.root, "never-ran")
        os.makedirs(out)
        rc, text = self.check(out)
        self.assertEqual(rc, 2, text)
        self.assertTrue(text.startswith("GB-PERF-GATE VOID: harness: no verdict"), text)
        # an empty verdict line with a PASS json (the S36p40 shape: empty 10-gb-perf-gate.txt) is VOID too
        with open(os.path.join(out, "gb-perf-gate.json"), "w") as f:
            json.dump({"verdict": "PASS"}, f)
        open(os.path.join(out, "gb-perf-gate.txt"), "w").close()
        rc, text = self.check(out)
        self.assertEqual(rc, 2, text)
        self.assertIn("empty verdict line", text)

    def test_missing_arm_is_void_never_pass(self):
        d = folder(self.root, "a1", gpu=False)
        v, why, _, _ = self.grade([d], final=False)
        self.assertEqual(v, "VOID")
        self.assertIn("gpu VOID (NO-RESULT)", why)
        os.environ["NO_GPU"] = "1"
        try:
            rc, text, out = self.run_gate(self.runner(FULL_RUNNER))
        finally:
            del os.environ["NO_GPU"]
        self.assertEqual(rc, 1, text)            # VOID in both attempts = FAIL, never PASS
        self.assertIn("gpu VOID (NO-RESULT) in every attempt", text)
        self.assertEqual(self.check(out)[0], 1)

    def test_hupped_runner_is_void(self):
        os.environ["SELF_HUP"] = "1"
        try:
            rc, text, out = self.run_gate(self.runner(FULL_RUNNER), "--no-rerun")
        finally:
            del os.environ["SELF_HUP"]
        self.assertNotEqual(rc, 0, text)          # complete uploads, but the runner died of SIGHUP: not a result
        self.assertIn("RUNNER-KILLED (rc=killed-SIGHUP)", text)
        self.assertIn("RUNNER-KILLED", gbgate.runner_record(os.path.join(out, "attempt1")))
        v, _, _, _ = self.grade([os.path.join(out, "attempt1")], final=False)
        self.assertEqual(v, "VOID")
        with open(os.path.join(out, "attempt1.runner"), "w") as f:      # the gate itself killed: no rc line
            f.write("start 2026-12-15 17:05:52 CPU_RUNS=1 SCORE_PAIRS=1\n")
        self.assertIn("RUNNER-INCOMPLETE", gbgate.runner_record(os.path.join(out, "attempt1")))

    def test_gate_hup_mid_run_stops_runner_and_writes_void(self):
        runner = self.runner(HANG_RUNNER)
        out = os.path.join(self.root, "gate")
        p = subprocess.Popen([sys.executable, GATE, "run", "pad1", "--out", out, "--runner", runner, "--ref", self.ref,
                              "--kit", "K", "--no-raise"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        started = os.path.join(out, "attempt1.started")
        for _ in range(200):
            if os.path.exists(started):
                break
            time.sleep(0.05)
        self.assertTrue(os.path.exists(started))
        rc, text = self.check(out)                # while it runs: the provisional verdict is VOID
        self.assertEqual(rc, 2, text)
        self.assertIn("no final verdict", text)
        p.send_signal(signal.SIGHUP)
        so, _ = p.communicate(timeout=30)
        self.assertEqual(p.returncode, 2, so)
        self.assertTrue(so.startswith("GB-PERF-GATE VOID: harness: gate killed by SIGHUP during attempt1"), so)
        self.assertTrue(os.path.exists(os.path.join(out, "attempt1.restored")))   # the runner's restore trap ran
        with open(os.path.join(out, "gb-perf-gate.txt")) as f:
            self.assertTrue(f.readline().startswith("GB-PERF-GATE VOID: harness: gate killed by SIGHUP"))
        self.assertEqual(self.check(out)[0], 2)
        self.assertIn("rc=killed-SIGHUP", open(os.path.join(out, "attempt1.runner")).read())


if __name__ == "__main__":
    unittest.main()
