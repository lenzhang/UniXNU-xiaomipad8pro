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
FLOOR rows (owner 12-15 20:58 "注意不要再回退了，确保每个迭代在改善"): besides the best-known reference, each pad keeps a FLOOR = the
last VALID cold score of the installed kit for EVERY row: CPU SC, MC, each SC and MC workload, the GPU total and each GPU
workload. A kit FAILs when any row is below floor x (1 - band); the band is per row (`floor-band`, from repeat runs of the same
code: BAND_K x the repeat range, clamped to BAND_MIN..BAND_MAX), FLOOR_BAND (3 %) where no repeat data exists. A PASSing kit
raises every row it beat by more than its band (`run`, `grade --raise`); a floor never falls without the owner's word
(`floor-set --owner-word`). Floor failures are never excused by a known row.
VALID SEEDS ONLY (coordinator 12-17, PARTICLE-HISTORY.md: the S41 seed had GPU Path Tracer 0 and its own gate FAILed, which left
Particle Physics 9542 as a floor no correct build reaches): `floor-set` refuses an upload with any row = 0 or whose gate verdict
(gb-perf-gate.json in its folder or the one above) is not PASS; FLOOR fails on the rows being set (`--row`) do not count, they
are the rows being corrected. Every row records its origin (floor.rows). A row whose origin fails the same test may be
re-seeded lower (`floor-set --row KEY`) or voided until a valid run exists (`floor-void --row KEY`) without the owner's word;
the history keeps the old value and why. A PASSing kit seeds a voided row back (`run`, `grade --raise`).
PRED row (lead 12-23 16:27, keeps the owner's floor rule): besides the floor, a pad may keep PRED = the installed predecessor kit on
the same pad (`pred-set`, from its cold uploads; a predecessor whose own gate FAILed on floors is allowed: PRED never sets a floor).
Each FLOOR failure is then classed against it: a row within the predecessor's band (the floor's measured per-row band unless
`pred-set --band` gives one) reads "FAIL (floor, inherited from <pred>, see <note>)", a row below it as well reads "FAIL (floor,
NEW vs <pred>)". The verdict does not change: a row below a valid floor FAILs either way; PRED only says whether this kit made it so.
MEMORY row: after each attempt that ran the Metal part, `run` waits --mem-delay (120 s) and reads wired memory and
WindowServer's Direct residency (machdep.piano_gpu_refusals) into ATTEMPT.mem.json; a kit FAILs when wired or the WindowServer
resident set exceeds the pad's memory ceiling (the previous kit's, `mem-set`) by more than its band. A PASSing kit lowers the
ceiling when it is lower beyond the band; it rises only with the owner's word. A failed read is a FAIL (harness), never skipped.
A PROVISIONAL ceiling (`mem-set --provisional WHY`, seeded from a doubtful read) only reports: no FAIL, no auto-lowering;
a later `mem-set` replaces it without the owner's word.
TARGET rows (owner 12-15 21:3x "gpu我们之前不是跑到过8000多"): the best-known reference (pad1 V4B 9329, pad2 S36p35 9249, the
best-known CPU) per row; every grade prints each row's gap to its target and the composite gap goes into the verdict line.
RECOVERY rule: a WORKLOAD row more than RECOVERY_PCT (10 %) below its target needs a recovery plan for the kit (`plan-add`:
named owner, kind fix-arm / revert / env (env needs evidence), valid up to --until KIT); a kit leaving such a row without a
plan FAILs (NO-RECOVERY-PLAN). Below S36p42 a known row naming the workload counts as its plan.
No known rows from S36p42 on: `known-add` refuses a kit >= S36p42 and existing rows never apply to it (a culprit is reverted,
not excused). `ab-verdict` writes the landing line for a single-change A/B (LAND / LAND-WITH-PLAN / REJECT / REVERT-CULPRIT) into AB-VERDICTS.md;
those lines decide what goes into an installed kit (a REJECT or culprit is reverted before the kit is composed).
DIRECT client row, only what the run itself added since 12-25 (earlier failures of the same boot are listed) (owner 12-15 23:5x, after installed S41 passed every gate with 5,622 failed WindowServer command buffers
and FramebufferFetch pipeline failures in the RenderBox clients; pad1 20261215-pad1-render-errors cap-2345): with a
`direct` row in the pad's reference (`direct-set`), `run` reads our own Direct failure accounting of this boot after the
Metal attempt (the clients' first / milestone / summary lines, ws-direct-gate.py's parser); per client (benchmark and
probe tools exempt) command_buffer_failed, selector_fallthrough and dispatch_variant_failed must be 0 or within the row's
allowance, else the kit FAILs (DIRECT ...). Never a known row; a failed read FAILs (harness), like the memory row.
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
REAL_SSH = "/tmp/pssh.sh"   # the ssh wrapper that reaches the real tablets
CPU_TOL = 3.0
GPU_TOL = 5.0
SPIN_PCT = 20.0
FLOOR_BAND = 3.0       # per-row noise band where no repeat data exists (coordinator 12-15 21:0x)
BAND_K, BAND_MIN, BAND_MAX = 1.5, 2.0, 10.0   # floor-band: K x the repeat range of the same code, clamped
MEM_BAND = 10.0        # memory ceiling band (no repeat data yet)
NO_KNOWN_FROM = 42     # owner 12-15 20:58: no known rows (KNOWN-OPEN / KNOWN-FIXED-IN) apply from S36p42 on
RECOVERY_PCT = 10.0    # a workload this far below its target needs a recovery plan
MEM_DELAY_S = 120      # the memory row is read this long after the Metal attempt's runner ends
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


OWN_PROCS = ("WindowServer", "kernel_task", "launchd", "ps", "sysctl", "caffeinate", "python3", "Python", "sshd", "sshd-session", "sudo", "bash", "logd")


def foreign_cpu(cpt, log):
    """The foreign CPU load DURING a part, from the sampler's PS lines (cumulative CPU seconds per process, every 6 s):
    ([(process, mean % of one core)], {workload: (process, %)}). None when the runner wrote fewer than two PS lines."""
    snaps = []
    for line in cpt.splitlines():
        if line.startswith("PS "):
            f = line.split(" ")
            snaps.append((float(f[1]), {k: (n.rsplit("=", 1)[0], float(n.rsplit("=", 1)[1])) for k, n in (x.split(":", 1) for x in f[2:] if ":" in x)}))
    if len(snaps) < 2:
        return None

    def shares(a, b):
        dt = max(b[0] - a[0], 0.001)
        out = {}
        for pid, (name, v) in b[1].items():
            if name.lower().startswith("geekbench") or name in OWN_PROCS:
                continue
            out[name] = out.get(name, 0.0) + 100 * max(0.0, v - a[1].get(pid, (name, v if pid not in a[1] else 0.0))[1]) / dt
        return sorted(out.items(), key=lambda x: -x[1])

    whole = shares(snaps[0], snaps[-1])[:5]
    m = re.search(r"TOTAL_WALL_S=([\d.]+) END_EPOCH=([\d.]+)", log)
    per = {}
    if m:
        t0 = float(m[2]) - float(m[1])
        marks = [(t0 + float(a), b.strip()) for a, b in re.findall(r"\[\+\s*([\d.]+)s[^\]]*\]\s+Running ([^\n]+)", log)]
        for i, (t, name) in enumerate(marks):
            end = marks[i + 1][0] if i + 1 < len(marks) else float(m[2])
            before = [x for x in snaps if x[0] <= t + 3] or snaps[:1]
            after = [x for x in snaps if x[0] >= end - 3] or snaps[-1:]
            if after[0][0] > before[-1][0]:
                top = shares(before[-1], after[0])
                if top:
                    per.setdefault(name, top[0])
    return whole, per


CF_DOMAIN = re.compile(r"(?:^|\| )c(\d) now_mhz=(\d+) ceil_mhz=(\d+) perfcap_mhz=(\d+) step=(-?\d+) [^|]*?res_ms=([\d:,]+)([^|]*)")


