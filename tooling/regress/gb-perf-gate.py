#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""HARD score gate for an installed kit: GB7.1 CPU and GB7.1 Metal against the pad's best-known reference.

    python3 tooling/regress/gb-perf-gate.py run PAD --out DIR --runner RUNNER [--kit LABEL] [--ref FILE] [--lock-held]
    python3 tooling/regress/gb-perf-gate.py grade PAD DIR [DIR2] [--kit LABEL] [--ref FILE]
    python3 tooling/regress/gb-perf-gate.py ref-set PAD cpu|gpu UPLOAD.bin --label TEXT [--ref FILE]
    python3 tooling/regress/gb-perf-gate.py ref-show [--ref FILE]
    python3 tooling/regress/gb-perf-gate.py check DIR        (the verdict a finished `run --out DIR` left; else VOID)

Why (coordinator 12-15 16:2x, owner "怎么越迭代，还越差了"): pad1 went from CPU 2259/7117 (S36p36) to 2043/5495 and GPU
Path Tracer 0 (S36p39) while every install gate stayed green: none of them measured the owner's goal. This one does, as a
HARD step of every install chain, after ws-direct-gate.

`run` drives the GB lane's runner (run-gb71-ab.sh, passed with --runner or GB_PERF_RUNNER) on the INSTALLED kit: both
arms are the installed-defaults profile (every PIANO_* launch variable and PIANO_ALT_NAM_EXEC removed, so Geekbench loads
the system NativeAdrenoMetal bundle), SLICES=0, CPU_RUNS=1, SCORE_PAIRS=1, SCORE_ARMS=A = one CPU run and one Metal run.
The runner's own rules apply: charge hold per run, chill to die <= 42 C, quiet check, settle to max cpufreq hot_dC <= 60 C
(both clusters) after the HID login. A part that is VOID is rerun once in a fresh folder after a fresh chill; VOID again
counts as FAIL.

Validity per run (VOID = not measured): WARM-START (chill timed out), STILL-LATCHED (the GPU latch did not clear before
the start), SETTLE-TIMEOUT, VOID-LATCH (a GPU hard-latch sample during the run), QUIET-FAIL (never started), SPIN (a
process other than WindowServer above --spin-pct in the pre-run TOP5), NO-RESULT (no upload document). WindowServer
load is NOT a VOID: an idle WindowServer that burns CPU is the kit's own behaviour and is measured with it (printed).

Verdict (each pad only against its own reference; references in one JSON file, default GB-PERF-REFERENCE.json in the main
checkout's git-ignored host-check notes):
  FAIL  CPU single-core or multi-core more than --cpu-tol (3 %) below the reference;
  FAIL  any GPU workload scoring 0, or more than --gpu-tol (5 %) below its reference workload;
  FAIL  a part VOID in both attempts;
  PASS  otherwise. A valid run that beats a reference beyond noise raises it (`run`, and `grade --raise`): the CPU
        reference when SC and MC are both >= 2 % higher; the GPU reference when the total is >= 2 % higher and no
        workload failed, each workload keeping its old value unless the new one is more than 3 % higher (a ratchet
        to one lucky run would FAIL later kits on noise). The replaced values go to the reference's history.
Known-pending code FAILs (coordinator 12-15 17:0x, Path Tracer=0 on S36p40 with its fix in S36p41): `known-add` writes a
row for named kits only; a matching failure is logged `KNOWN-FIXED-IN <kit> <reason>` and does not count; when only
known rows fail the verdict is FAIL-KNOWN (the next kit is not blocked if it carries the fix). Never for later kits.
KNOWN-OPEN rows (coordinator 12-15 18:3x, Photo Editor MC -74 % since the S36p38/39 userland, open, expires at S36p42): `known-add
--kind cpu --section mc --open` for one CPU workload: the CPU MC limit is then judged on the geomean of the OTHER MC workloads
against the reference's (the collapsed workload logged `KNOWN-OPEN <reason>`); the rest of the CPU (SC, the other MC
workloads) still has to be within limits. A bounded uniform row (`--kind cpu --cond uniform --bound 7 --section all
--open`, coordinator 12-15 18:4x: SC and the other MC workloads -5 %, lead c1 never at 4320 MHz) excuses a CPU section
down to -BOUND % only (after the workload row, on the other workloads); worse is still a FAIL. Kits listed in the
reference's `no_raise_kits` never raise a reference.
Prints one line `GB-PERF-GATE PASS|FAIL|FAIL-KNOWN|VOID: why` (VOID only from `grade` while a rerun is still due).
Exit 0 PASS, 1 FAIL, 2 VOID, 3 usage or harness error, 4 FAIL-KNOWN.

