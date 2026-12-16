#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""PF (smoothness profile) review: per step and rep, frame times from the flip ring joined with the GPU level at each latch (uiprof, the
ring's mach clock), GPU busy %, cluster MHz and load, the top CPU % of WindowServer/Dock/Finder, display state, injected input rate.
Writes OUT/PF-SUMMARY.md, OUT/pf-summary.json and OUT/README.md (step -> files).   usage: pf-review.py OUT"""
import json
import re
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from uiscore import parsers as P  # noqa: E402

STEPS = ("finder-scroll", "mission-control", "osk-type", "lock-login")
C0_CPUS, C1_CPUS = range(0, 6), range(6, 8)   # SM8750: cluster 0 = CPU 0-5, cluster 1 (prime) = CPU 6-7


def pct(v, p):
    return P.percentile(v, p) if v else None


def parse_prof(text):
    g, b, f, l_ = [], [], [], []
    for line in text.splitlines():
        x = line.split()
        if not x:
            continue
        try:
            if x[0] == "G" and len(x) >= 4:
                g.append((int(x[1]), int(x[2]), int(x[3]), x[5] if len(x) > 5 else ""))
            elif x[0] == "B" and len(x) >= 4:
                b.append((int(x[1]), int(x[2]), int(x[3])))
            elif x[0] == "F" and len(x) >= 4:
                f.append((int(x[1]), int(x[2] or 0), int(x[3] or 0)))
            elif x[0] == "L" and len(x) >= 3:
                l_.append((int(x[1]), [tuple(int(v) for v in c.split(",")) for c in x[3:]]))
        except ValueError:
            continue
    return g, b, f, l_


def level_at(g, t):
    lo, hi = 0, len(g) - 1
    if not g or t < g[0][0]:
        return None
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if g[mid][0] <= t:
            lo = mid
        else:
            hi = mid - 1
    return g[lo]


def cluster_load(l_, cpus):
    out = []
    for (t0, a), (t1, z) in zip(l_, l_[1:]):
        busy = tot = 0
        for i in cpus:
            if i < len(a) and i < len(z):
                du, ds, di, dn = (z[i][k] - a[i][k] for k in range(4))
                busy += du + ds + dn
                tot += du + ds + di + dn
        if tot > 0:
            out.append(100.0 * busy / tot)
    return out


def top_cpu(text, names=("WindowServer", "Dock", "Finder")):
    vals = {n: [] for n in names}
    for line in text.splitlines():
        m = re.match(r"\s*(\d+)\s+(\S+(?: \S+)*?)\s+(\d+\.\d+)\s", line)
        if m and m.group(2) in vals:
            vals[m.group(2)].append(float(m.group(3)))
    # the first top sample has no delta (0.0 or since-launch): drop it
    return {n: round(statistics.mean(v[1:]), 1) if len(v) > 1 else None for n, v in vals.items()}


def review(out):
    out = Path(out)
    rows, readme = [], ["# PF smoothness profile: step -> files", "",
                        "Each rep window `PF-<step>-<rep>/`: meta.json (HID events, phases, notes, extra), metrics.json, samples.txt "
                        "(1 s: clock, idle_state incl. display= and frames=, process CPU time), ring-latches.json (flip ring: NEW-surface "
                        "latches, pad mach us), before/after.txt (ui-score snap), log.txt (kernel/WS lines), prof/ (pad side): "
                        "prof.txt (uiprof: G = GPU lvl/MHz/want/why every ~10 ms, B = GPU busy_us/submits, F = cluster MHz every 50 ms, "
                        "L = per-CPU ticks), top.txt (1 s), counters-before/after.txt (sysctl GPU/DPU/cpufreq, A830 ioreg, dmesg "
                        "NativeGopDisplay frame info + 'GPU fence poll deadline' + A830 lines), sample-WindowServer.txt / sample-Dock.txt "
                        "(rep 2 only: sampling perturbs the process). `PF-<step>-ws-log.txt`: WindowServer drop/deadline/timeout/missed/late/"
                        "stall lines over the step's three reps.", "", "| step | rep | dir | sample files |", "|---|---|---|---|"]
    for step in STEPS:
        for rep in (1, 2, 3):
            d = out / f"PF-{step}-{rep}"
            if not d.exists():
                continue
            pdir = d / "prof"
            readme.append(f"| {step} | {rep} | PF-{step}-{rep}/ | {', '.join(sorted(p.name for p in pdir.glob('sample-*'))) or '-'} |")
            meta = json.loads((d / "meta.json").read_text())
            off = meta.get("clock_offset") or 0
            ph = (meta.get("phases") or {}).get(step)
            r = {"step": step, "rep": rep, "notes": meta.get("notes"), "valid": True}
            if not ph or ph[0] is None:
                r["valid"] = False
                rows.append(r)
                continue
            a, b = ph[0] + off, ph[1] + off
            r["seconds"] = round((b - a) / 1e6, 2)
            ring = json.loads((d / "ring-latches.json").read_text()) if (d / "ring-latches.json").exists() else None
            lat = sorted(t for t in P.latch_times_us(ring["entries"], ring["lines"], ring["hz"]) if a <= t <= b) if ring else []
            iv = [(y - x) / 1000.0 for x, y in zip(lat, lat[1:])]
            g, bz, f, l_ = parse_prof((pdir / "prof.txt").read_text()) if (pdir / "prof.txt").exists() else ([], [], [], [])
            g = [x for x in g if a - 2e6 <= x[0] <= b + 1e6]
            r["latches"] = len(lat)
            r["latch_fps"] = round(len(lat) / ((b - a) / 1e6), 1) if b > a else None
            r["ft_p50_ms"], r["ft_p95_ms"] = pct(iv, 50), pct(iv, 95)
            r["ft_max_ms"] = round(max(iv), 1) if iv else None
            # the GPU level at each latch and in the 50 ms before it (a park -> ramp shows as a low level right before a late frame)
            lv = [level_at(g, t) for t in lat]
            hist = {}
            for x in lv:
                if x:
                    hist[x[1]] = hist.get(x[1], 0) + 1
            r["gpu_level_at_latch"] = dict(sorted(hist.items()))
            late = [(t, d_) for t, d_ in zip(lat[1:], iv) if d_ > 18.7]
            r["late_frames"] = len(late)
            r["late_at_level_le2"] = sum(1 for t, _ in late if (level_at(g, t) or (0, 99))[1] <= 2)
            inw = [x for x in g if a <= x[0] <= b]
            r["gpu_level_time_pct"] = {}
            for (t0, lvl, *_), (t1, *_) in zip(inw, inw[1:]):
                r["gpu_level_time_pct"][lvl] = r["gpu_level_time_pct"].get(lvl, 0) + (t1 - t0)
            tot = sum(r["gpu_level_time_pct"].values()) or 1
            r["gpu_level_time_pct"] = {k: round(100.0 * v / tot, 1) for k, v in sorted(r["gpu_level_time_pct"].items())}
            r["gpu_mhz_mean"] = round(statistics.mean(x[2] for x in inw), 0) if inw else None
            bw = [x for x in bz if a <= x[0] <= b]
            r["gpu_busy_pct"] = round(100.0 * (bw[-1][1] - bw[0][1]) / (bw[-1][0] - bw[0][0]), 1) if len(bw) > 1 and bw[-1][0] > bw[0][0] else None
            r["gpu_submits_per_s"] = round((bw[-1][2] - bw[0][2]) / ((bw[-1][0] - bw[0][0]) / 1e6), 1) if len(bw) > 1 and bw[-1][0] > bw[0][0] else None
            fw = [x for x in f if a <= x[0] <= b]
            r["c0_mhz_mean"] = round(statistics.mean(x[1] for x in fw)) if fw else None
            r["c1_mhz_mean"] = round(statistics.mean(x[2] for x in fw)) if fw else None
            lw = [x for x in l_ if a <= x[0] <= b]
            c0, c1 = cluster_load(lw, C0_CPUS), cluster_load(lw, C1_CPUS)
            r["c0_load_pct"] = round(statistics.mean(c0), 1) if c0 else None
            r["c1_load_pct"] = round(statistics.mean(c1), 1) if c1 else None
            r["top_cpu"] = top_cpu((pdir / "top.txt").read_text()) if (pdir / "top.txt").exists() else {}
            smp = (d / "samples.txt").read_text() if (d / "samples.txt").exists() else ""
            disp = re.findall(r" display=(\w+)", smp)
            r["display_on"] = f"{disp.count('on')}/{len(disp)}"
            if disp and disp.count("on") != len(disp):
                r["valid"] = False
            ev = [t + off for t, _ in meta.get("events") or [] if ph[0] <= t <= ph[1]]
            r["input_hz"] = round(len(ev) / ((b - a) / 1e6), 1) if b > a else None
            gaps = sorted((y - x) / 1000.0 for x, y in zip(ev, ev[1:]))
            r["input_gap_p90_ms"] = round(gaps[int(len(gaps) * 0.9)], 1) if gaps else None
            if step == "finder-scroll" and r["input_gap_p90_ms"] and r["input_gap_p90_ms"] > 48:
                r["valid"] = False
                r["void"] = "input starved"
            ht = meta.get("host_timer") or {}
            r["host_timer_p50_ms"] = ht.get("p50_ms")
            rows.append(r)
    (out / "pf-summary.json").write_text(json.dumps(rows, indent=1))
    L = ["# PF summary", "", "Frame times from the flip ring (NEW-surface latches only: undercounts frames that reuse a surface). GPU level "
         "at each latch from uiprof (~10 ms samples, same mach clock). late = interval > 18.7 ms (60 Hz period + 2 ms).", "",
         "| step | rep | valid | display=on | input Hz | latch fps | ft p50/p95/max ms | late | late at GPU lvl<=2 | GPU lvl at latch | "
         "GPU lvl time % | GPU MHz | GPU busy % | submits/s | c0 MHz/load % | c1 MHz/load % | WS/Dock/Finder CPU % |",
         "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for r in rows:
        if "seconds" not in r:
            L.append(f"| {r['step']} | {r['rep']} | no phase | | | | | | | | | | | | | | |")
            continue
        tc = r.get("top_cpu") or {}
        L.append(f"| {r['step']} | {r['rep']} | {r['valid']}{' (' + r['void'] + ')' if r.get('void') else ''} | {r['display_on']} | "
                 f"{r['input_hz']} | {r['latch_fps']} | {r['ft_p50_ms']}/{r['ft_p95_ms']}/{r['ft_max_ms']} | {r['late_frames']} | "
                 f"{r['late_at_level_le2']} | {r['gpu_level_at_latch']} | {r['gpu_level_time_pct']} | {r['gpu_mhz_mean']} | "
                 f"{r['gpu_busy_pct']} | {r['gpu_submits_per_s']} | {r['c0_mhz_mean']}/{r['c0_load_pct']} | {r['c1_mhz_mean']}/{r['c1_load_pct']} | "
                 f"{tc.get('WindowServer')}/{tc.get('Dock')}/{tc.get('Finder')} |")
    (out / "PF-SUMMARY.md").write_text("\n".join(L) + "\n")
    (out / "README.md").write_text("\n".join(readme) + "\n\nSummary: PF-SUMMARY.md / pf-summary.json (tooling/ui-score/pf-review.py).\n")
    print("\n".join(L))


if __name__ == "__main__":
    review(sys.argv[1])