def cpu_state(line):
    """One "CF <epoch> own=<s> <machdep.piano_cpufreq_state sections>" line of the sampler -> dict, or None when it does not hold a
    complete cluster: t, own (the sampler's own CPU seconds), power, skin (C), board {zone: C} and per cluster the clock now, the
    ceiling with why it is below the top level (None at the top), the hottest CPU zone and the residency counters {MHz: ms}."""
    m = re.match(r"CF ([\d.]+) own=([\d.]+) (.*)", line)
    if not m:
        return None
    text = m[3]

    def num(pattern, default=None):
        f = re.search(pattern, text)
        return int(f[1]) if f else default
    out = {"t": float(m[1]), "own": float(m[2]), "clusters": {}, "board": {}}
    for d, now, ceil, perfcap, step, res, rest in CF_DOMAIN.findall(text):
        d, now, ceil, perfcap, step = (int(x) for x in (d, now, ceil, perfcap, step))
        levels = {int(a): int(b) for a, b in (x.split(":") for x in res.split(",") if re.fullmatch(r"\d+:\d+", x))}
        limit, hot = re.search(r" limit_mhz=(\d+)", rest), re.search(r" hot_dC=(-?\d+)", rest)
        if not levels or not limit or not hot:
            continue   # a cut line
        # Governor.h ceilingFor(): the lowest of the thermal limit, the perf cap and the hard / power-source cap
        why = None
        if ceil < max(levels):
            if int(limit[1]) <= ceil:
                stage = re.search(rf"\bc{d}_jn_stage=(\S+)", text)
                why = "thermal limit" + (f" ({stage[1]})" if stage and stage[1] != "nominal" else "")
            elif 0 < perfcap <= ceil:
                on = [n for n, k in (("low-power cap", "lpm_cap_on"), ("low battery", "battery_strict")) if num(rf"\b{k}=(\d+)") == 1]
                why = "perf cap (" + (", ".join(on + ([f"envelope step {step}"] if step >= 0 else [])) or "no envelope step") + ")"
            else:
                why = "hard or power-source cap"
        out["clusters"][d] = {"now": now, "ceil": ceil, "top": max(levels), "why": why, "hot": int(hot[1]) / 10, "levels": levels}
    if not out["clusters"]:
        return None
    m = re.search(r"\bpower_state=(\S+)", text)
    out["power"] = m[1] if m else "?"
    skin = num(r"\benv_skin_mC=(-?\d+)")
    out["skin"] = skin / 1000 if skin is not None else None
    m = re.search(r"\] board: ([^|]*)", text)
    out["board"] = {n.strip(): float(v) for n, v in re.findall(r"([^,]+?) (-?[\d.]+) C\b", m[1])} if m else {}
    return out


def cpu_clocks(cpt, log):
    """The CPU clocks DURING a part, from the sampler's CF lines (one per second): None when the runner wrote fewer than two.
    windows: SC, MC, every "SC|MC workload" (a GPU part: "all"), each with, per cluster, the mean clock from the driver's residency
    counters (exact: no sampling between levels), the 90th percentile of the one-second means, the lowest ceiling and the share of
    samples below the top level with the reasons; plus the hottest zone and the highest skin value. Evidence only, never a verdict."""
    snaps = [x for x in (cpu_state(line) for line in cpt.splitlines() if line.startswith("CF ")) if x]
    if len(snaps) < 2:
        return None

    def window(a, b):
        part = [x for x in snaps if a <= x["t"] <= b]
        if len(part) < 2:
            return None
        res = {"samples": len(part), "clusters": {}}
        zones = [(x["clusters"][d]["hot"], f"cpu cluster {d}") for x in part for d in x["clusters"]] + [(v, n) for x in part for n, v in x["board"].items()]
        res["hot_C"], res["hot_zone"] = max(zones)
        skins = [x["skin"] for x in part if x["skin"] is not None]
        res["skin_C"] = max(skins) if skins else None
        for d in sorted(part[0]["clusters"]):
            own = [x for x in part if d in x["clusters"]]
            means, total, weighted = [], 0, 0
            for x, y in zip(own, own[1:]):
                p, q = x["clusters"][d]["levels"], y["clusters"][d]["levels"]
                dt = {k: q[k] - p.get(k, 0) for k in q}
                ms = sum(dt.values())
                if ms <= 0 or min(dt.values()) < 0:   # counters restarted
                    continue
                w = sum(k * v for k, v in dt.items())
                total, weighted = total + ms, weighted + w
                means.append(w / ms)
            low = [x["clusters"][d] for x in own if x["clusters"][d]["why"]]
            why = {}
            for c in low:
                why[c["why"]] = why.get(c["why"], 0) + 1
            res["clusters"][str(d)] = {
                "mean_mhz": round(weighted / total) if total else None,
                "p90_mhz": round(sorted(means)[min(len(means) - 1, int(0.9 * len(means)))]) if means else None,
                "min_ceil_mhz": min(x["clusters"][d]["ceil"] for x in own), "top_mhz": own[-1]["clusters"][d]["top"],
                "limited_pct": round(100 * len(low) / len(own), 1),
                "why": "; ".join(f"{k} {100 * v / len(own):.0f} %" for k, v in sorted(why.items(), key=lambda i: -i[1]))}
        return res

    spans, part = {}, None
    m = re.search(r"TOTAL_WALL_S=([\d.]+) END_EPOCH=([\d.]+)", log)
    if m:
        end, t0 = float(m[2]), float(m[2]) - float(m[1])
        marks = []
        for line in log.splitlines():
            if line.strip() in ("Single-Core", "Multi-Core"):
                part = "SC" if line.startswith("Single") else "MC"
            f = re.search(r"\[\+\s*([\d.]+)s[^\]]*\]\s+Running (.+)", line)
            if f:
                marks.append((t0 + float(f[1]), part, f[2].strip()))
            f = re.search(r"\[\+\s*([\d.]+)s[^\]]*\]\s+(?:Single-Core|Metal) Score", line)
            end = min(end, t0 + float(f[1])) if f else end
        for i, (t, sec, name) in enumerate(marks):
            stop = marks[i + 1][0] if i + 1 < len(marks) else end
            spans[f"{sec} {name}" if sec else name] = (t, stop)
            whole = sec or "all"
            spans[whole] = (min(t, spans.get(whole, (t, 0))[0]), stop)
    if not spans:
        spans["all"] = (snaps[0]["t"], snaps[-1]["t"])
    windows = {k: w for k, w in ((k, window(*v)) for k, v in spans.items()) if w}
    return {"samples": len(snaps), "power": ", ".join(sorted({x["power"] for x in snaps})), "windows": windows,
            "sampler_pct": round(100 * max(0.0, snaps[-1]["own"] - snaps[0]["own"]) / max(snaps[-1]["t"] - snaps[0]["t"], 0.001), 1)}


def clock_lines(clocks):
    """The report lines of cpu_clocks(): the whole sections first, then the workloads."""
    out = [f"  CPU clocks during the part: {clocks['samples']} samples, power {clocks['power']}, the sampler itself {clocks['sampler_pct']} % of one core"]
    order = [k for k in ("all", "SC", "MC") if k in clocks["windows"]]
    for k in order + [k for k in clocks["windows"] if k not in order]:
        w = clocks["windows"][k]
        out.append(f"    {k}: " + "; ".join(
            f"cluster {d} mean {c['mean_mhz']} MHz (p90 {c['p90_mhz']}, top {c['top_mhz']}), ceiling at least {c['min_ceil_mhz']}, below top {c['limited_pct']:g} %"
            + (f" [{c['why']}]" if c["why"] else "") for d, c in w["clusters"].items())
            + f"; hottest {w['hot_zone']} {w['hot_C']:.1f} C, skin {'-' if w['skin_C'] is None else format(w['skin_C'], '.1f')} C")
    return out


def run_part(d, kind, spin_pct=SPIN_PCT, tag=None):
    """kind cpu|gpu -> dict(valid, why, scores, evidence) for the first run of that kind in folder d (only the arm
    `tag`, e.g. PF41_def, when given: an A/B folder holds one scored run per arm)."""
    pat = "score-cpu1-" if kind == "cpu" else "score1-"
    ups = sorted(glob.glob(os.path.join(d, f"[0-9][0-9]b-gb71-{pat}{tag + '-' if tag else ''}*upload.bin")))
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
    part_log = _read(os.path.join(d, f"{nn}-{'cpu' if kind == 'cpu' else 'gb'}-{tag}.log"))
    clocks = cpu_clocks(cpt, part_log)
    if clocks:
        res["evidence"]["cpu_clocks"] = clocks
    fc = foreign_cpu(cpt, part_log)
    if fc is None:
        res["evidence"]["foreign_cpu"] = "not recorded during the part (older runner)"
    else:
        if clocks:   # the sampler is ours, but its load is a load: listed and limited like any other process
            fc = (sorted(fc[0] + [("our sampler", clocks["sampler_pct"])], key=lambda x: -x[1]), fc[1])
        res["evidence"]["foreign_cpu"] = "; ".join(f"{p} {v:.1f}" for p, v in fc[0]) or "none"
        res["evidence"]["foreign_cpu_per_workload"] = {k: f"{p} {v:.1f}" for k, (p, v) in fc[1].items()}
        over = [(p, v) for p, v in fc[0] if v > spin_pct]
        if over:   # one rule for both parts: a foreign process above the limit during the part voids that part
            res["why"].append("SPIN-DURING " + ",".join(f"{p}={v:.1f}%" for p, v in over))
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