Fail-closed (coordinator 12-15 17:5x, after S36p40's gate was HUP'd mid-Metal when Terminal.app quit and the post logged
`exit rc=0 gate=0` over an empty verdict file): `run` writes a provisional VOID verdict before the first attempt, so a
killed gate leaves VOID, never an empty file; SIGHUP/SIGTERM/SIGINT stop the runner (its own process group gets SIGTERM,
so its EXIT trap restores the pad), then write VOID and exit 2; each attempt's runner record (ATTEMPT.runner beside the
folder) must end with rc=0, else every part of that attempt is VOID (RUNNER-KILLED / RUNNER-RC / RUNNER-INCOMPLETE).
A missing part (no upload) is VOID (NO-RESULT). `check DIR` reads the verdict files and answers VOID for a missing,
provisional or inconsistent verdict: callers PASS only on `check` PASS.
"""
import argparse
import datetime
import glob
import json
import os
import re
import signal
import subprocess
import sys

PLAIN = ("PIANO_IOKIT_COHERENCY=- PIANO_METAL_DIRECT=- PIANO_METAL_DIRECT_COMPUTE=- PIANO_METAL_DIRECT_RENDER=- "
         "PIANO_METAL_DIRECT_RT=- PIANO_DIRECT_UCHE_BARRIER=- PIANO_DIRECT_MERGE_PASSES=- "
         "PIANO_DIRECT_PIPELINE_DISPATCHES=- PIANO_DIRECT_PIPELINE_PASSES=- PIANO_DIRECT_COALESCE_COMMANDS=- "
         "PIANO_DIRECT_GRID_PARTITION=- PIANO_DIRECT_PACK_TILE_PAYLOAD=- PIANO_DIRECT_COMPUTE_DEPTH=- "
         "PIANO_DIRECT_MAX_DISPATCHES=- PIANO_DIRECT_MAX_ENCODER_DISPATCHES=- PIANO_DIRECT_SHADER_CACHE=- "
         "PIANO_DIRECT_SHADER_CACHE_DIR=- TU_DARWIN_VIRTGPU=- PIANO_ALT_NAM_EXEC=- PIANO_METAL_DIRECT_STATS=1")
CPU_TOL = 3.0
GPU_TOL = 5.0
SPIN_PCT = 20.0
RUNNER_STOP_S = 180     # a stopped runner's EXIT trap restores the pad (sysctls, charge hold, mds); give it time
EXIT = {"PASS": 0, "FAIL": 1, "VOID": 2, "FAIL-KNOWN": 4}


def main_checkout():
    here = os.path.dirname(os.path.abspath(__file__))
    try:
        common = subprocess.run(["git", "-C", here, "rev-parse", "--path-format=absolute", "--git-common-dir"],
                                capture_output=True, text=True, check=True).stdout.strip()
        return os.path.dirname(common)
    except (OSError, subprocess.CalledProcessError):
        return os.path.normpath(os.path.join(here, "..", ".."))


def default_ref():
    return os.path.join(main_checkout(), "private", "host-checks", "GB-PERF-REFERENCE.json")


# --- Geekbench 7.1 upload documents -------------------------------------------------------------------------------

def load_doc(path):
    """The result JSON of a GB7.1 upload body (multipart field "document")."""
    with open(path, "rb") as f:
        raw = f.read()
    first = raw.lstrip().split(b"\n", 1)[0].strip()
    boundary = first if first.startswith(b"--") else b"--0xKhTmLbOuNdArY"
    for part in raw.split(boundary):
        if b'name="document"' not in part:
            continue
        sep = b"\r\n\r\n" if b"\r\n\r\n" in part else b"\n\n"
        return json.loads(part.split(sep, 1)[1].strip())
    raise ValueError(f"{path}: no document field")


def cpu_scores(doc):
    out = {"sc": int(doc.get("score") or 0), "mc": int(doc.get("multicore_score") or 0)}
    for sec in doc.get("sections", []):
        key = {"Single-Core": "sc_workloads", "Multi-Core": "mc_workloads"}.get(sec.get("name"))
        if key:
            out[key] = {w["name"]: int(w.get("score") or 0) for w in sec.get("workloads", [])}
    return out


def ref_cpu_workloads(ref, section):
    """The CPU reference's per-workload scores for `section` (sc|mc): stored in the entry, else read from its source
    upload; {} when neither is available."""
    key = f"{section}_workloads"
    if ref.get(key):
        return ref[key]
    try:
        return cpu_scores(load_doc(ref["source"])).get(key, {})
    except (OSError, ValueError, KeyError):
        return {}


def geomean_pct(new, old, skip):
    """Geomean of new/old over the workloads both have, except `skip`, as a percent change; None if none."""
    import math
    logs = [math.log(new[n] / old[n]) for n in old if n != skip and n in new and new[n] > 0 and old[n] > 0]
    return (math.exp(sum(logs) / len(logs)) - 1) * 100 if logs else None


def gpu_scores(doc):
    wl = {}
    for sec in doc.get("sections", []):
        for w in sec.get("workloads", []):
            wl[w["name"]] = int(w.get("score") or 0)
    return {"score": int(doc.get("score") or 0), "workloads": wl}


# --- one attempt folder of the runner ------------------------------------------------------------------------------

def _read(path):
    try:
        with open(path, errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def top5(text):
    """[(process, pct)] from the last TOP5 line of a quiet-check file."""
    lines = [ln for ln in text.splitlines() if "TOP5" in ln]
    if not lines:
        return []
    out = []
    for item in lines[-1].split("TOP5", 1)[1].split(";"):
        m = re.match(r"\s*(.+?)\s+(-?[\d.]+)\s*$", item)
        if m:
            out.append((m.group(1).strip(), float(m.group(2))))
    return out


def runner_record(d):
    """The VOID reason from the attempt's runner record (written by `run` beside the folder), or None. A folder
    without a record (graded by hand) has none. rc=0 is the only clean end: a signal, a timeout, any other rc or a
    record without an rc line (the gate itself was killed while the runner ran) voids every part of that attempt."""
    rec = _read(d.rstrip("/") + ".runner")
    if not rec:
        return None
    m = re.findall(r"^rc=(\S+)", rec, re.M)
    if not m:
        return "RUNNER-INCOMPLETE (no rc: the gate or the runner was killed)"
    rc = m[-1]
    if rc == "0":
        return None
    if rc.startswith("killed") or rc == "timeout" or (rc.lstrip("-").isdigit() and (int(rc) < 0 or int(rc) >= 128)):
        return f"RUNNER-KILLED (rc={rc})"
    return f"RUNNER-RC {rc}"


def run_part(d, kind, spin_pct=SPIN_PCT):
    """kind cpu|gpu -> dict(valid, why, scores, evidence) for the first run of that kind in folder d."""
    pat = "score-cpu1-" if kind == "cpu" else "score1-"
    ups = sorted(glob.glob(os.path.join(d, f"[0-9][0-9]b-gb71-{pat}*-upload.bin")))
    driver = _read(os.path.join(d, "00-driver.log"))
    res = {"dir": d, "kind": kind, "valid": False, "why": [], "scores": None, "evidence": {}}
    rstate = runner_record(d)
    if rstate:
        res["why"].append(rstate)
    if not ups:
        m = re.search(rf"QUIET-FAIL ({re.escape(pat)}\S*)", driver)
        res["why"].append("QUIET-FAIL" if m else "NO-RESULT")
        return res
    up = ups[0]
    nn = os.path.basename(up)[:2]
    tag = os.path.basename(up)[len(nn) + len("b-gb71-"):-len("-upload.bin")]
    res["evidence"]["upload"] = up
    try:
        doc = load_doc(up)
    except (OSError, ValueError) as e:
        res["why"].append(f"NO-RESULT ({e})")
        return res
    res["scores"] = cpu_scores(doc) if kind == "cpu" else gpu_scores(doc)
    if (kind == "cpu" and not res["scores"]["sc"]) or (kind == "gpu" and not res["scores"]["score"]):
        res["why"].append("NO-RESULT (score 0)")
    chill = _read(os.path.join(d, f"{nn}-chill-{tag}.txt"))
    m = re.search(r"\[chill:\S+\] (REACHED|TIMEOUT) elapsed=(\d+)s (.*)", chill)
    res["evidence"]["chill"] = m.group(0).strip()[:200] if m else "no chill line"
    if not m:
        res["why"].append("NO-CHILL-RECORD")
    elif m.group(1) == "TIMEOUT":
        res["why"].append("WARM-START")
    if "STILL-LATCHED" in chill:
        res["why"].append("STILL-LATCHED")
    if re.search(r"^SETTLE-TIMEOUT ", chill, re.M):
        res["why"].append("SETTLE-TIMEOUT")
    elif not re.search(r"^SETTLE ", chill, re.M):
        res["evidence"]["settle"] = "no settle line (runner without settle, or SETTLE_MAX_S=0)"
    if "QUIET-WAIVED" in chill or "QUIET-WAIVED" in driver:
        res["why"].append("QUIET-WAIVED")
    m = re.search(r"^SETTLE[^\n]*", chill, re.M)
    if m:
        res["evidence"]["settle"] = m.group(0)[:160]
    m = re.search(r"^POST-TEMPS[^\n]*", chill, re.M)
    if m:
        res["evidence"]["post_temps"] = m.group(0)[:160]
    quiet = _read(os.path.join(d, f"{nn}-quiet-{tag}.txt"))
    t5 = top5(quiet)
    res["evidence"]["top5"] = "; ".join(f"{p} {v:g}" for p, v in t5) or "no TOP5"
    # Apple's XProtect scanners (12-15: XProtectRemediatorAdload at a full core on an idle S41 desktop). Recorded from the quiet
    # check's XPROTECT line ("<sum %CPU> <procs> <busiest>"); above --spin-pct it is a spinner like any other (never killed).
    xp = [ln for ln in quiet.splitlines() if "XPROTECT " in ln]
    m = re.search(r"XPROTECT\s+([\d.]+)\s+(\d+)\s*(\S*)", xp[-1]) if xp else None
    if m:
        res["evidence"]["xprotect"] = f"{float(m.group(1)):g} % ({m.group(2)} proc{', ' + m.group(3) if m.group(3) not in ('', '-') else ''})"
        if float(m.group(1)) > spin_pct and not any("XProtect" in p for p, _ in t5):
            res["why"].append(f"SPIN XProtect={float(m.group(1)):g}%")
    else:
        res["evidence"]["xprotect"] = "not recorded"
    ws = max([v for p, v in t5 if p == "WindowServer"] or [0.0])
    res["evidence"]["windowserver_pct"] = ws
    spinners = [(p, v) for p, v in t5 if p not in ("WindowServer", "kernel_task") and v > spin_pct]
    if spinners:
        res["why"].append("SPIN " + ",".join(f"{p}={v:g}%" for p, v in spinners))
    cpt = _read(os.path.join(d, f"{nn}c-cp-timing-{tag}.log"))
    gs = [ln for ln in cpt.splitlines() if ln.startswith("GS ")]
    hard = sum(1 for ln in gs if " latched=1" in ln or " why=hard" in ln)
    res["evidence"]["gs_samples"] = len(gs)
    res["evidence"]["latch_samples"] = hard
    if hard:
        res["why"].append(f"VOID-LATCH ({hard} samples)")
    elif kind == "gpu" and not gs:
        res["why"].append("NO-THERMAL-DATA")
    power = _read(os.path.join(d, f"{nn}-power-{tag}.txt")).replace("\n", " ").strip()
    res["evidence"]["power"] = power[:160]
    res["valid"] = not res["why"]
    return res


# --- references ----------------------------------------------------------------------------------------------------

def load_ref(path):
    if not os.path.exists(path):
        return {}
    with open(path) as f:
        return json.load(f)


def save_ref(path, ref):
    tmp = path + ".new"
    with open(tmp, "w") as f:
        json.dump(ref, f, indent=1, sort_keys=True)
        f.write("\n")
    os.replace(tmp, path)


def ref_entry(kind, scores, label, source):
    e = {"label": label, "source": source, "set": datetime.datetime.now().strftime("%Y-%m-%d %H:%M")}
    e.update(scores)
    return e


def pct(new, old):
    return (new - old) * 100.0 / old if old else 0.0


def grade_cpu(part, ref, tol, known=()):
    """known: KNOWN-OPEN CPU rows for this kit, dicts with section (sc|mc|all), workload, cond (below|uniform), bound,
    label. A failing section is excused when (1) its collapsed known workload explains it (the geomean of its other
    workloads is within the limit), or (2) a bounded uniform row covers what remains (down to -bound %). Else FAIL."""
    fails, lines = [], []
    if not ref:
        return ["no CPU reference for this pad"], lines
    s = part["scores"]
    for k, name in (("sc", "SC"), ("mc", "MC")):
        d = pct(s[k], ref[k])
        lines.append(f"cpu {name} {s[k]} vs {ref[k]} ({d:+.1f} %)")
        if d >= -tol:
            continue
        text = f"CPU {name} {s[k]} is {d:+.1f} % vs {ref[k]} (limit -{tol:g} %)"
        mine = [r for r in known if r.get("section") in (k, "all")]
        eff, labels, notes = d, [], []
        for r in (r for r in mine if r.get("cond") == "below"):
            wl = r["workload"]
            new, old = s.get(f"{k}_workloads", {}), ref_cpu_workloads(ref, k)
            if wl not in new or wl not in old:
                lines.append(f"  known-open {name} {wl}: no per-workload score in the run or the reference; not applied")
                continue
            wd = pct(new[wl], old[wl])
            rest = geomean_pct(new, old, wl)
            lines.append(f"  {name} {wl} {new[wl]} vs {old[wl]} ({wd:+.1f} %); the other {name} workloads "
                         + (f"{rest:+.1f} % (geomean)" if rest is not None else "n/a"))
            if wd < -tol and rest is not None:
                eff = rest
                labels.append(r["label"])
                notes.append(f"{wl} {wd:+.1f} %, the other {name} workloads {rest:+.1f} %")
                break
        uni = [r for r in mine if r.get("cond") == "uniform"]
        if eff < -tol and uni:
            bound = min(float(r.get("bound") or 0) for r in uni)
            if eff >= -bound:
                labels.append(uni[0]["label"])
                notes.append(f"{name} {eff:+.1f} % within the known-open bound -{bound:g} %")
                eff = 0.0
            else:
                notes.append(f"{name} {eff:+.1f} % is beyond the known-open bound -{bound:g} %")
        if labels and eff >= -tol:
            fails.append(f"{' + '.join(labels)} ({text}; {'; '.join(notes)})")
        else:
            fails.append(text + (f" [{'; '.join(notes)}: still beyond the limit]" if notes else ""))
    return fails, lines


def grade_gpu(part, ref, tol):
    fails, lines = [], []
    if not ref:
        return ["no GPU reference for this pad"], lines
    s = part["scores"]
    lines.append(f"gpu score {s['score']} vs {ref['score']} ({pct(s['score'], ref['score']):+.1f} %)")
    for name, rv in ref["workloads"].items():
        v = s["workloads"].get(name)
        if v is None:
            fails.append(f"GPU {name} missing")
            lines.append(f"gpu {name:<18} missing vs {rv}")
            continue
        d = pct(v, rv)
        lines.append(f"gpu {name:<18} {v:>6} vs {rv:>6} ({d:+.1f} %)")
        if v == 0:
            fails.append(f"GPU {name} = 0")
        elif d < -tol:
            fails.append(f"GPU {name} {v} is {d:+.1f} % vs {rv} (limit -{tol:g} %)")
    return fails, lines


RAISE_PCT = 2.0      # a reference moves only on a gain beyond run-to-run noise (GB lane 12-15: GPU total +-0.4 %,
WORKLOAD_KEEP_PCT = 3.0  # CPU +-1..2 %, single GPU workloads 3..5 %); a workload keeps its old value unless 3 % higher


def maybe_raise(ref_all, pad, cpu, gpu, kit, gpu_fails, out):
    """Raise the pad's references that a valid run beat beyond noise; returns the list of raised kinds.

    CPU: only when SC and MC are both >= RAISE_PCT above the reference (both values move). GPU: only when the total is
    >= RAISE_PCT above and no workload failed; each workload then keeps its old value unless the new one is more than
    WORKLOAD_KEEP_PCT higher, so the per-workload bar never sits at one run's lucky maximum."""
    raised = []
    padref = ref_all.setdefault(pad, {})
    if kit in ref_all.get("no_raise_kits", []):
        out.append(f"no reference raise: {kit} is listed in no_raise_kits")
        return raised
    if cpu and cpu["valid"]:
        r, s = padref.get("cpu"), cpu["scores"]
        if r and pct(s["sc"], r["sc"]) >= RAISE_PCT and pct(s["mc"], r["mc"]) >= RAISE_PCT:
            hist = r.pop("history", [])
            hist.append({k: r[k] for k in ("label", "source", "set", "sc", "mc") if k in r})
            padref["cpu"] = ref_entry("cpu", s, kit, cpu["evidence"]["upload"])
            padref["cpu"]["history"] = hist
            raised.append("cpu")
    if gpu and gpu["valid"] and not gpu_fails:
        r, s = padref.get("gpu"), gpu["scores"]
        if r and pct(s["score"], r["score"]) >= RAISE_PCT:
            hist = r.pop("history", [])
            hist.append({k: r[k] for k in ("label", "source", "set", "score", "workloads")})
            wl = {}
            for name, old in r["workloads"].items():
                new = s["workloads"].get(name, old)
                wl[name] = new if pct(new, old) > WORKLOAD_KEEP_PCT else old
            for name, new in s["workloads"].items():
                wl.setdefault(name, new)
            padref["gpu"] = ref_entry("gpu", {"score": s["score"], "workloads": wl}, kit, gpu["evidence"]["upload"])
            padref["gpu"]["history"] = hist
            raised.append("gpu")
    for k in raised:
        out.append(f"RAISED {pad} {k} reference to {kit}: "
                   + (f"{padref[k]['sc']}/{padref[k]['mc']}" if k == "cpu" else f"{padref[k]['score']}"))
    return raised


