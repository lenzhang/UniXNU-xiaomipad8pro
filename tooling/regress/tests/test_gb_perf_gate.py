# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for tooling/regress/gb-perf-gate.py (synthetic runner folders, no tablet)."""
import importlib.util
import io
import json
import os
import re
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


os.environ["PIANO_TEST_NO_REAL_DEVICE"] = "1"   # the gate refuses the real ssh wrapper for this whole suite and its children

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

    def no_ssh(self):
        """A wrapper that answers nothing: no run of this suite may use the default one, which reaches a real tablet."""
        path = os.path.join(self.root, "no-ssh.sh")
        with open(path, "w") as f:
            f.write("#!/bin/sh\nexit 255\n")
        os.chmod(path, 0o755)
        return path

    def run_gate(self, runner, *extra):
        extra = extra if "--mem-ssh" in extra else (*extra, "--mem-ssh", self.no_ssh())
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
                              "--kit", "K", "--no-raise", "--mem-ssh", self.no_ssh()], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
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


class FloorTests(Base):
    """Owner 12-15 20:58: floor rows per workload, bands, ratchet up only, memory ceiling, no known rows from S36p42."""

    def setUp(self):
        super().setUp()
        self.cpu_up = os.path.join(self.root, "floor-cpu.bin")
        self.gpu_up = os.path.join(self.root, "floor-gpu.bin")
        upload(self.cpu_up, cpu_doc(2280, 7330, MCW))
        upload(self.gpu_up, gpu_doc(9330, WL))
        self.main("floor-set", "pad1", "--cpu-upload", self.cpu_up, "--gpu-upload", self.gpu_up, "--label", "S36p41")

    def main(self, *a):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = gbgate.main(list(a) + ["--ref", self.ref])
        return rc, buf.getvalue()

    def refj(self):
        return json.load(open(self.ref))

    def g(self, dirs, kit="S36p42", do_raise=False):
        return gbgate.grade("pad1", dirs, self.ref, kit, do_raise=do_raise)

    def test_floor_rows_cover_every_workload(self):
        vals = self.refj()["pad1"]["floor"]["values"]
        self.assertEqual(vals["cpu:mc:Photo Editor"], 5733)
        self.assertEqual(vals["gpu:Video Filter"], 17964)
        self.assertIn("cpu:sc", vals)
        self.assertIn("gpu:score", vals)

    def test_one_workload_below_floor_fails_even_when_reference_passes(self):
        mcw = dict(MCW, **{"Photo Editor": int(5733 * 0.96)})     # -4 %: inside the reference's MC -3 % total
        v, why, out, _ = self.g([folder(self.root, "a", cpu=(2280, 7330), mcw=mcw)])
        self.assertEqual(v, "FAIL", why)
        self.assertIn("FLOOR cpu:mc:Photo Editor", why)

    def test_within_band_passes_and_measured_band_applies(self):
        wl = dict(WL, **{"RAW": int(17344 * 0.975)})               # -2.5 % < default 3 % band
        v, why, _, _ = self.g([folder(self.root, "a", gpu=wl, mcw=MCW)])
        self.assertEqual(v, "PASS", why)
        r = self.refj()
        r["pad1"]["floor"]["band"]["gpu:RAW"] = 2.0
        json.dump(r, open(self.ref, "w"))
        v, why, _, _ = self.g([folder(self.root, "b", gpu=wl, mcw=MCW)])
        self.assertEqual(v, "FAIL", why)
        self.assertIn("FLOOR gpu:RAW", why)

    def test_floor_failure_not_excused_by_known_rows(self):
        r = self.refj()
        r["pad1"]["known"] = [{"kind": "gpu", "workload": "Video Filter", "cond": "below", "kits": ["S36p41"],
                               "fixed_in": "OPEN", "reason": "x"}]
        json.dump(r, open(self.ref, "w"))
        wl = dict(WL, **{"Video Filter": 5600})
        v, why, _, _ = self.g([folder(self.root, "a", gpu=wl, mcw=MCW)], kit="S36p41")
        self.assertEqual(v, "FAIL", why)
        self.assertIn("FLOOR gpu:Video Filter", why)

    def test_known_rows_never_apply_from_s36p42(self):
        r = self.refj()
        r["pad1"]["known"] = [{"kind": "gpu", "workload": "Path Tracer", "cond": "zero", "kits": ["S36p42"],
                               "fixed_in": "OPEN", "reason": "x"}]
        del r["pad1"]["floor"]
        json.dump(r, open(self.ref, "w"))
        wl = dict(WL, **{"Path Tracer": 0})
        v, why, out, _ = self.g([folder(self.root, "a", gpu=wl)], kit="S36p42")
        self.assertEqual(v, "FAIL", why)
        self.assertTrue(any("ignored" in ln for ln in out), out)
        r["pad1"]["known"][0]["kits"] = ["S36p41"]
        json.dump(r, open(self.ref, "w"))
        v, why, _, _ = gbgate.grade("pad1", [folder(self.root, "b", gpu=wl)], self.ref, "S36p41")
        self.assertEqual(v, "FAIL-KNOWN", why)      # a row still applies to the kit it names below S36p42

    def test_known_add_refused_from_s36p42(self):
        rc, text = self.main("known-add", "pad1", "Path Tracer", "--kits", "S36p41,S36p42", "--open", "--reason", "x")
        self.assertEqual(rc, 3, text)
        self.assertIn("refused", text)
        rc, text = self.main("known-add", "pad1", "Path Tracer", "--kits", "S36p41", "--open", "--reason", "x")
        self.assertEqual(rc, 0, text)

    def test_floor_raises_only_on_pass_and_beyond_band(self):
        wl = dict(WL, **{"Video Filter": int(17964 * 1.10), "RAW": int(17344 * 1.02)})
        v, why, out, _ = self.g([folder(self.root, "a", gpu=wl, mcw=MCW)], do_raise=True)
        self.assertEqual(v, "PASS", why)
        vals = self.refj()["pad1"]["floor"]["values"]
        self.assertEqual(vals["gpu:Video Filter"], int(17964 * 1.10))
        self.assertEqual(vals["gpu:RAW"], 17344)                     # +2 % is inside the band: unchanged
        wl2 = dict(WL, **{"Feature Matching": int(11444 * 1.2), "Fluid Simulation": 100})
        v, why, _, _ = self.g([folder(self.root, "b", gpu=wl2, mcw=MCW)], do_raise=True)
        self.assertEqual(v, "FAIL", why)
        self.assertEqual(self.refj()["pad1"]["floor"]["values"]["gpu:Feature Matching"], 11444)

    def test_floor_never_falls_without_owner_word(self):
        low = os.path.join(self.root, "low.bin")
        upload(low, gpu_doc(9000, dict(WL, **{"RAW": 6300})))
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", low, "--label", "S36p42")
        self.assertEqual(rc, 3, text)
        self.assertEqual(self.refj()["pad1"]["floor"]["values"]["gpu:RAW"], 17344)
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", low, "--label", "S36p42", "--owner-word", "ok 21:30")
        self.assertEqual(rc, 0, text)
        r = self.refj()["pad1"]["floor"]
        self.assertEqual(r["values"]["gpu:RAW"], 6300)
        self.assertEqual(r["history"][-1]["owner_word"], "ok 21:30")

    # --- valid seeds only (coordinator 12-17, PARTICLE-HISTORY.md) -----------------------------------------------------

    def gate_run(self, name, wl, verdict="PASS", fails=()):
        """A gate run folder: OUT/attempt1/05b-...-upload.bin with OUT/gb-perf-gate.json."""
        out = os.path.join(self.root, name)
        os.makedirs(os.path.join(out, "attempt1"), exist_ok=True)
        up = os.path.join(out, "attempt1", "05b-gb71-score1-DL_inst-upload.bin")
        upload(up, gpu_doc(9330, wl))
        with open(os.path.join(out, "gb-perf-gate.json"), "w") as f:
            json.dump({"verdict": verdict, "why": "; ".join(fails), "fails": list(fails), "voids": []}, f)
        return up

    def s41_like_floor(self):
        """The 12-15 state: the floor's gpu source had Path Tracer 0 and a FAIL verdict; Particle seeded high."""
        bad = self.gate_run("s41", dict(WL, **{"Path Tracer": 0, "Particle Physics": 9542}), "FAIL",
                            ["GPU Path Tracer = 0"])
        r = self.refj()
        fl = r["pad1"]["floor"]
        fl["values"].update({"gpu:Particle Physics": 9542, "gpu:Path Tracer": 0})
        fl.update({"label": "S36p41", "source": [self.cpu_up, bad]})
        fl.pop("rows", None)                       # rows from before per-row origins
        json.dump(r, open(self.ref, "w"))
        return bad

    def test_seed_refuses_zero_row(self):
        up = self.gate_run("z", dict(WL, **{"Path Tracer": 0}))
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", up, "--label", "Z")
        self.assertEqual(rc, 3, text)
        self.assertIn("gpu:Path Tracer", text)
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", up, "--label", "Z", "--row", "gpu:RAW")
        self.assertEqual(rc, 3, text)                # a zero anywhere in the run refuses it, also for other rows

    def test_seed_refuses_fail_verdict_but_not_the_corrected_floor_row(self):
        wl = dict(WL, **{"Particle Physics": 8251})
        up = self.gate_run("f", wl, "FAIL", ["GPU RAW 100 is -99.0 % vs 17344 (limit -5 %)"])
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", up, "--label", "F", "--row", "gpu:Particle Physics")
        self.assertEqual(rc, 3, text)
        self.assertIn("gate verdict FAIL", text)
        self.s41_like_floor()
        ok = self.gate_run("s52", wl, "FAIL", ["FLOOR gpu:Particle Physics 8251 is -13.5 % vs floor 9542 (S36p41, band 2 %)"])
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", ok, "--label", "S52")
        self.assertEqual(rc, 3, text)                # all rows: the FLOOR fail is not one of the rows being set
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", ok, "--label", "S52", "--row", "gpu:Particle Physics",
                             "--note", "PARTICLE-HISTORY.md")
        self.assertEqual(rc, 0, text)
        fl = self.refj()["pad1"]["floor"]
        self.assertEqual(fl["values"]["gpu:Particle Physics"], 8251)
        self.assertEqual(fl["values"]["gpu:RAW"], 17344)          # other rows untouched
        self.assertEqual(fl["label"], "S36p41")                    # the floor's label stays; the row has its own
        self.assertEqual(fl["rows"]["gpu:Particle Physics"]["label"], "S52")
        h = fl["history"][-1]
        self.assertEqual(h["replaced"], {"gpu:Particle Physics": 9542})
        self.assertIn("rows = 0: gpu:Path Tracer", h["corrected_invalid_origin"]["gpu:Particle Physics"]["why"])
        self.assertNotIn("owner_word", h)
        self.assertEqual(h["note"], "PARTICLE-HISTORY.md")
        wl2 = dict(WL, **{"Particle Physics": 8000})               # -3 % vs the new floor
        v, why, _, _ = self.g([folder(self.root, "a", gpu=wl2, mcw=MCW)])
        self.assertIn("FLOOR gpu:Particle Physics 8000", why)
        self.assertIn("(S52, band", why)

    def test_lowering_a_valid_origin_still_needs_owner_word(self):
        low = self.gate_run("low", dict(WL, **{"RAW": 6300}))
        rc, text = self.main("floor-set", "pad1", "--gpu-upload", low, "--label", "L", "--row", "gpu:RAW")
        self.assertEqual(rc, 3, text)
        self.assertIn("owner's word", text)
        self.assertEqual(self.refj()["pad1"]["floor"]["values"]["gpu:RAW"], 17344)

    def test_void_and_reseed(self):
        self.s41_like_floor()
        r = self.refj()
        r["pad1"]["floor"]["rows"] = {"gpu:RAW": {"label": "good", "source": None, "set": "t"}}
        json.dump(r, open(self.ref, "w"))
        rc, text = self.main("floor-void", "pad1", "--row", "gpu:RAW", "--why", "x")
        self.assertEqual(rc, 3, text)                # a valid origin is voided only on the owner's word
        rc, text = self.main("floor-void", "pad1", "--row", "gpu:Particle Physics", "--why", "S41 seed had Path Tracer 0")
        self.assertEqual(rc, 0, text)
        fl = self.refj()["pad1"]["floor"]
        self.assertNotIn("gpu:Particle Physics", fl["values"])
        self.assertEqual(fl["void"]["gpu:Particle Physics"]["old"], 9542)
        wl = dict(WL, **{"Particle Physics": 7700})
        v, why, out, _ = self.g([folder(self.root, "a", gpu=wl, mcw=MCW)], do_raise=False)
        self.assertEqual(v, "PASS", why)
        self.assertTrue(any("VOID rows" in ln and "gpu:Particle Physics = 7700" in ln for ln in out), out)
        v, why, out, _ = self.g([folder(self.root, "b", gpu=wl, mcw=MCW)], do_raise=True)
        self.assertEqual(v, "PASS", why)
        fl = self.refj()["pad1"]["floor"]
        self.assertEqual(fl["values"]["gpu:Particle Physics"], 7700)
        self.assertNotIn("gpu:Particle Physics", fl.get("void", {}))
        self.assertEqual(fl["history"][-1]["seeded_void"], {"gpu:Particle Physics": 9542})
        self.assertTrue(any(ln.startswith("FLOOR-SEEDED pad1") for ln in out), out)

    def test_floor_band_from_repeats(self):
        ups = []
        for i, raw in enumerate((17000, 17344, 16500)):
            u = os.path.join(self.root, f"rep{i}.bin")
            upload(u, gpu_doc(9330, dict(WL, **{"RAW": raw})))
            ups.append(u)
        rc, text = self.main("floor-band", "pad1", "--group", ",".join(ups))
        self.assertEqual(rc, 0, text)
        band = self.refj()["pad1"]["floor"]["band"]
        self.assertAlmostEqual(band["gpu:RAW"], round(1.5 * (17344 - 16500) * 100 / ((17000 + 17344 + 16500) / 3), 1))
        self.assertEqual(band["gpu:Video Filter"], 2.0)              # identical repeats: BAND_MIN

    def mem_folder(self, name, wired, ws, error=None):
        d = folder(self.root, name, mcw=MCW)
        rec = {"error": error} if error else {"wired": wired, "ws_resident": ws, "ws_imports": 300}
        json.dump(rec, open(d + ".mem.json", "w"))
        return d

    def test_memory_row(self):
        rc, text = self.main("mem-set", "pad1", "--wired", str(5_800_000_000), "--ws-resident", str(4_200_000_000),
                             "--label", "S36p41", "--source", "13-mem.txt")
        self.assertEqual(rc, 0, text)
        v, why, _, _ = self.g([self.mem_folder("a", 6_000_000_000, 4_300_000_000)])
        self.assertEqual(v, "PASS", why)                              # within +10 %
        v, why, _, _ = self.g([self.mem_folder("b", 6_000_000_000, 6_900_000_000)])
        self.assertEqual(v, "FAIL", why)
        self.assertIn("MEM WindowServer resident", why)
        v, why, _, _ = self.g([self.mem_folder("c", 0, 0, error="ssh timeout")])
        self.assertEqual(v, "FAIL", why)
        self.assertIn("MEM not measured", why)
        v, why, _, _ = self.g([self.mem_folder("d", 1_700_000_000, 380_000_000)], do_raise=True)
        self.assertEqual(v, "PASS", why)
        self.assertEqual(self.refj()["pad1"]["mem"]["ws_resident"], 380_000_000)   # ceiling follows a better kit down
        rc, text = self.main("mem-set", "pad1", "--wired", str(5_800_000_000), "--ws-resident", str(4_200_000_000),
                             "--label", "x", "--source", "y")
        self.assertEqual(rc, 3, text)                                 # rising needs the owner's word

    def test_provisional_memory_row_reports_only(self):
        rc, text = self.main("mem-set", "pad1", "--wired", str(1_980_000_000), "--ws-resident", str(240_000_000),
                             "--label", "S36p41", "--source", "x", "--provisional", "display not compositing GB")
        self.assertEqual(rc, 0, text)
        v, why, out, _ = self.g([self.mem_folder("p", 6_000_000_000, 4_300_000_000)], do_raise=True)
        self.assertEqual(v, "PASS", why)
        self.assertTrue(any("PROVISIONAL" in ln for ln in out), out)
        v, why, out, _ = self.g([self.mem_folder("q", 0, 0, error="ssh timeout")])
        self.assertEqual(v, "PASS", why)
        rc, text = self.main("mem-set", "pad1", "--wired", str(5_800_000_000), "--ws-resident", str(4_200_000_000),
                             "--label", "S36p41", "--source", "valid desktop read")
        self.assertEqual(rc, 0, text)                                 # replacing a provisional ceiling: no owner word
        self.assertNotIn("provisional", self.refj()["pad1"]["mem"])

    def direct_folder(self, name, clients=None, error=None, mem=True):
        d = self.mem_folder(name, 1_700_000_000, 380_000_000) if mem else folder(self.root, name, mcw=MCW)
        rec = {"error": error} if error else {"boot": "B", "display": 3, "events": 9, "clients": clients or {}, "exempt": {}}
        json.dump(rec, open(d + ".direct.json", "w"))
        return d

    def test_direct_client_row(self):
        # known-positive (owner 12-15 23:5x): pad1 installed S41 cap-2345 counts FAIL the kit
        s41 = {"WindowServer": {"command_buffer_failed": 5622, "selector_fallthrough": 17883, "creation_texture_refused": 3},
               "ControlCenter": {"dispatch_variant_failed": 29}, "loginwindow": {"dispatch_variant_failed": 100}}
        v, why, _, _ = self.g([self.direct_folder("s41", s41)])
        self.assertEqual(v, "PASS", why)                               # no direct row for the pad: information only
        rc, text = self.main("direct-set", "pad1", "--label", "owner 12-15 hard row")
        self.assertEqual(rc, 0, text)
        v, why, _, _ = self.g([self.direct_folder("s41b", s41)])
        self.assertEqual(v, "FAIL", why)
        for t in ("DIRECT direct command_buffer_failed@WindowServer=5622", "DIRECT direct selector_fallthrough@WindowServer=17883",
                  "DIRECT direct dispatch_variant_failed@ControlCenter=29", "DIRECT direct dispatch_variant_failed@loginwindow=100"):
            self.assertIn(t, why)
        self.assertNotIn("creation_texture_refused", why)
        v, why, _, _ = self.g([self.direct_folder("clean", {"WindowServer": {"creation_texture_refused": 3}})])
        self.assertEqual(v, "PASS", why)
        v, why, _, _ = self.g([self.direct_folder("err", error="ssh timeout")])
        self.assertEqual(v, "FAIL", why)
        self.assertIn("DIRECT client row not measured", why)
        rc, text = self.main("direct-set", "pad1", "--label", "baseline", "--allow", "loginwindow:dispatch_variant_failed=100")
        self.assertEqual(rc, 0, text)
        v, why, _, _ = self.g([self.direct_folder("allow", {"loginwindow": {"dispatch_variant_failed": 100}})])
        self.assertEqual(v, "PASS", why)
        rc, text = self.main("direct-set", "pad1", "--label", "x", "--allow", "WindowServer:creation_texture_refused=3")
        self.assertEqual(rc, 3, text)                                  # only graded reasons take an allowance
        rc, text = self.main("ref-show")
        self.assertEqual(rc, 0, text)
        self.assertIn("pad1 direct client row: baseline; allowances loginwindow:dispatch_variant_failed=100", text)

    def test_parse_direct_needs_finished_read_and_known_positive(self):
        def ndj(proc, pid, msg, sub="com.unixnu.piano.direct", cat="failure", boot="B1"):
            return json.dumps({"bootUUID": boot, "processID": pid, "processImagePath": f"/x/{proc}", "subsystem": sub,
                               "category": cat, "eventMessage": msg})
        r3b = ndj("kernel", 0, "PianoA830: R3b DISPLAY at-us=1", sub="", cat="")
        ws = ndj("WindowServer", 170, "direct-failure summary total=23509 selector_fallthrough=17883 command_buffer_failed=5622")
        old = ndj("WindowServer", 169, "direct-failure summary total=9 command_buffer_failed=9", boot="B0")
        gb = ndj("Geekbench 7", 900, "direct-failure summary total=40 command_buffer_failed=40")
        fin = json.dumps({"count": 4, "finished": 1})
        rec = gbgate.parse_direct("\n".join(["boot=B1", r3b, ws, old, gb, fin]))
        self.assertEqual(rec["clients"], {"WindowServer": {"selector_fallthrough": 17883, "command_buffer_failed": 5622}})
        self.assertEqual(rec["exempt"]["Geekbench 7"]["command_buffer_failed"], 40)
        with self.assertRaises(ValueError):
            gbgate.parse_direct("\n".join(["boot=B1", ws, fin]))          # no known-positive: not measured
        with self.assertRaises(ValueError):
            gbgate.parse_direct("\n".join(["boot=B1", r3b, ws]))          # unfinished read

    def test_only_the_run_s_own_failures_are_judged(self):
        """12-25, tablet 1: a test tool had failed 21 shader variants hours before the gate on the same boot; that was charged to the kit."""
        def ev(when, proc, pid, msg, pid0=False):
            return json.dumps({"bootUUID": "B1", "timestamp": when, "processID": 0 if pid0 else pid, "processImagePath": f"/x/{proc}",
                               "subsystem": "com.unixnu.piano.direct", "category": "failure", "eventMessage": msg})
        fail = "native-metal direct: direct-failure first reason=%s count=%d op=x detail=y"
        wsd = gbgate._wsd()
        text = "\n".join(["boot=B1", ev("2026-12-25 05:00:00.000000+0800", "kernel", 0, wsd.KNOWN_POSITIVE, True),
                          ev("2026-12-25 05:58:00.000000+0800", "ane_sweep", 11, fail % ("dispatch_variant_failed", 21)),
                          ev("2026-12-25 09:00:00.000000+0800", "WindowServer", 171, fail % ("command_buffer_failed", 2)),
                          ev("2026-12-25 10:30:00.000000+0800", "WindowServer", 171, fail % ("command_buffer_failed", 5)),
                          ev("2026-12-25 10:31:00.000000+0800", "Maps", 900, fail % ("selector_fallthrough", 1)),
                          json.dumps({"count": 5, "finished": 1})])
        since = gbgate.datetime.datetime(2026, 12, 25, 10, 26, tzinfo=gbgate.datetime.timezone(gbgate.datetime.timedelta(hours=8))).timestamp()
        rec = gbgate.parse_direct(text, since)
        self.assertEqual(rec["clients"], {"WindowServer": {"command_buffer_failed": 3}, "Maps": {"selector_fallthrough": 1}})
        self.assertEqual(rec["before"]["ane_sweep"], {"dispatch_variant_failed": 21})
        self.assertEqual(gbgate.parse_direct(text)["clients"]["ane_sweep"], {"dispatch_variant_failed": 21})   # known positive: without a start it is counted
        unread = text.replace("2026-12-25 10:31:00.000000+0800", "?")                                       # no readable time: still judged
        self.assertIn("Maps", gbgate.parse_direct(unread, since)["clients"])

    def test_direct_read_command_parses_with_log_show(self):
        if not os.path.exists("/usr/bin/log"):
            self.skipTest("no unified log")
        pred = re.search(r"--predicate '(.*)'$", gbgate.DIRECT_READ).group(1)
        r = subprocess.run(["/usr/bin/log", "show", "--last", "2s", "--style", "ndjson", "--predicate", pred],
                           capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr[-300:])
        self.assertIn('"finished"', r.stdout)
        r = subprocess.run(["bash", "-c", "sysctl -n kern.boottime | sed -E 's/^\\{ sec = ([0-9]+),.*/\\1/'"],
                           capture_output=True, text=True, timeout=30)
        self.assertRegex(r.stdout.strip(), r"^\d{9,}$")

    def test_run_reads_memory_after_the_metal_attempt(self):
        r = self.refj()
        del r["pad1"]["floor"]           # the fake runner's CPU upload has no per-workload rows
        json.dump(r, open(self.ref, "w"))
        self.main("mem-set", "pad1", "--wired", str(5_800_000_000), "--ws-resident", str(4_200_000_000),
                  "--label", "S36p41", "--source", "x")
        ssh = os.path.join(self.root, "fake-ssh.sh")
        with open(ssh, "w") as f:
            f.write("#!/bin/bash\necho 16384\necho 300000\n"
                    "echo 'machdep.piano_gpu_refusals: residency slot=0 connection=1 pid=169 name=WindowServer "
                    "state=live window=1 resident=400000000 peak-resident=1 imports=314 peak-imports=1'\n")
        os.chmod(ssh, 0o755)
        runner = os.path.join(self.root, "runner.sh")
        with open(runner, "w") as f:
            f.write(FAKE_RUNNER)
        os.chmod(runner, 0o755)
        os.environ["GBTEST"] = os.path.abspath(__file__)
        out = os.path.join(self.root, "gate")
        rc, text = self.main("run", "pad1", "--out", out, "--runner", runner, "--kit", "S36p42", "--no-raise",
                             "--mem-delay", "0", "--mem-ssh", ssh)
        self.assertTrue(os.path.exists(os.path.join(out, "attempt1.mem.json")), text)
        rec = json.load(open(os.path.join(out, "attempt2.mem.json")))
        self.assertEqual(rec["wired"], 16384 * 300000)
        self.assertEqual(rec["ws_resident"], 400000000)
        self.assertIn("mem WindowServer resident 0.40 GB", text)

    def test_run_reads_the_direct_client_row(self):
        r = self.refj()
        del r["pad1"]["floor"]
        json.dump(r, open(self.ref, "w"))
        self.main("direct-set", "pad1", "--label", "owner 12-15 hard row")
        ssh = os.path.join(self.root, "fake-ssh.sh")
        line = lambda proc, pid, msg, sub, cat: json.dumps({"bootUUID": "B1", "processID": pid, "processImagePath": f"/x/{proc}",
                                                            "subsystem": sub, "category": cat, "eventMessage": msg})
        body = "\n".join(["boot=B1", line("kernel", 0, "PianoA830: R3b DISPLAY at-us=1", "", ""),
                          line("WindowServer", 170, "direct-failure summary total=7 command_buffer_failed=7",
                               "com.unixnu.piano.direct", "failure"), json.dumps({"count": 2, "finished": 1})])
        with open(ssh, "w") as f:
            f.write("#!/bin/bash\ncat <<'X'\n" + body + "\nX\n")
        os.chmod(ssh, 0o755)
        runner = os.path.join(self.root, "runner.sh")
        with open(runner, "w") as f:
            f.write(FAKE_RUNNER)
        os.chmod(runner, 0o755)
        os.environ["GBTEST"] = os.path.abspath(__file__)
        out = os.path.join(self.root, "gate")
        rc, text = self.main("run", "pad1", "--out", out, "--runner", runner, "--kit", "S36p42", "--no-raise",
                             "--mem-ssh", ssh)
        self.assertTrue(os.path.exists(os.path.join(out, "attempt1.direct.json")), text)
        rec = json.load(open(os.path.join(out, "attempt2.direct.json")))   # attempt 1's GPU part is VOID (fake latch)
        self.assertEqual(rec["clients"], {"WindowServer": {"command_buffer_failed": 7}})
        self.assertIn("DIRECT direct command_buffer_failed@WindowServer=7", text)