def kit_seq(kit):
    """S36p41 -> 41 (also S41); None for other labels."""
    m = re.match(r"S36p(\d+)", kit or "") or re.match(r"S(\d+)(?!\d)", kit or "")
    return int(m.group(1)) if m else None


def flat_rows(kind, scores):
    """Every floor row of a part: cpu:sc, cpu:mc, cpu:sc:<workload>, cpu:mc:<workload>; gpu:score, gpu:<workload>."""
    if not scores:
        return {}
    if kind == "cpu":
        rows = {"cpu:sc": scores["sc"], "cpu:mc": scores["mc"]}
        for sec in ("sc", "mc"):
            rows.update({f"cpu:{sec}:{n}": v for n, v in scores.get(f"{sec}_workloads", {}).items()})
        return rows
    rows = {"gpu:score": scores["score"]}
    rows.update({f"gpu:{n}": v for n, v in scores["workloads"].items()})
    return rows


def band_of(floor, key):
    return float((floor or {}).get("band", {}).get(key, FLOOR_BAND))


def pred_class(pred, floor, key, v):
    """' (floor, inherited from <pred>, see <note>)' when v is within the predecessor's band, ' (floor, NEW vs <pred> ...)'
    when below it, '' without a PRED value for the row."""
    pv = ((pred or {}).get("values") or {}).get(key)
    if not pv or v is None:
        return ""
    b = float((pred.get("band") or {}).get(key, band_of(floor, key)))
    if v >= pv * (1 - b / 100.0):
        note = f", see {pred['note']}" if pred.get("note") else ""
        return f" [FAIL (floor, inherited from {pred.get('label')}{note}): {pct(v, pv):+.1f} % vs it, band {b:g} %]"
    return f" [FAIL (floor, NEW vs {pred.get('label')}): {pct(v, pv):+.1f} % vs it, beyond its band {b:g} %]"


def grade_floor(part, floor, pred=None):
    """FAIL every row of this part below floor x (1 - band). A row the floor has and the run lacks FAILs too.
    With a PRED row each failure names whether it is inherited from the installed predecessor or new (verdict unchanged)."""
    fails, lines = [], []
    if not floor or not floor.get("values"):
        return fails, ["floor: none for this pad"]
    new = flat_rows(part["kind"], part["scores"])
    rows = {k: v for k, v in floor["values"].items() if k.startswith(part["kind"] + ":")}
    for key, fv in sorted(rows.items()):
        b = band_of(floor, key)
        v = new.get(key)
        if v is None:
            fails.append(f"FLOOR {key} missing in the run (floor {fv}, {row_label(floor, key)})")
        elif v < fv * (1 - b / 100.0):
            fails.append(f"FLOOR {key} {v} is {pct(v, fv):+.1f} % vs floor {fv} ({row_label(floor, key)}, band {b:g} %)"
                         + pred_class(pred, floor, key, v))
    lines.append(f"floor {part['kind']} ({floor.get('label')}): {len(rows)} rows, {len(fails)} below floor - band")
    void = {k: e for k, e in (floor.get("void") or {}).items() if k.startswith(part["kind"] + ":")}
    if void:
        lines.append(f"floor {part['kind']} VOID rows (no valid seed yet; a PASSing kit seeds them): "
                     + ", ".join(f"{k} = {new.get(k)} (was {e.get('old')} from {e.get('origin')})" for k, e in sorted(void.items())))
    return fails, lines


def mem_path(d):
    return d.rstrip("/") + ".mem.json"


def parse_mem(text):
    """wired bytes and WindowServer's Direct residency from `sysctl -n hw.pagesize vm.page_wire_count;
    sysctl machdep.piano_gpu_refusals` output."""
    nums = re.findall(r"^\s*(\d+)\s*$", text, re.M)
    if len(nums) < 2:
        raise ValueError("no hw.pagesize / vm.page_wire_count")
    rec = {"wired": int(nums[0]) * int(nums[1])}
    m = re.search(r"name=WindowServer\b[^\n]*?\bresident=(\d+)[^\n]*?\bimports=(\d+)", text)
    rec["ws_resident"] = int(m.group(1)) if m else 0
    rec["ws_imports"] = int(m.group(2)) if m else 0
    rec["ws_seen"] = bool(m)
    return rec


def pad_ssh(args):
    """The ssh wrapper of the tablet rows. In host-only mode (PIANO_TEST_NO_REAL_DEVICE=1) the real one is refused: the suite's runs named
    pad1 without --mem-ssh and read the real tablet without its lock (found 2026-12-25)."""
    if os.environ.get("PIANO_TEST_NO_REAL_DEVICE") == "1" and os.path.realpath(args.mem_ssh) == os.path.realpath(REAL_SSH):
        raise ValueError(f"host-only mode: {args.mem_ssh} reaches a real tablet")
    return args.mem_ssh


def read_mem(args, d, log):
    """The memory row: --mem-delay after the Metal attempt's runner ended, wired + WindowServer residency (3 tries)."""
    import time
    time.sleep(max(0, args.mem_delay))
    cmd = [args.pad, "sysctl -n hw.pagesize vm.page_wire_count; sysctl machdep.piano_gpu_refusals"]
    rec, err = None, "not read"
    for _ in range(3):
        try:
            r = subprocess.run([pad_ssh(args), *cmd], capture_output=True, text=True, timeout=45, stdin=subprocess.DEVNULL)
            rec = parse_mem(r.stdout)
            rec["raw"] = r.stdout[-3000:]
            break
        except (OSError, subprocess.SubprocessError, ValueError) as e:
            err = f"{e.__class__.__name__}: {e}"[:200]
            time.sleep(5)
    if rec is None:
        rec = {"error": err}
    rec.update({"t": f"{datetime.datetime.now():%F %T}", "delay_s": args.mem_delay})
    with open(mem_path(d), "w") as f:
        json.dump(rec, f, indent=1)
    log.write(f"== {rec['t']} memory row: " + (f"wired {rec['wired']} WS resident {rec['ws_resident']} imports "
                                               f"{rec['ws_imports']}" if "error" not in rec else rec["error"]) + "\n")
    log.flush()
    return rec


def _wsd():
    """ws-direct-gate.py as a module (its Direct client parser and grading)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("ws_direct_gate", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                                                  "ws-direct-gate.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def direct_path(d):
    return d.rstrip("/") + ".direct.json"


DIRECT_READ = (r"""s=$(sysctl -n kern.boottime | sed -E 's/^\{ sec = ([0-9]+),.*/\1/'); echo "boot=$(sysctl -n kern.bootsessionuuid)"; """
               r"""/usr/bin/log show --style ndjson --start "$(date -r "$s" '+%Y-%m-%d %H:%M:%S')" --predicate """
               r"""'(subsystem == "com.unixnu.piano.direct" AND category == "failure" AND eventMessage CONTAINS "direct-failure") """
               r"""OR (processID == 0 AND eventMessage CONTAINS "R3b DISPLAY")'""")


def _event_epoch(rec):
    """log show's ndjson timestamp ("2026-12-25 10:25:41.906123+0800") as an epoch, None when it does not parse."""
    try:
        return datetime.datetime.strptime(rec.get("timestamp") or "", "%Y-%m-%d %H:%M:%S.%f%z").timestamp()
    except ValueError:
        return None


def parse_direct(text, since=None):
    """Our Direct failure lines of this boot from DIRECT_READ's output -> record (clients, exempt tools, known-positive).
    SINCE (epoch of the run's start): `clients` holds only what was added during the run; what the same boot had logged
    before is in `before`, reported and not judged. The counters are cumulative per process, so the run's share is the
    difference. An event without a readable time counts as the run's own (fail closed)."""
    wsd = _wsd()
    boot = (re.search(r"^boot=(\S+)", text, re.M) or [None, None])[1]
    if not boot:
        raise ValueError("no boot uuid")
    events, trailer = [], None
    for line in text.splitlines():
        if line.startswith("{"):
            rec = json.loads(line)
            if "finished" in rec:
                trailer = rec
            elif rec.get("bootUUID") == boot:
                events.append(rec)
    if not trailer or not trailer.get("finished"):
        raise ValueError("log show did not finish its read")
    display = sum(1 for e in events if e.get("processID") == 0 and wsd.KNOWN_POSITIVE in (e.get("eventMessage") or ""))
    if not display:
        raise ValueError(f"the kernel known-positive ({wsd.KNOWN_POSITIVE}) of this boot is missing")

    def counts(evs):
        return wsd.direct_counts((os.path.basename(e.get("processImagePath") or ""), e.get("processID"),
                                  e.get("subsystem"), e.get("category"), e.get("eventMessage") or "") for e in evs)

    clients, exempt = counts(events)
    out = {"boot": boot, "display": display, "events": len(events), "exempt": {k: dict(v) for k, v in exempt.items()}}
    if since is None:
        out["clients"] = {k: dict(v) for k, v in clients.items()}
        return out
    earlier, _ = counts([e for e in events if (_event_epoch(e) or since) < since])
    own = {k: {why: n - earlier.get(k, {}).get(why, 0) for why, n in v.items()} for k, v in clients.items()}
    out["clients"] = {k: {why: n for why, n in v.items() if n > 0} for k, v in own.items() if any(n > 0 for n in v.values())}
    out["before"] = {k: dict(v) for k, v in earlier.items()}
    out["since"] = since
    return out