def pick(parts):
    """The first valid part, else the last attempt's (VOID) part."""
    for p in parts:
        if p["valid"]:
            return p
    return parts[-1]


def known_rows(padref, kit):
    """Known-pending code FAILs for this kit: [(kind, workload, cond, fixed_in, reason)]. An entry applies only to
    the kits it names, so it can never hide the same failure on a later kit."""
    rows = []
    for k in padref.get("known", []):
        if kit in k.get("kits", []):
            rows.append((k["kind"], k["workload"], k["cond"], k["fixed_in"], k["reason"], k.get("section", ""),
                         k.get("bound")))
    return rows


def known_label(fixed_in, reason):
    return f"KNOWN-OPEN {reason}" if fixed_in == "OPEN" else f"KNOWN-FIXED-IN {fixed_in} {reason}"


def grade(pad, dirs, ref_path, kit, cpu_tol=CPU_TOL, gpu_tol=GPU_TOL, spin_pct=SPIN_PCT, final=True, do_raise=False):
    """Returns (verdict, why, report lines, summary dict). final=False: a part VOID in every attempt is VOID (rerun
    due); final=True: it is a FAIL. A failure listed as known-pending for this kit (reference "known" rows) is logged
    as `KNOWN-FIXED-IN <kit> <reason>` and does not count; when it is the only failure the verdict is FAIL-KNOWN."""
    ref_all = load_ref(ref_path)
    padref = ref_all.get(pad, {})
    known = known_rows(padref, kit)
    out = [f"# gb-perf-gate {pad} kit={kit} attempts={len(dirs)} ref={ref_path}"]
    cpu = pick([run_part(d, "cpu", spin_pct) for d in dirs])
    gpu = pick([run_part(d, "gpu", spin_pct) for d in dirs])
    fails, voids, known_hit = [], [], []
    gpu_fails = []

    def is_known(text):
        if text.startswith("KNOWN-"):       # already labelled by grade_cpu (a KNOWN-OPEN CPU row)
            return text
        for kind, wl, cond, fixed_in, reason, _sec, _bound in known:
            if kind == "gpu" and cond == "zero" and text.startswith(f"GPU {wl} = 0"):
                return f"{known_label(fixed_in, reason)} ({text})"
            if kind == "gpu" and cond == "below" and text.startswith(f"GPU {wl} ") and " % vs " in text:
                return f"{known_label(fixed_in, reason)} ({text})"
        return None

    def add(texts):
        for t in texts:
            k = is_known(t)
            (known_hit.append(k) if k else fails.append(t))

    for part in (cpu, gpu):
        ev = part["evidence"]
        out.append(f"{part['kind']}: {'VALID' if part['valid'] else 'VOID ' + ', '.join(part['why'])} "
                   f"({os.path.basename(part['dir'])}) chill: {ev.get('chill', '-')}")
        out.append(f"  settle: {ev.get('settle', '-')} | latch samples {ev.get('latch_samples', '-')}"
                   f" of {ev.get('gs_samples', '-')} | WindowServer pre-run {ev.get('windowserver_pct', '-')} %")
        out.append(f"  TOP5: {ev.get('top5', '-')} | XProtect pre-run: {ev.get('xprotect', '-')} | power: {ev.get('power', '-')}")
        if not part["valid"]:
            voids.append(f"{part['kind']} VOID ({', '.join(part['why'])})")
            if part["kind"] == "gpu" and part["scores"]:
                # A workload at 0 is broken, not slow: no thermal state explains it, so it FAILs a VOID run too.
                s = part["scores"]
                out.append(f"  (VOID run, information only) gpu score {s['score']}: "
                           + " ".join(f"{n.split()[0]}={v}" for n, v in s["workloads"].items()))
                zero = [n for n, v in s["workloads"].items() if v == 0]
                add(f"GPU {n} = 0 (in a VOID run: a 0 is not thermal)" for n in zero)
                gpu_fails = gpu_fails + zero
            continue
        if part["kind"] == "cpu":
            f, lines = grade_cpu(part, padref.get("cpu"), cpu_tol,
                                 [{"section": sec, "workload": wl, "cond": c, "bound": b, "label": known_label(fi, rs)}
                                  for kd, wl, c, fi, rs, sec, b in known if kd == "cpu"])
        else:
            f, lines = grade_gpu(part, padref.get("gpu"), gpu_tol)
            gpu_fails = f
        out.extend("  " + ln for ln in lines)
        add(f)
    for k in ("cpu", "gpu"):
        r = padref.get(k)
        out.append(f"ref {k}: " + (f"{r.get('label')} " + (f"{r['sc']}/{r['mc']}" if k == "cpu" else f"{r['score']}")
                                   + f" ({r.get('source')})" if r else "none"))
    out.extend(known_hit)
    if voids and final:
        fails.extend(v + " in every attempt (counts as FAIL)" for v in voids)
    summary = {"pad": pad, "kit": kit, "attempts": dirs, "cpu": cpu, "gpu": gpu, "fails": fails, "voids": voids,
               "known": known_hit}
    if fails:
        verdict, why = "FAIL", "; ".join(fails + known_hit)
    elif voids:
        verdict, why = "VOID", "; ".join(voids) + " (rerun once cold)"
    elif known_hit:
        verdict = "FAIL-KNOWN"
        why = ("only known-pending code FAILs: " + "; ".join(known_hit)
               + f"; rest within limits (CPU {cpu['scores']['sc']}/{cpu['scores']['mc']}, GPU {gpu['scores']['score']})")
    else:
        verdict = "PASS"
        why = (f"CPU {cpu['scores']['sc']}/{cpu['scores']['mc']}, GPU {gpu['scores']['score']} on {kit}"
               f" (refs: CPU {padref['cpu']['sc']}/{padref['cpu']['mc']}, GPU {padref['gpu']['score']})")
    if do_raise and verdict != "VOID":
        raised = maybe_raise(ref_all, pad, cpu, gpu, kit, gpu_fails, out)
        if raised:
            save_ref(ref_path, ref_all)
        summary["raised"] = raised
    return verdict, why, out, summary