class PredTests(Base):
    """Lead 12-23 16:27: a PRED row classes FLOOR failures as inherited from the installed predecessor or new; the verdict stays
    FAIL (the floor rule is the owner's), and pred-set never touches the floor."""

    def setUp(self):
        super().setUp()
        cu, gu = os.path.join(self.root, "floor-cpu.bin"), os.path.join(self.root, "floor-gpu.bin")
        upload(cu, cpu_doc(2280, 7330, MCW))
        upload(gu, gpu_doc(9330, WL))
        self.main("floor-set", "pad1", "--cpu-upload", cu, "--gpu-upload", gu, "--label", "S36p41")

    main, refj, g = FloorTests.main, FloorTests.refj, FloorTests.g

    def test_inherited_vs_new_and_floor_untouched(self):
        floor0 = self.refj()["pad1"]["floor"]
        pred_wl = dict(WL, **{"Background Blur": int(5520 * 0.92), "Face Tracking": int(5379 * 0.90)})   # pred itself below floor
        up = os.path.join(self.root, "pred-gpu.bin")
        upload(up, gpu_doc(9100, pred_wl))
        rc, text = self.main("pred-set", "pad1", "--gpu-upload", up, "--label", "S36p90 installed", "--note", "W-126")
        self.assertEqual(rc, 0, text)
        self.assertEqual(self.refj()["pad1"]["floor"], floor0)                       # never a floor change
        # Blur within the predecessor's band (inherited); Face 6 % below the predecessor (new)
        wl = dict(pred_wl, **{"Background Blur": int(5520 * 0.92 * 0.995), "Face Tracking": int(5379 * 0.90 * 0.94)})
        v, why, out, _ = self.g([folder(self.root, "a", gpu=wl, mcw=MCW)])
        self.assertEqual(v, "FAIL", why)                                              # verdict unchanged
        text = "\n".join(out)
        self.assertRegex(text, r"FLOOR gpu:Background Blur .*\[FAIL \(floor, inherited from S36p90 installed, see W-126\)")
        self.assertRegex(text, r"FLOOR gpu:Face Tracking .*\[FAIL \(floor, NEW vs S36p90 installed\)")

    def test_no_pred_no_class_and_zero_refused(self):
        wl = dict(WL, **{"Background Blur": int(5520 * 0.9)})
        v, why, out, _ = self.g([folder(self.root, "a", gpu=wl, mcw=MCW)])
        self.assertEqual(v, "FAIL", why)
        self.assertNotIn("inherited", "\n".join(out))
        up = os.path.join(self.root, "pred0.bin")
        upload(up, gpu_doc(9100, dict(WL, **{"Path Tracer": 0})))
        rc, text = self.main("pred-set", "pad1", "--gpu-upload", up, "--label", "bad")
        self.assertEqual(rc, 3, text)
        self.assertNotIn("pred", self.refj()["pad1"])

    def test_pass_unchanged_with_pred(self):
        up = os.path.join(self.root, "pred-gpu.bin")
        upload(up, gpu_doc(9330, WL))
        self.assertEqual(self.main("pred-set", "pad1", "--gpu-upload", up, "--label", "P")[0], 0)
        v, why, _, _ = self.g([folder(self.root, "a", mcw=MCW)])
        self.assertEqual(v, "PASS", why)