def read_direct(args, d, log):
    """The Direct client row: the Direct failure lines the run itself added (its folder's birth to now), read after the
    Metal attempt (3 tries). Lines the same boot logged before the run are recorded beside them, not judged."""
    import time
    st = os.stat(d)
    since = getattr(st, "st_birthtime", st.st_ctime) - 5   # 5 s: the Mac's and the tablet's clocks agree to about 1.5 s
    rec, err = None, "not read"
    for _ in range(3):
        try:
            r = subprocess.run([pad_ssh(args), args.pad, DIRECT_READ], capture_output=True, text=True, timeout=300,
                               stdin=subprocess.DEVNULL)
            rec = parse_direct(r.stdout, since)
            break
        except (OSError, subprocess.SubprocessError, ValueError) as e:
            err = f"{e.__class__.__name__}: {e}"[:200]
            time.sleep(5)
    if rec is None:
        rec = {"error": err}
    rec["t"] = f"{datetime.datetime.now():%F %T}"
    with open(direct_path(d), "w") as f:
        json.dump(rec, f, indent=1)
    log.write(f"== {rec['t']} direct client row: " + (rec["error"] if "error" in rec else
              ", ".join(f"{c} {sum(v.values())}" for c, v in sorted(rec["clients"].items())) or "no failure lines") + "\n")
    log.flush()
    return rec


def grade_direct(d, row):
    """FAIL per client reason above its allowance; a failed read FAILs (harness); no row = information only."""
    if not row:
        return [], ["direct: no client row for this pad (direct-set)"]
    try:
        with open(direct_path(d)) as f:
            rec = json.load(f)
    except (OSError, ValueError):
        return [], [f"direct: not recorded for {os.path.basename(d)} (a run without the Direct client read)"]
    if "error" in rec:
        return [f"DIRECT client row not measured (harness: {rec['error']})"], []
    wsd = _wsd()
    allow = wsd.parse_allow(f"{k}={v}" for k, v in (row.get("allow") or {}).items())
    bad = wsd.direct_failures({k: wsd.Counter(v) for k, v in rec.get("clients", {}).items()}, allow)
    lines = [f"direct clients ({row.get('label', '-')}): " + ("; ".join(
        f"{c} " + " ".join(f"{r}={n}" for r, n in sorted(v.items())) for c, v in sorted(rec.get("clients", {}).items()))
        or "no Direct failure lines") + f" (R3b {rec.get('display')}, boot {str(rec.get('boot'))[:8]})"]
    if rec.get("before"):
        lines.append("  direct failures of this boot before the run (reported, not judged): " + "; ".join(
            f"{c} " + " ".join(f"{r}={n}" for r, n in sorted(v.items())) for c, v in sorted(rec["before"].items())))
    if rec.get("exempt"):
        lines.append("  direct exempt tools: " + "; ".join(f"{c} {sum(v.values())}" for c, v in sorted(rec["exempt"].items())))
    return ["DIRECT " + b for b in bad], lines


def grade_mem(d, ceiling):
    """FAIL when wired or WindowServer's resident set exceeds the ceiling x (1 + band); a failed read FAILs (harness)."""
    if not ceiling:
        return [], ["mem: no ceiling for this pad"]
    try:
        with open(mem_path(d)) as f:
            rec = json.load(f)
    except (OSError, ValueError):
        return [], [f"mem: not recorded for {os.path.basename(d)} (a run without the memory read)"]
    prov = bool(ceiling.get("provisional"))
    if "error" in rec:
        t = f"MEM not measured (harness: {rec['error']})"
        return ([], [t + " [provisional ceiling: report only]"]) if prov else ([t], [])
    b = float(ceiling.get("band", MEM_BAND))
    fails, lines = [], []
    for key, name in (("wired", "wired"), ("ws_resident", "WindowServer resident")):
        cv, v = ceiling.get(key), rec.get(key)
        if cv is None or v is None:
            continue
        lines.append(f"mem {name} {v / 1e9:.2f} GB vs ceiling {cv / 1e9:.2f} GB ({ceiling.get('label')}, +{b:g} %)"
                     + (f", imports {rec.get('ws_imports')}" if key == "ws_resident" else ""))
        if v > cv * (1 + b / 100.0) and prov:
            lines.append(f"  MEM {name} above the PROVISIONAL ceiling (report only, no FAIL: {ceiling.get('provisional')})")
        elif v > cv * (1 + b / 100.0):
            fails.append(f"MEM {name} {v / 1e9:.2f} GB is {pct(v, cv):+.1f} % above the ceiling {cv / 1e9:.2f} GB "
                         f"({ceiling.get('label')}, band {b:g} %)")
    return fails, lines


def raise_floor(ref_all, pad, cpu, gpu, kit, gpu_dir, out):
    """A PASSing kit: every floor row beaten by more than its band moves up to the new value; the memory ceiling moves
    down when the new reading is lower by more than its band. Never the other way (owner's word: floor-set/mem-set)."""
    padref = ref_all.setdefault(pad, {})
    floor, changed = padref.get("floor"), False
    stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
    if floor and (floor.get("values") or floor.get("void")):
        moved, seeded = {}, {}
        void = floor.get("void") or {}
        for part in (cpu, gpu):
            if not part or not part["valid"]:
                continue
            for key, v in flat_rows(part["kind"], part["scores"]).items():
                fv = floor.setdefault("values", {}).get(key)
                if fv is None and key in void and v:
                    seeded[key] = void.pop(key).get("old")
                    floor["values"][key] = v
                elif fv is not None and v > fv * (1 + band_of(floor, key) / 100.0):
                    moved[key] = fv
                    floor["values"][key] = v
                else:
                    continue
                floor.setdefault("rows", {})[key] = {"label": kit, "source": None, "set": stamp}
        if moved or seeded:
            entry = {"set": stamp, "kit": kit, "raised_from": moved}
            if seeded:
                entry["seeded_void"] = seeded
            floor.setdefault("history", []).append(entry)
            if moved:
                out.append(f"FLOOR-RAISED {pad} by {kit}: " + ", ".join(f"{k} {o}->{floor['values'][k]}"
                                                                         for k, o in sorted(moved.items())))
            if seeded:
                out.append(f"FLOOR-SEEDED {pad} by {kit} (void rows): " + ", ".join(
                    f"{k} {floor['values'][k]} (was {o})" for k, o in sorted(seeded.items())))
            changed = True
    ceiling = padref.get("mem")
    if ceiling and gpu_dir and not ceiling.get("provisional"):
        try:
            with open(mem_path(gpu_dir)) as f:
                rec = json.load(f)
        except (OSError, ValueError):
            rec = {"error": "none"}
        b = float(ceiling.get("band", MEM_BAND))
        low = {k: ceiling[k] for k in ("wired", "ws_resident")
               if "error" not in rec and ceiling.get(k) and rec.get(k) is not None and rec[k] < ceiling[k] * (1 - b / 100.0)}
        if low:
            ceiling.setdefault("history", []).append({"set": stamp, "kit": kit, "lowered_from": low})
            for k in low:
                ceiling[k] = rec[k]
            ceiling["label"] = kit
            out.append(f"MEM-CEILING-LOWERED {pad} by {kit}: " + ", ".join(f"{k} {low[k]}->{ceiling[k]}" for k in low))
            changed = True
    return changed


def target_rows(padref):
    """TARGET rows = the best-known references: CPU SC/MC + per-workload (stored or from the source upload), GPU total +
    per-workload."""
    rows = {}
    c, g = padref.get("cpu"), padref.get("gpu")
    if c:
        rows.update({"cpu:sc": c["sc"], "cpu:mc": c["mc"]})
        for sec in ("sc", "mc"):
            rows.update({f"cpu:{sec}:{n}": v for n, v in ref_cpu_workloads(c, sec).items()})
    if g:
        rows.update(flat_rows("gpu", g))
    return rows