def cmd_known_add(args):
    ref_all = load_ref(args.ref)
    padref = ref_all.setdefault(args.pad, {})
    if args.kind == "cpu" and args.section not in ("sc", "mc", "all"):
        print("known-add: --kind cpu needs --section sc|mc|all")
        return 3
    if args.cond == "uniform" and (args.kind != "cpu" or not args.bound or args.bound <= 0):
        print("known-add: --cond uniform is a CPU row and needs --bound PCT (> 0)")
        return 3
    fixed_in = "OPEN" if args.open else args.fixed_in
    if not fixed_in:
        print("known-add: give --fixed-in KIT or --open")
        return 3
    row = {"kind": args.kind, "workload": args.workload, "cond": args.cond, "kits": args.kits.split(","),
           "fixed_in": fixed_in, "reason": args.reason,
           "set": datetime.datetime.now().strftime("%Y-%m-%d %H:%M")}
    if args.kind == "cpu":
        row["section"] = args.section
    if args.cond == "uniform":
        row["bound"] = args.bound
    padref.setdefault("known", []).append(row)
    save_ref(args.ref, ref_all)
    print(f"{args.pad} known: {args.kind.upper()} {args.section + ' ' if args.kind == 'cpu' else ''}{args.workload} "
          f"{args.cond} on {args.kits} -> {known_label(fixed_in, args.reason)}")
    return 0


