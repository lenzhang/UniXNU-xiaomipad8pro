#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reads piano-gpu-profile.<program>.<token>.txt files (render/DirectPerfProfile.hpp) and prints:

  1. the capture: program, counters, kernel generation/reapplies, deferred, skipped/late/lost/dropped passes;
  2. a per-frame GPU budget table by pass signature (mode, size, fragment functions);
  3. the top 3 passes by GPU time with their derived metrics;
  4. "bound by X because counter Y = N" only where the rule below holds, else "no single unit dominates";
  5. what these counters CANNOT tell.

Formulas follow Mesa's derived counters (src/freedreno/ds/fd_pps_a7xx.cc @cecc0e96d): GPU clock = CP_ALWAYS_COUNT /
time; % texture pipes busy = TP_BUSY_CYCLES / (#uSPTP x busy cycles); % L1 hit = (L1 requests - misses) / requests;
UCHE/VBIF beat = 32 bytes; texture L2 miss = VBIF_READ_BEATS_TP / 2 per READ_REQUESTS_TP. Our denominator for "busy"
is CP_ALWAYS_COUNT inside the bracket (RBBM_STATUS_MASKED is not selectable: the kernel excludes RBBM).

  --frame-anchor SIG   start a frame at each pass with this signature (default: the signature with the most GPU time)
  --usptp N            uSPTP instances the per-instance unit counters sum over (default 12: Mesa num_sp_cores x 2 with
                       num_sp_cores = num_ccu = 6 for A830; an assumption, see CANNOT)
  --rows               the known-positive rows of tooling/metal/probes/perfrows: check each row's expected unit
"""
import argparse
import collections
import sys

BEAT_BYTES = 32           # fd_pps_a7xx.cc: "PERF_UCHE_VBIF_READ_BEATS_TP * 32"
DOMINANT = 0.70           # a unit busy >= 70% of the pass's cycles (per instance) ...
MARGIN = 1.5              # ... and 1.5x the next unit: only then "bound by"
UNITS = (("SP (shading)", "sp_busy"), ("TP (texturing)", "tp_busy"), ("RB (blend/ROP)", "rb_busy"),
         ("RAS (raster)", "ras_busy"), ("UCHE (L2/memory)", "uche_busy"))
# Units whose busy counter sums over the uSPTP instances (fd_pps_a7xx.cc divides TP/SP by #uSPTP); the others are
# taken as one instance. Which A8XX counters sum over slices is not documented: see CANNOT.
PER_USPTP = {"sp_busy", "tp_busy"}

# The known-positive rows (tooling/metal/probes/perfrows): fragment function -> the unit that must dominate.
ROWS = {"perfrows_fill_fs": "RB (blend/ROP)", "perfrows_tex_fs": "TP (texturing)", "perfrows_alu_fs": "SP (shading)"}


class Pass:
    def __init__(self, keys, pass_id):
        self.id = pass_id
        self.keys = keys
        self.mode = keys.get("mode", "?")
        self.size = keys.get("size", "?")
        self.fs = keys.get("fs", "none")
        self.draws = int(keys.get("draws", 0))
        self.tiles = int(keys.get("tiles", 0))
        self.t_ms = float(keys.get("t_ms", 0))
        b, r = keys.get("calls", "b0/r0").split("/")
        self.calls = (int(b[1:]), int(r[1:]))
        self.sites = {}
        for prefix in ("b", "r"):
            values = {k[2:]: v for k, v in keys.items() if k.startswith(prefix + ".")}
            if values:
                self.sites[prefix] = {k: float(v) for k, v in values.items()}
        w, _, h = self.size.partition("x")
        self.pixels = int(w) * int(h) if w.isdigit() and h.isdigit() else 0

    @property
    def signature(self):
        return f"{self.mode} {self.size} {self.fs}"

    def us(self, site=None):
        sites = [site] if site else self.sites
        return sum(self.sites[s]["us"] for s in sites if s in self.sites)

    def total(self, name):
        return sum(v.get(name, 0.0) for v in self.sites.values())


def parse_line(line):
    keys = {}
    for token in line.split()[2:]:
        key, eq, value = token.partition("=")
        if eq:
            keys[key] = value
    return keys


def read(paths):
    captures, passes = [], []
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as f:
            for raw in f:
                line = raw.rstrip("\n")
                words = line.split()
                if not words:
                    continue
                if words[0] == "gpuprof":
                    captures.append({"path": path, **parse_line("x x " + " ".join(words[2:]))})
                elif words[0] == "pass" and len(words) > 1 and words[1].isdigit():
                    passes.append(Pass(parse_line(line), int(words[1])))
                elif words[0] in ("summary", "end") and captures:
                    captures[-1][words[0]] = parse_line("x x " + " ".join(words[1:]))
    return captures, passes


def frames(passes, anchor):
    """Splits passes (in order) into frames, each starting at an anchor pass."""
    out, current = [], []
    for p in passes:
        if p.signature == anchor and current:
            out.append(current)
            current = []
        current.append(p)
    if current:
        out.append(current)
    return out


def metrics(p, usptp):
    """Derived numbers of one pass (rendering and binning summed); None where a denominator is missing."""
    m = {"gpu_us": p.us(), "bin_us": p.us("b"), "render_us": p.us("r")}
    cycles = p.total("cp_always")
    m["clock_mhz"] = cycles / m["gpu_us"] if m["gpu_us"] and cycles else None
    for label, counter in UNITS:
        instances = usptp if counter in PER_USPTP else 1
        m[label] = p.total(counter) / (cycles * instances) if cycles else None
    req, miss = p.total("tp_l1_req"), p.total("tp_l1_miss")
    m["tp_l1_miss_rate"] = miss / req if req else None
    l2req, l2beats = p.total("uche_rd_req_tp"), p.total("uche_vbif_rd_tp")
    m["tp_l2_miss_rate"] = (l2beats / 2) / l2req if l2req else None
    rd = (p.total("uche_vbif_rd_ch0") + p.total("uche_vbif_rd_ch1")) * BEAT_BYTES
    wr = (p.total("uche_vbif_wr_ch0") + p.total("uche_vbif_wr_ch1")) * BEAT_BYTES
    m["dram_read_mb"], m["dram_write_mb"] = rd / 1e6, wr / 1e6
    m["dram_gbps"] = (rd + wr) / (m["gpu_us"] * 1e3) if m["gpu_us"] else None
    m["tex_dram_mb"] = l2beats * BEAT_BYTES / 1e6
    shaded = p.total("sp_pixels")
    m["fs_instr_per_pixel"] = p.total("sp_fs_instr") / shaded if shaded else None
    m["overdraw"] = p.sites.get("r", {}).get("rb_3d_pixels", 0) / p.pixels if p.pixels else None
    m["blend_fp16_per_pixel"] = p.sites.get("r", {}).get("rb_blend_fp16", 0) / p.pixels if p.pixels else None
    m["lrz_kept"] = (p.total("lrz_visible_pixel") / p.total("lrz_total_pixel")) if p.total("lrz_total_pixel") else None
    m["gmem_rw_mb"] = (p.total("ccu_gmem_read") + p.total("ccu_gmem_write")) * BEAT_BYTES / 1e6
    m["us_per_draw"] = m["gpu_us"] / p.draws if p.draws else None
    return m


def verdict(m):
    """'bound by X because counter Y = N' only when one unit is busy >= DOMINANT and MARGIN x the next one."""
    ranked = sorted(((m[label], label, counter) for label, counter in UNITS if m[label] is not None), reverse=True)
    if not ranked:
        return None, "cannot conclude: no cp_always cycles in this pass"
    top = ranked[0]
    second = ranked[1][0] if len(ranked) > 1 else 0.0
    if top[0] > 1.2:
        return None, (f"cannot conclude: {top[2]} reads {top[0]:.2f} of the pass's cycles per instance (> 1): the "
                      f"instance count (--usptp) does not match this counter")
    if top[0] >= DOMINANT and top[0] >= MARGIN * second:
        return top[1], (f"bound by {top[1]} because {top[2]} = {top[0] * 100:.0f}% of the pass's GPU cycles "
                        f"(next: {ranked[1][1]} {second * 100:.0f}%)" if len(ranked) > 1 else "")
    busy = ", ".join(f"{label} {v * 100:.0f}%" for v, label, _ in ranked)
    return None, f"no single unit dominates ({busy}): cannot conclude a bound from these counters"


def fmt(value, spec=".2f", none="n/a"):
    return none if value is None else format(value, spec)


CANNOT = [
    "A830 countables are taken as Mesa's generic A8XX enum (a8xx_perfcntrs.xml); no A830 table exists to check them.",
    "Per-instance busy ratios assume SP/TP counters sum over --usptp instances and RB/RAS/UCHE count once; a ratio "
    "above 1 means that assumption is wrong for that counter, and the verdict says so instead of concluding.",
    "Binning runs on BR here (concurrent binning off), so b.* counters are BR counters; the BV_* groups are not read, "
    "and BV_VPC/BV_TSE are not selectable at all (the kernel excludes them).",
    "RBBM (GPU busy, status masked) is not selectable: busy shares use CP_ALWAYS_COUNT inside the bracket, which "
    "includes the bracket's own WFI tail and the counter reads.",
    "Frames are cut at the anchor pass; work outside render passes (blits, compute, drawless passes: skipped=no_call) "
    "has no line, so a frame's budget is a lower bound.",
    "A pass that stalls on another pipe or the CPU shows as idle cycles in no unit: low shares everywhere say "
    "'latency or dependency', not which one.",
    "Beats are taken as 32 bytes (Mesa's derived counters); DRAM traffic of the display or other clients is not seen.",
    "The brackets serialize each draw IB call (WFI before and after): absolute times are slightly higher than "
    "unprofiled runs, and overlap between passes is removed.",
]


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--frame-anchor")
    ap.add_argument("--usptp", type=int, default=12)
    ap.add_argument("--rows", action="store_true")
    args = ap.parse_args(argv)
    captures, passes = read(args.files)
    for c in captures:
        status = c.get("status", "ok")
        print(f"capture {c['path']}: program={c.get('program')} token={c.get('token')} status={status} "
              f"generation={c.get('generation', '?')} reapplies={c.get('reapplies', '?')} "
              f"deferred={c.get('deferred', '?')}")
        if "summary" in c:
            s = c["summary"]
            print(f"  passes={s.get('passes')} skipped={s.get('skipped')} late={s.get('late')} lost={s.get('lost')} "
                  f"dropped={s.get('dropped')}")
        if "end" in c:
            print(f"  end reason={c['end'].get('reason')} reapplies={c['end'].get('reapplies')}")
    if not passes:
        print("no pass lines: nothing to analyse")
        return 1 if not captures else 0

    by_sig = collections.defaultdict(list)
    for p in passes:
        by_sig[p.signature].append(p)
    anchor = args.frame_anchor or max(by_sig, key=lambda s: sum(p.us() for p in by_sig[s]))
    split = frames(passes, anchor)
    n = len(split)
    print(f"\nframes: {n} (anchor: {anchor})")
    print(f"{'pass signature':60} {'per frame':>9} {'GPU ms/frame':>12} {'bin ms':>7} {'share':>6} {'us/draw':>8}")
    frame_us = sum(p.us() for p in passes) / max(n, 1)
    for sig, ps in sorted(by_sig.items(), key=lambda kv: -sum(p.us() for p in kv[1])):
        us = sum(p.us() for p in ps) / max(n, 1)
        draws = sum(p.draws for p in ps)
        print(f"{sig[:60]:60} {len(ps) / max(n, 1):9.2f} {us / 1e3:12.3f} "
              f"{sum(p.us('b') for p in ps) / max(n, 1) / 1e3:7.3f} {us / frame_us * 100 if frame_us else 0:5.1f}% "
              f"{fmt(sum(p.us() for p in ps) / draws if draws else None, '.1f'):>8}")
    print(f"{'frame total':60} {'':9} {frame_us / 1e3:12.3f}")

    print("\ntop 3 passes by GPU time (mean over their occurrences):")
    top = sorted(by_sig.items(), key=lambda kv: -sum(p.us() for p in kv[1]))[:3]
    row_results = {}
    for sig, ps in top if not args.rows else by_sig.items():
        agg = Pass({"mode": ps[0].mode, "size": ps[0].size, "fs": ps[0].fs,
                    "draws": str(sum(p.draws for p in ps)), "calls": "b0/r0"}, 0)
        for p in ps:
            for prefix, values in p.sites.items():
                site = agg.sites.setdefault(prefix, collections.Counter())
                site.update(values)
        m = metrics(agg, args.usptp)
        unit, why = verdict(m)
        print(f"- {sig} x{len(ps)}: {m['gpu_us'] / len(ps) / 1e3:.3f} ms each (binning {m['bin_us'] / len(ps) / 1e3:.3f})")
        print(f"  clock {fmt(m['clock_mhz'], '.0f')} MHz; busy per instance: " +
              ", ".join(f"{label} {fmt(m[label] * 100 if m[label] is not None else None, '.0f')}%"
                        for label, _ in UNITS))
        print(f"  TP L1 miss {fmt(m['tp_l1_miss_rate'] and m['tp_l1_miss_rate'] * 100, '.1f')}%, "
              f"TP L2 miss {fmt(m['tp_l2_miss_rate'] and m['tp_l2_miss_rate'] * 100, '.1f')}%, "
              f"texture DRAM {m['tex_dram_mb'] / len(ps):.2f} MB, DRAM r/w {m['dram_read_mb'] / len(ps):.2f}/"
              f"{m['dram_write_mb'] / len(ps):.2f} MB ({fmt(m['dram_gbps'], '.1f')} GB/s)")
        print(f"  FS instr/pixel {fmt(m['fs_instr_per_pixel'], '.1f')}, overdraw {fmt(m['overdraw'], '.2f')}, "
              f"FP16 blend comps/pixel {fmt(m['blend_fp16_per_pixel'], '.2f')}, LRZ kept "
              f"{fmt(m['lrz_kept'] and m['lrz_kept'] * 100, '.0f')}%, GMEM r+w {m['gmem_rw_mb'] / len(ps):.2f} MB, "
              f"{fmt(m['us_per_draw'], '.1f')} us/draw")
        print(f"  {why}")
        if args.rows:
            for fs, want in ROWS.items():
                if fs in sig.split()[-1].split(","):
                    row_results[fs] = (unit == want, want, unit, why)

    print("\nCANNOT be concluded from these counters:")
    for line in CANNOT:
        print(f"- {line}")
    if args.rows:
        print("\nknown-positive rows:")
        ok = True
        for fs, want in ROWS.items():
            got = row_results.get(fs)
            if not got:
                print(f"ROW {fs}: MISSING (no pass with this fragment function)")
                ok = False
                continue
            print(f"ROW {fs}: {'PASS' if got[0] else 'FAIL'} expected {want}, got {got[2] or 'no single unit'}")
            ok &= got[0]
        return 0 if ok else 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