def is_total(key):
    return key in ("cpu:sc", "cpu:mc", "gpu:score")


def recovery_plan(padref, key, kit, known):
    """The plan that covers `key` for `kit`: a plan-add row valid up to its --until kit, else (below S36p42) a known row
    naming the workload; None if there is none."""
    seq = kit_seq(kit)
    for r in padref.get("recovery", []):
        until = kit_seq(r.get("until"))
        if r.get("row") == key and (seq is None or until is None or seq <= until):
            return f"{r['kind']} by {r['owner']} until {r.get('until')}: {r['plan']}"
    wl = key.split(":")[-1]
    for kind, w, cond, fixed_in, reason, sec, _b in known:
        if kind == key.split(":")[0] and w == wl and (kind == "gpu" or sec in (key.split(":")[1], "all")):
            return f"known row ({known_label(fixed_in, reason)[:80]})"
    return None


def grade_targets(part, padref, kit, known):
    """Every row's gap to its target (lines); a workload row > RECOVERY_PCT below without a plan FAILs."""
    fails, lines = [], []
    tgt = {k: v for k, v in target_rows(padref).items() if k.startswith(part["kind"] + ":")}
    new = flat_rows(part["kind"], part["scores"])
    for key, tv in sorted(tgt.items()):
        v = new.get(key)
        if v is None or not tv:
            continue
        d = pct(v, tv)
        lines.append(f"target {key} {v} vs {tv} ({d:+.1f} %)")
        if d < -RECOVERY_PCT and not is_total(key):
            plan = recovery_plan(padref, key, kit, known)
            if plan:
                lines.append(f"  recovery {key}: {plan}")
            else:
                fails.append(f"NO-RECOVERY-PLAN {key} {v} is {d:+.1f} % vs target {tv} (needs a fix arm, a culprit "
                             f"revert or an env cause with evidence: plan-add)")
    return fails, lines


def target_gap(padref, cpu, gpu):
    t = target_rows(padref)
    parts = []
    if gpu and gpu.get("scores") and t.get("gpu:score"):
        parts.append(f"GPU {gpu['scores']['score']}/{t['gpu:score']} ({pct(gpu['scores']['score'], t['gpu:score']):+.1f} %)")
    if cpu and cpu.get("scores") and t.get("cpu:sc"):
        s = cpu["scores"]
        parts.append(f"CPU SC {s['sc']}/{t['cpu:sc']} ({pct(s['sc'], t['cpu:sc']):+.1f} %) MC {s['mc']}/{t['cpu:mc']} "
                     f"({pct(s['mc'], t['cpu:mc']):+.1f} %)")
    return "gap to target: " + ("; ".join(parts) if parts else "n/a")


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
    seq = kit_seq(kit)
    if seq is not None and seq >= NO_KNOWN_FROM:
        return rows     # owner 12-15 20:58: from S36p42 a culprit is reverted, not excused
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
    gpu_fails, floor_fails, target_lines = [], [], []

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
        out.append(f"  foreign CPU during the part (mean % of one core): {ev.get('foreign_cpu', '-')}")
        if ev.get("foreign_cpu_per_workload"):
            out.append("  foreign CPU per workload: " + "; ".join(f"{k}: {v}" for k, v in ev["foreign_cpu_per_workload"].items()))
        out += clock_lines(ev["cpu_clocks"]) if ev.get("cpu_clocks") else ["  CPU clocks: not recorded (older runner)"]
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
        ff, flines = grade_floor(part, padref.get("floor"), padref.get("pred"))
        tf, tlines = grade_targets(part, padref, kit, known)
        floor_fails.extend(ff + tf)
        target_lines.extend(tlines)
        if part["kind"] == "cpu":
            f, lines = grade_cpu(part, padref.get("cpu"), cpu_tol,
                                 [{"section": sec, "workload": wl, "cond": c, "bound": b, "label": known_label(fi, rs)}
                                  for kd, wl, c, fi, rs, sec, b in known if kd == "cpu"])
        else:
            f, lines = grade_gpu(part, padref.get("gpu"), gpu_tol)
            gpu_fails = f
        out.extend("  " + ln for ln in lines + flines)
        out.extend("  " + t for t in ff + tf)
        add(f)
    if gpu["valid"]:
        mf, mlines = grade_mem(gpu["dir"], padref.get("mem"))
        out.extend(mlines)
        floor_fails.extend(mf)
        df, dlines = grade_direct(gpu["dir"], padref.get("direct"))
        out.extend(dlines + ["  " + t for t in df])
        floor_fails.extend(df)
    seq = kit_seq(kit)
    if seq is not None and seq >= NO_KNOWN_FROM and any(kit in k.get("kits", []) for k in padref.get("known", [])):
        out.append(f"known rows naming {kit} ignored: none apply from S36p{NO_KNOWN_FROM} on (revert the culprit)")
    fails.extend(floor_fails)
    out.extend(target_lines)
    gap = target_gap(padref, cpu if cpu["valid"] else None, gpu if gpu["valid"] else None)
    out.append(gap)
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
    why = f"{why} | {gap}"
    summary["target_gap"] = gap
    if do_raise and verdict != "VOID":
        raised = maybe_raise(ref_all, pad, cpu, gpu, kit, gpu_fails, out)
        if verdict == "PASS" and kit not in ref_all.get("no_raise_kits", []) and \
                raise_floor(ref_all, pad, cpu, gpu, kit, gpu["dir"] if gpu["valid"] else None, out):
            raised.append("floor")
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
    late = [k for k in args.kits.split(",") if (kit_seq(k) or 0) >= NO_KNOWN_FROM]
    if late:
        print(f"known-add: refused for {','.join(late)}: no known rows from S36p{NO_KNOWN_FROM} on (owner 12-15 20:58): "
              "revert the culprit instead")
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
    want_mem = bool(ref_all.get(args.pad, {}).get("mem"))
    want_direct = bool(ref_all.get(args.pad, {}).get("direct"))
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
            if want_mem:
                read_mem(args, d1, log)
            if want_direct:
                read_direct(args, d1, log)
            verdict, why, out, summary = grade(args.pad, dirs, args.ref, args.kit, args.cpu_tol, args.gpu_tol,
                                               args.spin_pct, final=False)
            if verdict == "VOID" and not args.no_rerun:
                cpu_void = not summary["cpu"]["valid"]
                gpu_void = not summary["gpu"]["valid"]
                d2 = os.path.join(args.out, "attempt2")
                dirs.append(d2)
                run_attempt(args, d2, 1 if cpu_void else 0, 1 if gpu_void else 0, log)
                if want_mem and gpu_void:
                    read_mem(args, d2, log)
                if want_direct and gpu_void:
                    read_direct(args, d2, log)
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
    try:
        with open(tx) as f:
            for ln in f.read().splitlines()[1:]:
                if ln.startswith(("target ", "  recovery ", "gap to target")) or "NO-RECOVERY-PLAN" in ln[:22]:
                    print(ln)
    except OSError:
        pass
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


def _scores_of(upload):
    doc = load_doc(upload)
    return ("cpu", cpu_scores(doc)) if doc.get("multicore_score") else ("gpu", gpu_scores(doc))


FLOOR_LINE = re.compile(r"^FLOOR (.+?) (?:-?\d+ is |missing in the run)")


def verdict_path(upload):
    """The gate verdict of the run an upload came from: gb-perf-gate.json in its folder or the folder above (the gate
    writes OUT/gb-perf-gate.json, the uploads sit in OUT/attemptN/); None for uploads outside a gate run."""
    d = os.path.dirname(os.path.abspath(upload))
    for cand in (d, os.path.dirname(d)):
        p = os.path.join(cand, "gb-perf-gate.json")
        if os.path.exists(p):
            return p
    return None


def seed_problems(upload, rows=None):
    """Why an upload may not seed floor rows; [] = valid. Refused: unreadable, any row = 0, a gate verdict that is not
    PASS. FLOOR fails on `rows` (the rows being set) do not count: they are what the seed corrects."""
    try:
        kind, sc = _scores_of(upload)
    except (OSError, ValueError, KeyError) as e:
        return [f"unreadable upload {upload} ({e})"]
    probs = []
    zero = sorted(k for k, v in flat_rows(kind, sc).items() if not v)
    if zero:
        probs.append("rows = 0: " + ", ".join(zero))
    vp = verdict_path(upload)
    if vp:
        try:
            with open(vp) as f:
                v = json.load(f)
        except (OSError, ValueError) as e:
            return probs + [f"unreadable gate verdict {vp} ({e})"]
        if v.get("verdict") != "PASS":
            def corrected(line):
                m = FLOOR_LINE.match(line)
                return bool(m and rows and m.group(1) in rows)
            other = [x for x in list(v.get("fails") or []) + list(v.get("voids") or []) if not corrected(x)]
            if v.get("verdict") != "FAIL" or other or not v.get("fails"):
                probs.append(f"gate verdict {v.get('verdict')} ({vp}): "
                             + "; ".join((other or [v.get("why") or "no reason recorded"])[:3]))
    return probs