# --- runner --------------------------------------------------------------------------------------------------------

def runner_env(pad, run_dir, cpu_runs, score_pairs, lock_held):
    env = dict(os.environ)
    env.update({
        "PAD": pad, "RUN_DIR": run_dir, "VA": "DL@inst", "VB": "DL@inst2",
        "ARM_ENV_inst": PLAIN, "ARM_ENV_inst2": PLAIN,
        "SLICES": "0", "WARM": "0", "CPU_RUNS": str(cpu_runs), "SCORE_PAIRS": str(score_pairs), "SCORE_ARMS": "A",
        "CHILL_DIE_C": "42.0", "SETTLE_HOT_DC": "600", "SETTLE_MAX_S": "300",
    })
    if lock_held:
        env.update({"LOCK_PREHELD": "1", "KEEP_LOCK": "1"})
    return env


class GateKilled(Exception):
    pass


def _on_signal(signum, _frame):
    raise GateKilled(signal.Signals(signum).name)


def _stop_runner(p, log, why):
    """SIGTERM the runner's process group (its EXIT trap restores the pad), wait for the restore, then SIGKILL."""
    try:
        os.killpg(p.pid, signal.SIGTERM)
    except (ProcessLookupError, PermissionError):
        return
    try:
        p.wait(timeout=RUNNER_STOP_S)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
        p.wait()
    log.write(f"== {datetime.datetime.now():%F %T} runner stopped ({why}), rc={p.returncode}\n")
    log.flush()