class AbVerdictTests(Base):
    def ab(self, ctrl_wl, arm_wl, *extra, arm_score=9330):
        c = folder(self.root, "ctrl", cpu=None, gpu=ctrl_wl)
        a = folder(self.root, "arm", cpu=None, gpu=arm_wl, gpu_score=arm_score)
        md = os.path.join(self.root, "AB-VERDICTS.md")
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = gbgate.main(["ab-verdict", "pad1", "--control", c, "--arm", a, "--name", "X", "--md", md,
                              "--ref", self.ref, *extra])
        return rc, buf.getvalue(), md

    def test_land_needs_no_worse_row_and_target_up(self):
        rc, line, md = self.ab(WL, dict(WL, **{"Fluid Simulation": 9407 * 2}), "--target", "Fluid Simulation")
        self.assertIn("**LAND**", line)
        self.assertEqual(rc, 0)
        self.assertIn("**LAND**", open(md).read())

    def test_any_worse_row_rejects(self):
        rc, line, _ = self.ab(WL, dict(WL, **{"Fluid Simulation": 9407 * 2, "RAW": 15000}), "--target",
                              "Fluid Simulation")
        self.assertIn("**REJECT**", line)
        self.assertIn("RAW 15000 vs 17344", line)
        self.assertEqual(rc, 1)

    def test_worse_row_with_plan_and_total_up_lands_with_plan(self):
        arm = dict(WL, **{"Fluid Simulation": 9407 * 3, "Particle Physics": 6000})
        rc, line, _ = self.ab(WL, arm, "--target", "Fluid Simulation", arm_score=10500)
        self.assertIn("**REJECT**", line)
        self.assertIn("without a recovery plan", line)
        self.assertIn("Particle Physics", line)
        self.assertEqual(rc, 1)
        buf = io.StringIO()
        with redirect_stdout(buf):
            gbgate.main(["plan-add", "pad1", "Particle Physics", "--owner", "GB lane", "--kind", "fix-arm",
                         "--plan", "attribute on pad2", "--until", "S36p42", "--ref", self.ref])
        rc, line, md = self.ab(WL, arm, "--target", "Fluid Simulation", arm_score=10500)
        self.assertIn("**LAND-WITH-PLAN**", line)
        self.assertIn("plan Particle Physics: fix-arm by GB lane", line)
        self.assertEqual(rc, 0)

    def test_planned_worse_row_still_rejects_when_total_not_up(self):
        buf = io.StringIO()
        with redirect_stdout(buf):
            gbgate.main(["plan-add", "pad1", "RAW", "--owner", "GB lane", "--kind", "fix-arm",
                         "--plan", "noise repeat", "--until", "S36p42", "--ref", self.ref])
        rc, line, _ = self.ab(WL, dict(WL, **{"Fluid Simulation": int(9407 * 1.2), "RAW": 9000}), "--target",
                              "Fluid Simulation")
        self.assertIn("**REJECT**", line)
        self.assertEqual(rc, 1)

    def test_neutral_change_without_target_lands(self):
        rc, line, _ = self.ab(WL, dict(WL, **{"RAW": int(17344 * 0.98)}))
        self.assertIn("**LAND**", line)

    def test_revert_culprit(self):
        ctrl = dict(WL, **{"Video Filter": 5680, "Feature Matching": 4233})
        rc, line, _ = self.ab(ctrl, WL, "--mode", "revert", "--target", "Video Filter,Feature Matching")
        self.assertIn("**REVERT-CULPRIT**", line)
        rc, line, _ = self.ab(ctrl, dict(ctrl), "--mode", "revert", "--target", "Video Filter,Feature Matching")
        self.assertIn("**REJECT**", line)

    def test_void_arm_writes_no_line(self):
        c = folder(self.root, "ctrl", cpu=None)
        a = folder(self.root, "arm", cpu=None, gpu_kw={"chill": "TIMEOUT"})
        md = os.path.join(self.root, "AB-VERDICTS.md")
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = gbgate.main(["ab-verdict", "pad1", "--control", c, "--arm", a, "--name", "X", "--md", md,
                              "--ref", self.ref])
        self.assertEqual(rc, 2, buf.getvalue())
        self.assertFalse(os.path.exists(md))