def row_origin(floor, key):
    """(label, upload) that set a floor row's value. upload is None when a PASSing kit raised or seeded it (valid by
    construction) or nothing is recorded. Rows from before per-row origins fall back to the floor's last sources."""
    meta = (floor.get("rows") or {}).get(key)
    if meta:
        return meta.get("label"), meta.get("source")
    for h in reversed(floor.get("history") or []):
        if key in (h.get("raised_from") or {}):
            return h.get("kit"), None
    for up in floor.get("source") or []:
        try:
            if _scores_of(up)[0] == key.split(":", 1)[0]:
                return floor.get("label"), up
        except (OSError, ValueError, KeyError):
            continue
    return floor.get("label"), None


def origin_problems(floor, key):
    """Why the run that set this row was not a valid seed; [] when it was (or is not known: then the row stands)."""
    _, up = row_origin(floor, key)
    return seed_problems(up, {key}) if up else []


def row_label(floor, key):
    return ((floor.get("rows") or {}).get(key) or {}).get("label") or floor.get("label")


def cmd_floor_set(args):
    """Seed or replace a pad's floor rows from VALID cold uploads of the installed kit (all rows of each upload, or only
    --row KEY). Refused: an upload with a row = 0 or a non-PASS gate verdict (see seed_problems). Lowering an existing row
    needs --owner-word (quoted in the floor's history), unless the run that set that row was itself not a valid seed:
    then the row is corrected and the reason recorded."""
    ref_all = load_ref(args.ref)
    padref = ref_all.setdefault(args.pad, {})
    floor = padref.setdefault("floor", {"values": {}, "band": {}})
    only = set(args.row or []) or None
    new, sources, src_of = {}, [], {}
    for up in filter(None, (args.cpu_upload, args.gpu_upload)):
        probs = seed_problems(up, only)
        if probs:
            print(f"floor-set: refused: {up}: " + "; ".join(probs) + " (floors come from valid runs only)")
            return 3
        kind, sc = _scores_of(up)
        got = {k: v for k, v in flat_rows(kind, sc).items() if only is None or k in only}
        new.update(got)
        src_of.update({k: up for k in got})
        sources.append(up)
    if only and only - set(new):
        print("floor-set: refused: rows not in the uploads: " + ", ".join(sorted(only - set(new))))
        return 3
    lower = {k: (floor["values"][k], v) for k, v in new.items() if k in floor["values"] and v < floor["values"][k]}
    corrected = {k: "; ".join(p) for k in lower for p in [origin_problems(floor, k)] if p}
    need_word = sorted(k for k in lower if k not in corrected)
    if need_word and not args.owner_word:
        print(f"floor-set: refused: {len(need_word)} rows would fall (e.g. "
              + ", ".join(f"{k} {lower[k][0]}->{lower[k][1]}" for k in need_word[:4])
              + "); a floor never falls without the owner's word (--owner-word TEXT)")
        return 3
    stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
    entry = {"set": stamp, "kit": args.label, "replaced": {k: floor["values"][k] for k in new if k in floor["values"]}}
    if only:
        entry["rows"] = sorted(new)
    if corrected:
        entry["corrected_invalid_origin"] = {k: {"origin": row_label(floor, k), "why": why} for k, why in corrected.items()}
    if need_word:
        entry["owner_word"] = args.owner_word
    if args.note:
        entry["note"] = args.note
    floor.setdefault("history", []).append(entry)
    floor["values"].update(new)
    meta = floor.setdefault("rows", {})
    for k in new:
        meta[k] = {"label": args.label, "source": src_of[k], "set": stamp}
        (floor.get("void") or {}).pop(k, None)
    if not only:
        floor.update({"label": args.label, "source": sources, "set": stamp})
    save_ref(args.ref, ref_all)
    print(f"{args.pad} floor = {args.label}: {len(new)} rows from {len(sources)} uploads"
          + (f" ({len(corrected)} rows corrected from an invalid origin: {', '.join(sorted(corrected))})" if corrected else "")
          + (f" ({len(need_word)} rows lowered on the owner's word)" if need_word else ""))
    return 0


def cmd_pred_set(args):
    """The pad's PRED row: the installed predecessor kit's cold uploads (every row; a row = 0 is refused). It never sets or
    lowers a floor, so a predecessor that FAILed its own floors is accepted. --band PCT overrides the floor's per-row bands."""
    ref_all = load_ref(args.ref)
    padref = ref_all.setdefault(args.pad, {})
    vals, src = {}, []
    for up in filter(None, (args.cpu_upload, args.gpu_upload)):
        kind, sc = _scores_of(up)
        got = flat_rows(kind, sc)
        zero = sorted(k for k, v in got.items() if not v)
        if not got or zero:
            print(f"pred-set: refused: {up}: " + (f"rows = 0: {', '.join(zero)}" if zero else "no scores"))
            return 3
        vals.update(got)
        src.append(up)
    if not vals:
        print("pred-set: refused: no upload given")
        return 3
    old = padref.get("pred")
    padref["pred"] = {"label": args.label, "note": args.note, "values": vals, "source": src,
                      "set": datetime.datetime.now().strftime("%Y-%m-%d %H:%M")}
    if args.band is not None:
        padref["pred"]["band"] = {k: float(args.band) for k in vals}
    if old:
        padref["pred"]["replaced"] = {"label": old.get("label"), "set": old.get("set")}
    save_ref(args.ref, ref_all)
    print(f"pred-set {args.pad}: {args.label}: {len(vals)} rows" + (f" (replaced {old.get('label')})" if old else ""))
    return 0


def cmd_floor_void(args):
    """Remove floor rows whose origin was not a valid seed until a valid run exists (a PASSing kit or `floor-set --row`
    seeds them back). A row with a valid origin is voided only on the owner's word."""
    ref_all = load_ref(args.ref)
    floor = (ref_all.get(args.pad) or {}).get("floor") or {}
    vals, probs = floor.get("values") or {}, {}
    for key in args.row:
        if key not in vals:
            print(f"floor-void: refused: {args.pad} has no floor row {key}")
            return 3
        probs[key] = origin_problems(floor, key)
        if not probs[key] and not args.owner_word:
            print(f"floor-void: refused: {key} came from a valid seed ({row_label(floor, key)}); voiding it needs the "
                  "owner's word (--owner-word TEXT)")
            return 3
    stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
    void = floor.setdefault("void", {})
    old = {}
    for key in args.row:
        old[key] = vals.pop(key)
        void[key] = {"set": stamp, "old": old[key], "origin": row_label(floor, key), "why": args.why,
                     "origin_problems": probs[key]}
        (floor.get("rows") or {}).pop(key, None)
    entry = {"set": stamp, "voided": old, "why": args.why}
    if args.owner_word and not all(probs.values()):
        entry["owner_word"] = args.owner_word
    floor.setdefault("history", []).append(entry)
    save_ref(args.ref, ref_all)
    print(f"{args.pad} floor rows voided until a valid run: " + ", ".join(f"{k} (was {v})" for k, v in sorted(old.items())))
    return 0


def cmd_floor_band(args):
    """Per-row noise bands from repeat runs of the SAME code: each --group is a comma list of uploads; band =
    BAND_K x (max - min) / mean, clamped to BAND_MIN..BAND_MAX, the widest over the groups. Rows without data keep
    FLOOR_BAND."""
    ref_all = load_ref(args.ref)
    floor = ref_all.setdefault(args.pad, {}).setdefault("floor", {"values": {}, "band": {}})
    bands, noisy = {}, []
    for grp in args.group:
        ups = [u for u in grp.split(",") if u]
        if len(ups) < 2:
            print(f"floor-band: a group needs >= 2 uploads of the same code: {grp}")
            return 3
        rows = [flat_rows(*_scores_of(u)) for u in ups]
        for key in set.intersection(*(set(r) for r in rows)):
            vals = [r[key] for r in rows]
            mean = sum(vals) / len(vals)
            if mean <= 0:
                continue
            spread = (max(vals) - min(vals)) * 100.0 / mean
            if BAND_K * spread > BAND_MAX:
                noisy.append(f"{key} {spread:.1f} %")
            b = round(min(BAND_MAX, max(BAND_MIN, BAND_K * spread)), 1)
            bands[key] = max(b, bands.get(key, 0.0))
    floor.setdefault("band", {}).update(bands)
    floor.setdefault("band_sources", []).append({"set": datetime.datetime.now().strftime("%Y-%m-%d %H:%M"),
                                                 "groups": args.group, "note": args.note or ""})
    save_ref(args.ref, ref_all)
    print(f"{args.pad} floor bands: {len(bands)} rows from {len(args.group)} groups: "
          + ", ".join(f"{k}={v:g}" for k, v in sorted(bands.items())))
    if noisy:
        print("NOISY (repeat range x K above the band cap, capped at "
              f"{BAND_MAX:g} %: a measurement problem, not noise): " + "; ".join(noisy))
    return 0