def _record(run_dir, text):
    with open(run_dir.rstrip("/") + ".runner", "a") as f:
        f.write(text + "\n")


def run_attempt(args, run_dir, cpu_runs, score_pairs, log):
    lock = f"/tmp/{args.pad}.lock"
    if args.lock_held and not os.path.isdir(lock):
        # The caller's lock went away (the runner drops a pre-held lock when the pad does not answer): take it again.
        try:
            os.mkdir(lock)
        except FileExistsError:
            pass
    env = runner_env(args.pad, run_dir, cpu_runs, score_pairs, args.lock_held)
    log.write(f"== {datetime.datetime.now():%F %T} runner {args.runner} RUN_DIR={run_dir} CPU_RUNS={cpu_runs} "
              f"SCORE_PAIRS={score_pairs}\n")
    log.flush()
    _record(run_dir, f"start {datetime.datetime.now():%F %T} CPU_RUNS={cpu_runs} SCORE_PAIRS={score_pairs}")
    # Own session: a hangup of the caller's terminal reaches the gate, not the runner; the gate stops it cleanly.
    p = subprocess.Popen(["/bin/bash", args.runner], env=env, stdin=subprocess.DEVNULL, stdout=log,
                         stderr=subprocess.STDOUT, start_new_session=True)
    try:
        p.wait(timeout=args.timeout)
        rc = str(p.returncode) if p.returncode >= 0 else f"killed-{signal.Signals(-p.returncode).name}"
    except subprocess.TimeoutExpired:
        _stop_runner(p, log, "timeout")
        rc = "timeout"
    except GateKilled as e:
        for sig in (signal.SIGHUP, signal.SIGTERM, signal.SIGINT):
            signal.signal(sig, signal.SIG_IGN)
        _stop_runner(p, log, f"gate got {e}")
        _record(run_dir, f"rc=killed-{e}")
        raise
    _record(run_dir, f"rc={rc}")
    log.write(f"== {datetime.datetime.now():%F %T} runner rc={rc}\n")
    log.flush()
    return rc