class TargetTests(Base):
    """Owner 12-15 21:3x: TARGET rows = best-known per workload; a workload > 10 % below needs a recovery plan."""

    def main(self, *a):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = gbgate.main(list(a) + ["--ref", self.ref])
        return rc, buf.getvalue()

    def test_gap_to_target_in_every_verdict(self):
        v, why, out, _ = self.grade([folder(self.root, "a", gpu_score=4729)])
        self.assertIn("gap to target: GPU 4729/9329 (-49.3 %)", why)
        self.assertTrue(any(ln.startswith("target gpu:Video Filter 17964 vs 17964") for ln in out), out)

    def test_workload_far_below_target_needs_a_plan(self):
        wl = dict(WL, **{"Video Filter": 5680})
        v, why, _, _ = gbgate.grade("pad1", [folder(self.root, "a", gpu=wl)], self.ref, "S36p42", gpu_tol=100)
        self.assertEqual(v, "FAIL", why)
        self.assertIn("NO-RECOVERY-PLAN gpu:Video Filter", why)
        rc, text = self.main("plan-add", "pad1", "Video Filter", "--owner", "GB lane", "--kind", "revert",
                             "--plan", "REV386 arm decides 386255dad vs argbuf", "--until", "S36p42")
        self.assertEqual(rc, 0, text)
        v, why, out, _ = gbgate.grade("pad1", [folder(self.root, "b", gpu=wl)], self.ref, "S36p42", gpu_tol=100)
        self.assertEqual(v, "PASS", why)
        self.assertTrue(any("recovery gpu:Video Filter: revert by GB lane" in ln for ln in out), out)
        v, why, _, _ = gbgate.grade("pad1", [folder(self.root, "c", gpu=wl)], self.ref, "S36p43", gpu_tol=100)
        self.assertIn("NO-RECOVERY-PLAN gpu:Video Filter", why)          # the plan expired after S36p42

    def test_totals_need_no_plan_and_9pct_needs_none(self):
        wl = dict(WL, **{"RAW": int(17344 * 0.91)})
        v, why, _, _ = gbgate.grade("pad1", [folder(self.root, "a", gpu=wl, gpu_score=5000)], self.ref, "S36p42",
                                   gpu_tol=100)
        self.assertNotIn("NO-RECOVERY-PLAN", why)

    def test_env_plan_needs_evidence(self):
        rc, text = self.main("plan-add", "pad1", "gpu:RAW", "--owner", "x", "--kind", "env", "--plan", "memory",
                             "--until", "S36p42")
        self.assertEqual(rc, 3, text)
        rc, text = self.main("plan-add", "pad1", "gpu:RAW", "--owner", "x", "--kind", "fix-arm", "--plan", "y",
                             "--until", "soon")
        self.assertEqual(rc, 3, text)

    def test_check_prints_target_rows(self):
        out = os.path.join(self.root, "g")
        os.makedirs(out)
        d = folder(self.root, "a")
        v, why, lines, summ = self.grade([d])
        gbgate.write_verdict(out, f"GB-PERF-GATE {v}: {why}", lines, {"verdict": v})
        rc, text = self.main("check", out)
        self.assertIn("target gpu:score 9330 vs 9329", text)
        self.assertIn("gap to target", text)

    def test_ab_line_shows_floor_and_target(self):
        c = folder(self.root, "ctrl", cpu=None, gpu_score=3812)
        a = folder(self.root, "arm", cpu=None, gpu_score=4729)
        rc, text = self.main("ab-verdict", "pad1", "--control", c, "--arm", a, "--name", "NARROW41")
        self.assertIn("total 4729 vs 3812, target 9329 (-49.3 %)", text)