def cmd_direct_set(args):
    """The pad's Direct client row: allowances CLIENT:REASON=N (default none = every graded reason 0)."""
    try:
        allow = _wsd().parse_allow(args.allow)
    except ValueError as e:
        print(f"direct-set: {e}")
        return 3
    ref_all = load_ref(args.ref)
    ref_all.setdefault(args.pad, {})["direct"] = {
        "allow": {f"{c}:{r}": n for (c, r), n in sorted(allow.items())}, "label": args.label,
        "set": f"{datetime.datetime.now():%F %T}"}
    save_ref(args.ref, ref_all)
    print(f"{args.pad} direct client row = {args.label}: allowances "
          + (", ".join(f"{c}:{r}={n}" for (c, r), n in sorted(allow.items())) or "none (all graded reasons 0)"))
    return 0


def cmd_mem_set(args):
    """The pad's memory ceiling (wired, WindowServer resident at GB end + 2 min). Raising it needs --owner-word."""
    ref_all = load_ref(args.ref)
    padref = ref_all.setdefault(args.pad, {})
    old = padref.get("mem") or {}
    up = [k for k, v in (("wired", args.wired), ("ws_resident", args.ws_resident))
          if old.get(k) and v > old[k] and not old.get("provisional")]   # a provisional ceiling is not a bar yet
    if up and not args.owner_word:
        print(f"mem-set: refused: {', '.join(up)} would rise; the ceiling rises only on the owner's word (--owner-word)")
        return 3
    entry = {"wired": args.wired, "ws_resident": args.ws_resident, "label": args.label, "source": args.source,
             "band": args.band, "set": datetime.datetime.now().strftime("%Y-%m-%d %H:%M"),
             **({"provisional": args.provisional} if args.provisional else {}),
             "history": old.get("history", []) + ([{k: old.get(k) for k in ("wired", "ws_resident", "label", "set")}
                                                   | ({"owner_word": args.owner_word} if up else {})] if old else [])}
    padref["mem"] = entry
    save_ref(args.ref, ref_all)
    print(f"{args.pad} mem ceiling = {args.label}: wired {args.wired / 1e9:.2f} GB, WindowServer resident "
          f"{args.ws_resident / 1e9:.2f} GB (+{args.band:g} %)")
    return 0


def ab_verdict(ctrl, arm, floor, targets, mode, padref=None):
    """(VERDICT, detail dict) for one single-change A/B: arm vs control, same kind, both VALID.
    land:   LAND when no row is worse than the control beyond its band and every target row improved beyond its band
            (no targets: neutral is enough); LAND-WITH-PLAN when, beyond that, the only worse rows are workloads that
            each carry a registered recovery plan (plan-add) while the total improves beyond its band (a large net
            recovery is not reverted for one row; the row stays on its plan); else REJECT.
    revert: the arm is the control minus a suspect commit: REVERT-CULPRIT when every target row recovers beyond its band
            (the revert ships unless a proven fix is ready); else REJECT (not the culprit)."""
    if not ctrl["valid"] or not arm["valid"]:
        return "VOID", {"why": [f"control: {', '.join(ctrl['why'])}" if not ctrl["valid"] else "",
                                f"arm: {', '.join(arm['why'])}" if not arm["valid"] else ""]}
    c, a = flat_rows(ctrl["kind"], ctrl["scores"]), flat_rows(arm["kind"], arm["scores"])
    worse, better = [], []
    for key, cv in sorted(c.items()):
        av = a.get(key)
        b = band_of(floor, key)
        if av is None or (cv > 0 and av < cv * (1 - b / 100.0)):
            worse.append((key, av, cv))
        elif av > cv * (1 + b / 100.0) or (cv == 0 and av > 0):
            better.append((key, av, cv))
    tkeys = [t if ":" in t else f"{ctrl['kind']}:{t}" for t in targets]
    improved = [k for k in tkeys if k in {b[0] for b in better}]
    if mode == "revert":
        verdict = "REVERT-CULPRIT" if tkeys and len(improved) == len(tkeys) else "REJECT"
    else:
        verdict = "LAND" if not worse and len(improved) == len(tkeys) else "REJECT"
    plans, unplanned = {}, []
    if mode == "land" and verdict == "REJECT" and worse and len(improved) == len(tkeys):
        tot = f"{ctrl['kind']}:score" if ctrl["kind"] == "gpu" else "cpu:mc"
        for key, _av, _cv in worse:
            pl = recovery_plan(padref or {}, key, None, []) if key != tot else None
            if pl:
                plans[key] = pl
            else:
                unplanned.append(key)
        if not unplanned and tot in {b[0] for b in better}:
            verdict = "LAND-WITH-PLAN"
    return verdict, {"worse": worse, "better": better, "targets": tkeys, "improved": improved, "plans": plans,
                     "unplanned": unplanned}


def _vs_floor_target(padref, key, v):
    out = ""
    fv = (padref.get("floor") or {}).get("values", {}).get(key)
    tv = target_rows(padref).get(key)
    if v is not None and fv:
        out += f", floor {fv} ({pct(v, fv):+.1f} %)"
    if v is not None and tv:
        out += f", target {tv} ({pct(v, tv):+.1f} %)"
    return out


def _fmt_rows(rows):
    return ", ".join(f"{k.split(':', 1)[1]} {a} vs {c} ({pct(a or 0, c):+.1f} %)" for k, a, c in rows) or "none"


def cmd_ab_verdict(args):
    ref_all = load_ref(args.ref)
    floor = ref_all.get(args.pad, {}).get("floor")
    ctrl = run_part(args.control, args.kind, args.spin_pct, args.control_tag)
    arm = run_part(args.arm, args.kind, args.spin_pct, args.arm_tag)
    targets = [t.strip() for t in (args.target or "").split(",") if t.strip()]
    verdict, d = ab_verdict(ctrl, arm, floor, targets, args.mode, ref_all.get(args.pad, {}))
    stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
    if verdict == "VOID":
        line = f"- {stamp} {args.pad} {args.name} vs {args.control_name}: VOID ({'; '.join(w for w in d['why'] if w)})"
    else:
        tot = f"{args.kind}:score" if args.kind == "gpu" else "cpu:mc"
        line = (f"- {stamp} {args.pad} {args.name} vs {args.control_name} ({args.mode}, cold): **{verdict}** | targets "
                f"{', '.join(t.split(':', 1)[1] for t in d['targets']) or 'none'}: improved "
                f"{', '.join(t.split(':', 1)[1] for t in d['improved']) or 'none'} | worse beyond band: "
                f"{_fmt_rows(d['worse'])} | better beyond band: {_fmt_rows(d['better'])} | total "
                f"{flat_rows(arm['kind'], arm['scores']).get(tot)} vs {flat_rows(ctrl['kind'], ctrl['scores']).get(tot)}"
                + _vs_floor_target(ref_all.get(args.pad, {}), tot, flat_rows(arm['kind'], arm['scores']).get(tot))
                + ("".join(f" | plan {k.split(':', 1)[1]}: {v}" for k, v in d.get("plans", {}).items())
                   if verdict == "LAND-WITH-PLAN" else "")
                + (f" | worse rows without a recovery plan (plan-add one to land with a plan): "
                   f"{', '.join(k.split(':', 1)[1] for k in d['unplanned'])}" if d.get("unplanned") else "")
                + f" | arm {arm['evidence'].get('upload')} control {ctrl['evidence'].get('upload')}"
                + (f" | {args.note}" if args.note else ""))
    print(line)
    if args.md and verdict != "VOID":
        new = not os.path.exists(args.md)
        with open(args.md, "a") as f:
            if new:
                f.write("# Single-change A/B landing verdicts (gb-perf-gate.py ab-verdict; owner 12-15 20:58)\n\n"
                        "LAND = no row worse than the control beyond its band and every target improved; "
                        "LAND-WITH-PLAN = the same except worse workload rows that each carry a recovery plan while "
                        "the total improves; "
                        "REVERT-CULPRIT = the revert recovers the targets (S36p42 ships the revert unless a proven fix "
                        "is ready); REJECT otherwise. Confirmed branches merge to claude/next at once (owner 12-15); these "
                        "lines decide what goes into an installed kit: a REJECT or a culprit becomes a revert commit "
                        "before the kit is composed.\n\n")
            f.write(line + "\n")
    return {"LAND": 0, "LAND-WITH-PLAN": 0, "REVERT-CULPRIT": 0, "REJECT": 1, "VOID": 2}[verdict]