def write_verdict(out, line, lines, data):
    os.makedirs(out, exist_ok=True)
    for name, body in (("gb-perf-gate.txt", line + "\n" + "\n".join(lines) + "\n"),
                       ("gb-perf-gate.json", json.dumps(data, indent=1, default=str))):
        tmp = os.path.join(out, name + ".tmp")
        with open(tmp, "w") as f:
            f.write(body)
        os.replace(tmp, os.path.join(out, name))


def cmd_run(args):
    runner = args.runner or os.environ.get("GB_PERF_RUNNER")
    if not runner or not os.path.isfile(runner):
        print("GB-PERF-GATE FAIL: harness: no runner (--runner or GB_PERF_RUNNER)")
        return 3
    args.runner = runner
    ref_all = load_ref(args.ref)
    if not ref_all.get(args.pad, {}).get("cpu") or not ref_all.get(args.pad, {}).get("gpu"):
        print(f"GB-PERF-GATE FAIL: harness: no CPU+GPU reference for {args.pad} in {args.ref}")
        return 3
    os.makedirs(args.out, exist_ok=True)
    started = f"{datetime.datetime.now():%F %T}"
    # Provisional verdict first: a gate killed from here on leaves VOID, never an empty or missing file.
    write_verdict(args.out, f"GB-PERF-GATE VOID: harness: gate started {started}, no final verdict (killed or running)",
                  [], {"verdict": "VOID", "incomplete": True, "started": started, "pad": args.pad, "kit": args.kit})
    old = {sig: signal.signal(sig, _on_signal) for sig in (signal.SIGHUP, signal.SIGTERM, signal.SIGINT)}
    dirs = []
    try:
        with open(os.path.join(args.out, "gate-runner.log"), "a") as log:
            d1 = os.path.join(args.out, "attempt1")
            dirs.append(d1)
            run_attempt(args, d1, 1, 1, log)
            verdict, why, out, summary = grade(args.pad, dirs, args.ref, args.kit, args.cpu_tol, args.gpu_tol,
                                               args.spin_pct, final=False)
            if verdict == "VOID" and not args.no_rerun:
                cpu_void = not summary["cpu"]["valid"]
                gpu_void = not summary["gpu"]["valid"]
                d2 = os.path.join(args.out, "attempt2")
                dirs.append(d2)
                run_attempt(args, d2, 1 if cpu_void else 0, 1 if gpu_void else 0, log)
    except GateKilled as e:
        line = (f"GB-PERF-GATE VOID: harness: gate killed by {e} during {os.path.basename(dirs[-1]) if dirs else 'start'}"
                f" (runner stopped, its restore ran); rerun the gate")
        print(line)
        write_verdict(args.out, line, [], {"verdict": "VOID", "killed": str(e), "started": started, "attempts": dirs,
                                           "pad": args.pad, "kit": args.kit})
        return 2
    finally:
        for sig, h in old.items():
            signal.signal(sig, h)
    return finish(args, dirs)


def finish(args, dirs):
    verdict, why, out, summary = grade(args.pad, dirs, args.ref, args.kit, args.cpu_tol, args.gpu_tol, args.spin_pct,
                                       final=not getattr(args, "not_final", False), do_raise=args.do_raise)
    line = f"GB-PERF-GATE {verdict}: {why}"
    print(line)
    print("\n".join(out))
    if getattr(args, "out", None):
        write_verdict(args.out, line, out, {"verdict": verdict, "why": why, **summary})
    return EXIT[verdict]