class ForeignCpu(unittest.TestCase):
    """One rule for the CPU and the GPU part: a foreign process above the limit DURING the part, from the sampler's PS lines."""
    CPT = ("PS 100.0 1:Helper=10.00 2:geekbench_aarch64=5.00 3:WindowServer=9.00\n"
           "PS 110.0 1:Helper=12.50 2:geekbench_aarch64=95.00 3:WindowServer=99.10\n"
           "PS 120.0 1:Helper=13.00 2:geekbench_aarch64=190.00 3:WindowServer=99.10\n")
    LOG = ("[+   0.10s d]   Running Photo Editor\n[+  10.00s d]   Running Clang\n"
           "EXIT_RC=0 TOTAL_WALL_S=20.0 END_EPOCH=120.0\n")

    def test_shares(self):
        whole, per = gbgate.foreign_cpu(self.CPT, self.LOG)
        self.assertEqual(whole[0], ("Helper", 15.0))
        self.assertEqual((per["Photo Editor"], per["Clang"]), (("Helper", 25.0), ("Helper", 5.0)))
        self.assertNotIn("geekbench_aarch64", dict(whole)); self.assertNotIn("WindowServer", dict(whole))

    def test_not_recorded(self):
        self.assertIsNone(gbgate.foreign_cpu("GS lvl=1\n", self.LOG))