def cmd_plan_add(args):
    """A recovery plan for one row more than RECOVERY_PCT below its target: named owner, kind, plan, valid up to --until."""
    if args.kind == "env" and not args.evidence:
        print("plan-add: an env cause needs --evidence (a log/measurement path)")
        return 3
    if kit_seq(args.until) is None:
        print(f"plan-add: --until must be a kit label like S36p42 (got {args.until})")
        return 3
    key = args.row if ":" in args.row else f"gpu:{args.row}"
    ref_all = load_ref(args.ref)
    padref = ref_all.setdefault(args.pad, {})
    row = {"row": key, "owner": args.owner, "kind": args.kind, "plan": args.plan, "evidence": args.evidence or "",
           "until": args.until, "set": datetime.datetime.now().strftime("%Y-%m-%d %H:%M")}
    padref["recovery"] = [r for r in padref.get("recovery", []) if r.get("row") != key] + [row]
    save_ref(args.ref, ref_all)
    line = (f"- {row['set']} PLAN {args.pad} {key} | owner {args.owner} | {args.kind} until {args.until}: {args.plan}"
            + (f" | evidence {args.evidence}" if args.evidence else ""))
    if args.md:
        with open(args.md, "a") as f:
            f.write(line + "\n")
    print(line)
    return 0


def cmd_ref_show(args):
    ref_all = load_ref(args.ref)
    for pad, kinds in sorted(ref_all.items()):
        if not isinstance(kinds, dict):
            print(f"{pad}: {kinds}")
            continue
        for k, r in sorted(kinds.items()):
            if k == "floor":
                print(f"{pad} floor: {r.get('label')} {len(r.get('values', {}))} rows, {len(r.get('band', {}))} measured "
                      f"bands (default {FLOOR_BAND:g} %), set {r.get('set')}")
                for key, m in sorted((r.get("rows") or {}).items()):
                    if m.get("label") != r.get("label"):
                        print(f"{pad} floor row {key} = {r.get('values', {}).get(key)} from {m.get('label')} ({m.get('set')})")
                for key, e in sorted((r.get("void") or {}).items()):
                    print(f"{pad} floor row {key} VOID (was {e.get('old')} from {e.get('origin')}): {e.get('why')}")
                continue
            if k == "pred":
                print(f"{pad} pred (installed predecessor): {r.get('label')} {len(r.get('values', {}))} rows"
                      + (f", note {r.get('note')}" if r.get("note") else "") + f", set {r.get('set')}")
                continue
            if k == "mem":
                print(f"{pad} mem ceiling{' (PROVISIONAL)' if r.get('provisional') else ''}: {r.get('label')} wired {r['wired'] / 1e9:.2f} GB, WindowServer resident "
                      f"{r['ws_resident'] / 1e9:.2f} GB (+{r.get('band', MEM_BAND):g} %), {r.get('source')}")
                continue
            if k == "direct":
                print(f"{pad} direct client row: {r.get('label')}; allowances "
                      + (", ".join(f"{a}={n}" for a, n in sorted((r.get("allow") or {}).items())) or "none (all graded reasons 0)")
                      + f", set {r.get('set')}")
                continue
            if k == "recovery":
                for row in r:
                    print(f"{pad} recovery: {row['row']} {row['kind']} by {row['owner']} until {row['until']}: {row['plan']}")
                continue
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
    p.add_argument("--mem-delay", type=int, default=MEM_DELAY_S, help="memory row: seconds after the Metal attempt")
    p.add_argument("--mem-ssh", default=REAL_SSH, help="memory row: ssh wrapper called as WRAPPER PAD CMD")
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

    p = sub.add_parser("floor-set", help="seed/replace the pad's floor rows from VALID cold uploads of the installed kit")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--cpu-upload", default=None)
    p.add_argument("--gpu-upload", default=None)
    p.add_argument("--label", required=True)
    p.add_argument("--row", action="append", default=None,
                   help="set only this row (repeatable), e.g. 'gpu:Particle Physics'; FLOOR fails on it in the run's "
                        "verdict do not refuse the upload")
    p.add_argument("--note", default=None, help="recorded in the floor history (e.g. the analysis path)")
    p.add_argument("--owner-word", default=None,
                   help="required when a row with a valid origin would fall (quote the owner)")
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_floor_set)

    p = sub.add_parser("pred-set", help="the pad's installed predecessor kit (classes FLOOR failures as inherited or new)")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--cpu-upload", default=None)
    p.add_argument("--gpu-upload", default=None)
    p.add_argument("--label", required=True)
    p.add_argument("--note", default=None, help="the ledger row of the known cause (e.g. W-126)")
    p.add_argument("--band", type=float, default=None, help="one band in %% for every row (default: the floor's per-row bands)")
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_pred_set)

    p = sub.add_parser("floor-void", help="remove floor rows whose origin was not a valid seed until a valid run exists")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--row", action="append", required=True)
    p.add_argument("--why", required=True)
    p.add_argument("--owner-word", default=None, help="required to void a row whose origin was valid")
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_floor_void)

    p = sub.add_parser("floor-band", help="per-row noise bands from repeat uploads of the same code")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--group", action="append", required=True, help="comma list of uploads of the SAME code (repeatable)")
    p.add_argument("--note", default=None)
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_floor_band)

    p = sub.add_parser("mem-set", help="the pad's memory ceiling (raising it needs --owner-word)")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--wired", type=int, required=True, help="bytes")
    p.add_argument("--ws-resident", type=int, required=True, help="bytes")
    p.add_argument("--label", required=True)
    p.add_argument("--source", required=True)
    p.add_argument("--band", type=float, default=MEM_BAND)
    p.add_argument("--provisional", default=None, metavar="WHY",
                   help="report only, never FAIL (seed from a doubtful read; replace with a valid read later)")
    p.add_argument("--owner-word", default=None)
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_mem_set)

    p = sub.add_parser("direct-set", help="the pad's Direct client row (per-client failure allowances, default 0)")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--allow", action="append", default=[], metavar="CLIENT:REASON=N")
    p.add_argument("--label", required=True)
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_direct_set)

    p = sub.add_parser("ab-verdict", help="landing verdict of a single-change A/B (LAND / LAND-WITH-PLAN / REJECT / REVERT-CULPRIT)")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("--control", required=True, help="runner folder of the control arm")
    p.add_argument("--arm", required=True, help="runner folder of the change arm")
    p.add_argument("--control-tag", default=None, help="arm tag in the control folder, e.g. S41_def")
    p.add_argument("--arm-tag", default=None)
    p.add_argument("--control-name", default="S41")
    p.add_argument("--name", required=True, help="the change, e.g. 'NARROW41 (768fb6e9d)'")
    p.add_argument("--kind", choices=["gpu", "cpu"], default="gpu")
    p.add_argument("--target", default=None, help="comma list of workloads the change must improve (land) or recover "
                                                   "(revert); prefix cpu:/gpu: optional")
    p.add_argument("--mode", choices=["land", "revert"], default="land")
    p.add_argument("--md", default=None, help="append the line to this AB-VERDICTS.md")
    p.add_argument("--note", default=None)
    p.add_argument("--spin-pct", type=float, default=SPIN_PCT)
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_ab_verdict)

    p = sub.add_parser("plan-add", help="recovery plan for a row > 10 %% below its target (owner, kind, until)")
    p.add_argument("pad", choices=["pad1", "pad2"])
    p.add_argument("row", help='floor/target key, e.g. "gpu:Video Filter" or "cpu:mc:Photo Editor" (bare = gpu:)')
    p.add_argument("--owner", required=True)
    p.add_argument("--kind", choices=["fix-arm", "revert", "env"], required=True)
    p.add_argument("--plan", required=True)
    p.add_argument("--until", required=True, help="last kit the plan covers, e.g. S36p42")
    p.add_argument("--evidence", default=None)
    p.add_argument("--md", default=None, help="also append the PLAN line to this AB-VERDICTS.md")
    p.add_argument("--ref", default=None)
    p.set_defaults(func=cmd_plan_add)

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