def cmd_check(args):
    """The verdict a finished `run --out DIR` left. Missing, provisional (incomplete/killed) or inconsistent files are
    VOID (exit 2): a caller PASSes only on PASS here, never on an exit code alone."""
    js, tx = os.path.join(args.dir, "gb-perf-gate.json"), os.path.join(args.dir, "gb-perf-gate.txt")
    try:
        with open(js) as f:
            data = json.load(f)
        with open(tx) as f:
            first = f.readline().strip()
    except (OSError, ValueError) as e:
        print(f"GB-PERF-GATE VOID: harness: no verdict in {args.dir} ({e.__class__.__name__}): the gate did not finish")
        return 2
    v = data.get("verdict")
    if data.get("incomplete") or data.get("killed") or v not in EXIT or not first.startswith(f"GB-PERF-GATE {v}:"):
        print(f"GB-PERF-GATE VOID: harness: no final verdict in {args.dir} ({first[:200] or 'empty verdict line'})")
        return 2
    print(first)
    return EXIT[v]


def cmd_grade(args):
    for d in args.dirs:
        if not os.path.isdir(d):
            print(f"GB-PERF-GATE FAIL: harness: no folder {d}")
            return 3
    return finish(args, args.dirs)


def cmd_ref_set(args):
    doc = load_doc(args.upload)
    ref_all = load_ref(args.ref)
    scores = cpu_scores(doc) if args.kind == "cpu" else gpu_scores(doc)
    old = ref_all.setdefault(args.pad, {}).get(args.kind)
    entry = ref_entry(args.kind, scores, args.label, args.upload)
    if old:
        hist = old.pop("history", [])
        hist.append({k: v for k, v in old.items() if k != "workloads"})
        entry["history"] = hist
    ref_all[args.pad][args.kind] = entry
    save_ref(args.ref, ref_all)
    print(f"{args.pad} {args.kind} reference = {args.label}: "
          + (f"{scores['sc']}/{scores['mc']}" if args.kind == "cpu" else f"{scores['score']}"))
    return 0


def cmd_ref_show(args):
    ref_all = load_ref(args.ref)
    for pad, kinds in sorted(ref_all.items()):
        for k, r in sorted(kinds.items()):
            if k == "known":
                for row in r:
                    print(f"{pad} known: GPU {row['workload']} {row['cond']} on {','.join(row['kits'])} -> "
                          f"KNOWN-FIXED-IN {row['fixed_in']} {row['reason']}")
                continue
            v = f"{r['sc']}/{r['mc']}" if k == "cpu" else f"{r['score']} " + " ".join(
                f"{n.split()[0]}={s}" for n, s in r["workloads"].items())
            print(f"{pad} {k}: {r['label']} {v} (set {r['set']}, {r['source']})")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p):
        p.add_argument("--ref", default=None, help="reference JSON (default: GB-PERF-REFERENCE.json in the main "
                                                   "checkout's git-ignored host-check notes)")
        p.add_argument("--kit", default="kit", help="label of the installed kit (for the report and a raise)")
        p.add_argument("--cpu-tol", type=float, default=CPU_TOL)
        p.add_argument("--gpu-tol", type=float, default=GPU_TOL)
        p.add_argument("--spin-pct", type=float, default=SPIN_PCT)

    p = sub.add_parser("run")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--out", required=True)
    p.add_argument("--runner", default=None)
    p.add_argument("--lock-held", action="store_true", help="the caller holds /tmp/PAD.lock (LOCK_PREHELD+KEEP_LOCK)")
    p.add_argument("--no-rerun", action="store_true")
    p.add_argument("--no-raise", dest="do_raise", action="store_false")
    p.add_argument("--timeout", type=int, default=7200, help="per runner attempt, seconds")
    common(p)
    p.set_defaults(func=cmd_run)

    p = sub.add_parser("grade")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("dirs", nargs="+")
    p.add_argument("--out", default=None)
    p.add_argument("--raise", dest="do_raise", action="store_true")
    p.add_argument("--not-final", action="store_true", help="a part VOID in every given attempt is VOID, not FAIL")
    common(p)
    p.set_defaults(func=cmd_grade)

    p = sub.add_parser("ref-set")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("kind", choices=["cpu", "gpu"])
    p.add_argument("upload")
    p.add_argument("--label", required=True)
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_ref_set)

    p = sub.add_parser("known-add", help="a known-pending code FAIL for named kits (logged KNOWN-FIXED-IN)")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("workload", help='GPU workload name, e.g. "Path Tracer"')
    p.add_argument("--cond", choices=["zero", "below", "uniform"], default="zero")
    p.add_argument("--kits", required=True, help="comma list of kit labels it applies to (never later kits)")
    p.add_argument("--fixed-in", default=None)
    p.add_argument("--open", action="store_true", help="KNOWN-OPEN: no fix yet (the kits list is its expiry)")
    p.add_argument("--kind", choices=["gpu", "cpu"], default="gpu")
    p.add_argument("--section", choices=["sc", "mc", "all"], default=None, help="CPU rows: sc, mc or all")
    p.add_argument("--bound", type=float, default=None, help="uniform rows: excuse down to -BOUND %% only")
    p.add_argument("--reason", required=True)
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_known_add)

    p = sub.add_parser("check", help="the verdict a finished run left in DIR (missing/provisional = VOID)")
    p.add_argument("dir")
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_check)

    p = sub.add_parser("ref-show")
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_ref_show)

    args = ap.parse_args(argv)
    if args.ref is None:
        args.ref = default_ref()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