class CpuClocks(unittest.TestCase):
    """The sampler's CF lines (machdep.piano_cpufreq_state, once a second): clocks, ceiling with its reason, heat, the sampler's own load."""
    # The driver's line as printed on a tablet on 2026-12-25, without the sections the sampler drops.
    REAL = ("c0 now_mhz=384 ceil_mhz=3532 perfcap_mhz=3532 step=-1 bursts=0 burst_ms=0 res_ms=384:2752796,556:49072,748:27564,960:11727,"
            "1152:5880,1363:4112,1555:3047,1785:666110,1996:28717,2227:33058,2400:89418,2745:56293,2918:42743,3072:6429,3321:6372,3532:60357 "
            "limit_mhz=3532 hot_dC=455 lad_dn=2885 lad_up=2844 lad_clr=180 lad_trip=0 scene_step=0 scene_mhz=0 sweep_mhz=0 fw_mhz=384 "
            "demand_mhz=174 lim_min=-1 lim_max=-1 lim_keys=0/0 lim_get=-3 lim_at_ms=966 | c1 now_mhz=4320 ceil_mhz=4320 perfcap_mhz=4320 step=-1 "
            "bursts=0 burst_ms=0 res_ms=1017:2327680,1209:9505,1401:8596,1689:676029,1958:74942,2246:54379,2438:55285,2649:27720,2841:170151,"
            "3072:37673,3283:59183,3513:125553,3801:109631,4089:76366,4204:11653,4320:19336 limit_mhz=4320 hot_dC=529 lad_dn=29552 lad_trip=0 "
            "| power_state=ac-strong charger_mw=9524 lpm_cap=1958 lpm_cap_on=0 soc_pct=100 battery_strict_pct=30 battery_strict=0 "
            "| env skin_policy=1 battery_guard=1 env_step0=-1 env_cap0=0 env_step1=-1 env_cap1=0 batt_mC=35005 env_skin_mC=34460 env_skin_valid=1 "
            "| cool_recovery=1 junction_trip_dC=950 prop_junction=0 c0_jn_stage=nominal c0_jn_clamp=0 c1_jn_stage=nominal c1_jn_clamp=0 "
            "| [3842s] board: batt 35.0 C, charger 34.1 C, conn2 31.2 C, msm 41.3 C, backlight 36.9 C")

    def line(self, t, own, c0, c1, ceil1=4320, perf1=4320, limit1=4320, step1=-1, hot1=500, stage1="nominal", power="ac-strong", lpm=0):
        return (f"CF {t:.3f} own={own:.2f} c0 now_mhz=3532 ceil_mhz=3532 perfcap_mhz=3532 step=-1 bursts=0 burst_ms=0 res_ms=384:{c0[0]},3532:{c0[1]} "
                f"limit_mhz=3532 hot_dC=450 lad_dn=0 | c1 now_mhz=4320 ceil_mhz={ceil1} perfcap_mhz={perf1} step={step1} bursts=0 burst_ms=0 "
                f"res_ms=1017:{c1[0]},2438:{c1[1]},4320:{c1[2]} limit_mhz={limit1} hot_dC={hot1} lad_dn=0 | power_state={power} lpm_cap_on={lpm} "
                f"battery_strict=0 | env env_skin_mC=34460 | cool_recovery=1 c0_jn_stage=nominal c1_jn_stage={stage1}\n")

    LOG = ("Single-Core\n[+   0.00s d]   Running Clang\nMulti-Core\n[+  10.00s d]   Running Clang\n"
           "[+  20.00s d]   Single-Core Score   2395\nEXIT_RC=0 TOTAL_WALL_S=30.0 END_EPOCH=130.0\n")

    def test_the_drivers_real_line(self):
        x = gbgate.cpu_state("CF 1798170725.514 own=1.25 " + self.REAL)
        self.assertEqual((x["power"], x["skin"], x["own"]), ("ac-strong", 34.46, 1.25))
        self.assertEqual((x["clusters"][0]["ceil"], x["clusters"][0]["top"], x["clusters"][0]["why"]), (3532, 3532, None))
        self.assertEqual((x["clusters"][1]["top"], x["clusters"][1]["hot"], len(x["clusters"][1]["levels"])), (4320, 52.9, 16))
        self.assertEqual(x["board"]["msm"], 41.3); self.assertEqual(len(x["board"]), 5)

    def test_reasons_of_a_lowered_ceiling(self):
        why = lambda **k: gbgate.cpu_state(self.line(1, 0, (0, 1), (0, 0, 1), **k))["clusters"][1]["why"]
        self.assertIsNone(why())
        self.assertEqual(why(ceil1=2438, limit1=2438, hot1=951), "thermal limit")
        self.assertEqual(why(ceil1=2438, limit1=2438, stage1="trip"), "thermal limit (trip)")
        self.assertEqual(why(ceil1=2438, perf1=2438, step1=2), "perf cap (envelope step 2)")
        self.assertEqual(why(ceil1=2438, perf1=2438, lpm=1), "perf cap (low-power cap)")
        self.assertEqual(why(ceil1=2438, perf1=2438), "perf cap (no envelope step)")
        self.assertEqual(why(ceil1=2438), "hard or power-source cap")

    def test_a_cut_line_is_no_sample(self):
        for text in ("CF 1.0 own=0.1 ", "CF 1.0 own=0.1 c0 now_mhz=1 ceil_mhz=2", "GS lvl=1", "CF 1.0 own=0.1 " + self.REAL[:250]):
            self.assertIsNone(gbgate.cpu_state(text), text)
        self.assertIsNone(gbgate.cpu_clocks("GS lvl=1\n", self.LOG))
        self.assertIsNone(gbgate.cpu_clocks("CF 100.0 own=0.1 " + self.REAL + "\n", self.LOG))

    def test_windows_means_and_load(self):
        # 100..110 s: cluster 1 at the top, cluster 0 idle; 110..120 s: half 4320 and half 2438 under a thermal limit for the last 5 samples
        cpt, c0, c1 = "", [0, 0], [0, 0, 0]
        for i in range(0, 31):
            low = i > 15 and i <= 20
            cpt += self.line(100 + i, 0.02 * i, c0, c1, ceil1=2438 if low else 4320, limit1=2438 if low else 4320, hot1=951 if low else 600)
            if i < 10: c0[0] += 1000; c1[2] += 1000
            elif i < 15: c0[1] += 1000; c1[2] += 1000
            else: c0[1] += 1000; c1[1] += 1000
        r = gbgate.cpu_clocks(cpt, self.LOG); w = r["windows"]
        self.assertEqual(r["sampler_pct"], 2.0); self.assertEqual(list(w), ["SC Clang", "SC", "MC Clang", "MC"])
        self.assertEqual((w["SC"]["clusters"]["1"]["mean_mhz"], w["SC"]["clusters"]["0"]["mean_mhz"]), (4320, 384))
        self.assertEqual(w["SC"]["clusters"]["1"]["limited_pct"], 0); self.assertEqual(w["SC"]["clusters"]["1"]["why"], "")
        self.assertEqual((w["MC"]["clusters"]["1"]["mean_mhz"], w["MC"]["clusters"]["0"]["mean_mhz"]), (3379, 3532))
        self.assertEqual((w["MC"]["clusters"]["1"]["min_ceil_mhz"], w["MC"]["clusters"]["1"]["limited_pct"]), (2438, 45.5))
        self.assertEqual(w["MC"]["clusters"]["1"]["why"], "thermal limit 45 %")
        self.assertEqual((w["MC"]["hot_C"], w["MC"]["hot_zone"]), (95.1, "cpu cluster 1"))
        text = "\n".join(gbgate.clock_lines(r))
        self.assertIn("the sampler itself 2.0 % of one core", text); self.assertLess(text.index("    MC: "), text.index("    SC Clang: "))

    def test_restarted_counters_are_skipped(self):
        cpt = self.line(100, 0, (0, 5000), (0, 0, 5000)) + self.line(101, 0, (0, 10), (0, 0, 10)) + self.line(102, 0, (0, 1010), (0, 0, 1010))
        self.assertEqual(gbgate.cpu_clocks(cpt, "")["windows"]["all"]["clusters"]["1"]["mean_mhz"], 4320)


class HostOnly(unittest.TestCase):
    def test_the_real_wrapper_is_refused(self):
        args = type("A", (), {"mem_ssh": gbgate.REAL_SSH, "pad": "pad1"})()
        with self.assertRaisesRegex(ValueError, "host-only mode"):
            gbgate.pad_ssh(args)
        args.mem_ssh = "/usr/bin/false"
        self.assertEqual(gbgate.pad_ssh(args), "/usr/bin/false")

    def test_no_run_of_this_suite_names_the_real_wrapper(self):
        with open(__file__) as f:
            self.assertEqual(f.read().count("/tmp/" + "pssh"), 0)


if __name__ == "__main__":
    unittest.main()
