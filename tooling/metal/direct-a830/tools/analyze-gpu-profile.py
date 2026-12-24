#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reads piano-gpu-profile.<program>.<token>.txt files (render/DirectPerfProfile.hpp; gpuprof 1 and 2, full and
compact lines) and prints:

  1. the capture: program, set, kernel generation/reapplies, skipped/late/lost passes and DROPPED lines;
  2. a per-frame GPU budget by pass signature (mode, size, fragment functions). Frames come from the capture's
     "frame" lines (the swap or present, by submit fence); a capture without them is cut at an anchor signature and
     says so;
  3. the top 3 signatures by GPU time, every number per occurrence: work rates against the validated ceilings, the
     time those rates explain and the unexplained rest, then the set's own derived metrics;
  4. with --draws: the fragment variants (ir3 statistics) and the per-draw facts and sums of a draws= capture;
  5. what these counters CANNOT tell.

Verdicts come only from work-rate ceilings measured on the known-positive rows (tooling/metal/probes/perfrows, pad1
12-24): a pass at >= 85 % of one ceiling is "throughput-limited by" that unit. The busy counters are summed over
their block's instances and read 96-100 % per instance in every row, whichever unit the row loads: they are printed as
"non-idle", never as a bound.

  --frame-anchor SIG   for captures without frame lines: start a frame at each pass with this signature ("mode size
                       fs"; default: the signature with the most GPU time)
  --rows               check every known-positive row signature (ROW_SIGNATURES) on the given row captures
  --draws              print the variant and per-draw sections
"""
import argparse
import bisect
import collections
import sys

BEAT_BYTES = 32           # fd_pps_a7xx.cc @cecc0e96d: "PERF_UCHE_VBIF_READ_BEATS_TP * 32"
BOUND = 0.85              # a pass at >= 85 % of a validated ceiling is limited by that unit

# Work-rate ceilings per GPU clock (cp_always), summed over instances. Measured on the known-positive rows, captures
# pad1-perfctr-20261224-085024/captures-rows{,2} (4 files, 120 passes per row):
#   instr: alu row 399.4-400.4/clk, every pass at 1100 MHz; confirmed by a second workload (Weather post_process
#          401.7/clk, its time fully explained);
#   tex:   tex row 29.2-31.7/clk, every pass at 1100 MHz;
#   px:    fill row 32.0-38.5/clk at 1100 MHz (91 passes, mean 34.3), but 36-47/clk when DCVS ran it at 600-1030 MHz:
#          the sysmem fill row is held by something outside the core clock, so px shares carry +-10 % at 1100 MHz and
#          understate a pixel limit at lower clocks.
CEILINGS = (
    ("instr", "sp_fs_instr", 400.0, "SP issue (FS instructions)"),
    ("px", "rb_3d_pixels", 34.5, "RB pixel output"),
    ("tex", "tp_l1_req", 31.0, "TP L1 requests"),
)

# Known positives: each row's share of every ceiling must fall in its range (machine-checked by --rows).
ROW_SIGNATURES = {
    "perfrows_fill_fs": {"px": (0.90, 1.20), "instr": (0.0, 0.15), "tex": (0.0, 0.05)},   # px: see CEILINGS
    "perfrows_tex_fs": {"tex": (0.90, 1.10), "px": (0.0, 0.15), "instr": (0.0, 0.30)},
    "perfrows_alu_fs": {"instr": (0.90, 1.10), "px": (0.0, 0.05), "tex": (0.0, 0.05)},
}

# Busy counters and the instances they sum over (12-24 rows: sp 11.5-12/clk, rb 5.8-6, ras 2.2-3, tp <= 11.65,
# uche <= 1.94, cp 1). Two UCHE instances is an inference from the 1.94 maximum.
NON_IDLE = (("SP", "sp_busy", 12), ("TP", "tp_busy", 12), ("RB", "rb_busy", 6), ("RAS", "ras_busy", 3),
            ("UCHE", "uche_busy", 2), ("CP", "cp_busy", 1))

# Counters a known-positive row has moved as their name says (the three ceilings, the clock, the shaded pixels) or
# whose meaning the rows fixed (the busy counters: non-idle instance sums). Everything else is printed as read.
VALIDATED = {"cp_always", "sp_fs_instr", "rb_3d_pixels", "sp_pixels", "tp_l1_req",
             "sp_busy", "tp_busy", "rb_busy", "ras_busy", "uche_busy", "cp_busy"}

# Derived metrics by counter availability: (label, numerator counters, denominator counters, scale, format). A metric
# prints only when every counter it names is in the capture's set; an empty denominator means per occurrence.
DERIVED = (
    # sp
    ("resident waves per uSPTP", ("sp_wave_ctx_cycles",), ("cp_always",), 1 / 12, ".2f"),
    ("SP non-execution share of busy", ("sp_nonexec",), ("sp_busy",), 1, ".1%"),
    ("long-sync share of wave cycles", ("sp_long_sync",), ("sp_wave_ctx_cycles",), 1, ".1%"),
    ("short-sync share of wave cycles", ("sp_short_sync",), ("sp_wave_ctx_cycles",), 1, ".1%"),
    ("SP stall on TP / busy", ("sp_stall_tp",), ("sp_busy",), 1, ".1%"),
    ("SP stall on RB / busy", ("sp_stall_rb",), ("sp_busy",), 1, ".1%"),
    ("SP stall on VPC / busy", ("sp_stall_vpc",), ("sp_busy",), 1, ".1%"),
    ("SP stall on UCHE / busy", ("sp_stall_uche",), ("sp_busy",), 1, ".1%"),
    ("EFU share of FS instr", ("sp_fs_efu",), ("sp_fs_instr",), 1, ".1%"),
    ("EFU working cycles per clk", ("sp_efu_cycles",), ("cp_always",), 1, ".2f"),
    ("full-ALU share of FS instr", ("sp_fs_full_alu",), ("sp_fs_instr",), 1, ".1%"),
    ("half-ALU share of FS instr", ("sp_fs_half_alu",), ("sp_fs_instr",), 1, ".1%"),
    ("tex share of FS instr", ("sp_fs_tex",), ("sp_fs_instr",), 1, ".1%"),
    ("bary share of FS instr", ("sp_fs_bary",), ("sp_fs_instr",), 1, ".1%"),
    ("flow-control share of FS instr", ("sp_fs_cflow",), ("sp_fs_instr",), 1, ".1%"),
    ("divergent branches per flow-control instr", ("sp_branch_diverge",), ("sp_fs_cflow",), 1, ".3f"),
    ("SP icache L1 miss rate", ("sp_icl1_miss",), ("sp_icl1_req",), 1, ".2%"),
    ("HLSQ L0 instruction miss rate", ("hlsq_l0_ins_miss",), ("hlsq_l0_ins_miss", "hlsq_l0_ins_hit"), 1, ".2%"),
    ("HLSQ FS stall per clk", ("hlsq_fs_stall",), ("cp_always",), 1, ".2f"),
    ("HLSQ starving SP (FS) per clk", ("hlsq_fs_starving_sp",), ("cp_always",), 1, ".2f"),
    ("FS instr per pixel", ("sp_fs_instr",), ("rb_3d_pixels",), 1, ".1f"),
    ("quad lanes per pixel (1 = no helpers)", ("sp_quads",), ("rb_3d_pixels",), 4, ".2f"),
    ("killed per shaded pixel", ("sp_pixels_killed",), ("rb_3d_pixels",), 1, ".3f"),
    # ras
    ("draws", ("pc_draws",), (), 1, ".0f"),
    ("instances per draw", ("pc_instances",), ("pc_draws",), 1, ".1f"),
    ("IA vertices per draw", ("pc_ia_vertices",), ("pc_draws",), 1, ".1f"),
    ("IA primitives per draw", ("pc_ia_prims",), ("pc_draws",), 1, ".1f"),
    ("dead primitives share", ("pc_dead_prim",), ("pc_dead_prim", "pc_live_prim"), 1, ".1%"),
    ("TSE trivially rejected share", ("tse_trivial_rej",), ("tse_input_prim",), 1, ".1%"),
    ("TSE zero-pixel share", ("tse_zero_pixel",), ("tse_input_prim",), 1, ".1%"),
    ("TSE visible share", ("tse_visible_prim",), ("tse_input_prim",), 1, ".1%"),
    ("pixels per visible primitive", ("sp_pixels",), ("tse_visible_prim",), 1, ".0f"),
    ("fully covered 8x4 share", ("ras_full_8x4_tiles",), ("ras_8x4_tiles",), 1, ".1%"),
    ("fully covered super-tile share", ("ras_full_super_tiles",), ("ras_super_tiles",), 1, ".1%"),
    ("quad lanes per pixel (ras set)", ("sp_quads",), ("sp_pixels",), 4, ".2f"),
    ("LRZ partial 8x8 share", ("lrz_partial_8x8",), ("lrz_partial_8x8", "lrz_full_8x8"), 1, ".1%"),
    ("LRZ killed primitives", ("lrz_prim_killed",), (), 1, ".0f"),
    ("LRZ killed tiles", ("lrz_tile_killed",), (), 1, ".0f"),
    ("Z fail share", ("rb_z_fail",), ("rb_z_pass", "rb_z_fail"), 1, ".1%"),
    ("late-Z share", ("rb_late_z",), ("rb_early_z", "rb_late_z"), 1, ".1%"),
    # cp
    ("CP busy per clk", ("cp_busy",), ("cp_always",), 1, ".2f"),
    ("CP busy while GFX idle per clk", ("cp_busy_gfx_idle",), ("cp_always",), 1, ".3f"),
    ("CP IB1 starve per clk", ("cp_starve_ib1",), ("cp_always",), 1, ".3f"),
    ("CP IB2 starve per clk", ("cp_starve_ib2",), ("cp_always",), 1, ".3f"),
    ("CP sync stall per clk", ("cp_sync_stall",), ("cp_always",), 1, ".3f"),
    ("CP PM4 WFI stall per clk", ("cp_pm4_wfi_stall",), ("cp_always",), 1, ".3f"),
    ("CP system WFI stall per clk", ("cp_sys_wfi_stall",), ("cp_always",), 1, ".3f"),
    ("CP wait on other pipe per clk", ("cp_wait_other_pipe",), ("cp_always",), 1, ".3f"),
    ("CP pipe-out stall per clk", ("cp_pipe_out_stall",), ("cp_always",), 1, ".3f"),
    ("CP draw exec per clk", ("cp_draw_exec",), ("cp_always",), 1, ".3f"),
    ("CP memory pool empty per clk", ("cp_mempool_empty",), ("cp_always",), 1, ".3f"),
    ("CP cache flushes per draw", ("cp_cache_flush",), ("pc_draws",), 1, ".2f"),
    ("PC busy per clk", ("pc_busy",), ("cp_always",), 1, ".3f"),
    ("PC starved of draws per clk", ("pc_starve_di",), ("cp_always",), 1, ".3f"),
    ("PC pre-draw stall cycles per draw", ("pc_predraw_stalls",), ("pc_draws",), 1, ".0f"),
    ("HLSQ busy per clk", ("hlsq_busy",), ("cp_always",), 1, ".3f"),
    ("HLSQ stall on SP state per clk", ("hlsq_stall_sp_state",), ("cp_always",), 1, ".3f"),
)


def keys_of(words):
    out = {}
    for token in words:
        key, eq, value = token.partition("=")
        if eq:
            out[key] = value
    return out


def number(text, default=0.0):
    try:
        return float(text)
    except (TypeError, ValueError):
        return default


class Group:
    """Sums of every occurrence of one pass signature (or one draw of one signature): streaming, nothing per pass."""

    def __init__(self, key):
        self.key = key
        self.n = 0
        self.draws = 0
        self.pixels = 0
        self.calls = [0, 0]
        self.sites = {"b": collections.Counter(), "r": collections.Counter()}
        self.names = set()

    def add(self, draws, pixels, calls, sites):
        self.n += 1
        self.draws += draws
        self.pixels += pixels
        self.calls[0] += calls[0]
        self.calls[1] += calls[1]
        for prefix, values in sites.items():
            self.sites[prefix].update(values)
            self.names.update(values)

    def merge(self, other):
        self.n += other.n
        self.draws += other.draws
        self.pixels += other.pixels
        self.calls = [a + b for a, b in zip(self.calls, other.calls)]
        for prefix in ("b", "r"):
            self.sites[prefix].update(other.sites[prefix])
        self.names |= other.names

    def us(self, site=None):
        return sum(self.sites[s]["us"] for s in ([site] if site else ("b", "r")))

    def total(self, name):
        return self.sites["b"][name] + self.sites["r"][name]

    def has(self, *names):
        return all(n in self.names for n in names)


class Capture:
    def __init__(self, path):
        self.path = path
        self.header = {}
        self.counters = []
        self.set = "work"
        self.summary = {}
        self.end = {}
        self.frames = []          # (fence, t_ms)
        self.light = []           # (fence, key, us, binning us) per pass, in file order
        self.variants = {}        # id -> keys
        self.draw_facts = collections.defaultdict(dict)   # pass id -> draw index -> keys
        self.draw_sums = {}       # (key, draw index) -> Group
        self.pass_key = {}        # pass id -> key


def parse_sites(words, capture, compact):
    """The b/r sites of a pass or drawc line: {prefix: {name: value}} with "us" the bracket time."""
    sites = {}
    if compact:
        for token in words:
            prefix, eq, values = token.partition("=")
            if eq and prefix in ("b", "r") and "," in values:
                v = values.split(",")
                site = {"us": number(v[0])}
                for name, value in zip(capture.counters, v[1:]):
                    site[name] = number(value)
                sites[prefix] = site
    else:
        for token in words:
            key, eq, value = token.partition("=")
            if eq and key[:2] in ("b.", "r."):
                sites.setdefault(key[0], {})[key[2:]] = number(value)
    return sites


def read(paths):
    """Streams the files into Capture objects and signature Groups (a 20 s WindowServer capture stays small)."""
    captures, groups = [], {}
    for path in paths:
        c = None
        with open(path, encoding="utf-8", errors="replace") as f:
            for raw in f:
                words = raw.split()
                if not words:
                    continue
                kind = words[0]
                if kind == "gpuprof":
                    c = Capture(path)
                    captures.append(c)
                    c.header = keys_of(words[2:])
                    c.header["version"] = words[1] if len(words) > 1 else "?"
                    c.set = c.header.get("set", "work")
                    if "counters" in c.header:
                        c.counters = [t.split(":")[0] for t in c.header["counters"].split(",") if t]
                    continue
                if c is None:
                    continue
                if kind in ("pass", "p") and len(words) > 1 and words[1].isdigit():
                    compact = kind == "p"
                    k = keys_of(words[2:])

                    def get(full, short):
                        return k.get(short if compact else full)

                    size = get("size", "s") or "?"
                    key = (c.set, get("mode", "m") or "?", size, get("fs", "f") or "none")
                    b, _, r = (get("calls", "c") or "b0/r0").partition("/")
                    calls = (int(number(b[1:])), int(number(r[1:])))
                    w, _, h = size.partition("x")
                    pixels = int(w) * int(h) if w.isdigit() and h.isdigit() else 0
                    sites = parse_sites(words[2:], c, compact)
                    groups.setdefault(key, Group(key)).add(int(number(get("draws", "d"))), pixels, calls, sites)
                    c.light.append((int(number(get("fence", "fe"))), key, sum(s.get("us", 0.0) for s in sites.values()),
                                    sites.get("b", {}).get("us", 0.0)))
                    c.pass_key[int(words[1])] = key
                elif kind == "frame" and len(words) > 1:
                    k = keys_of(words[2:])
                    c.frames.append((int(number(k.get("fence"))), number(k.get("t_ms"))))
                elif kind == "fsv" and len(words) > 1:
                    c.variants[words[1]] = keys_of(words[2:])
                elif kind == "draw" and len(words) > 2 and words[1].isdigit() and words[2].isdigit():
                    c.draw_facts[int(words[1])][int(words[2])] = keys_of(words[3:])
                elif kind == "drawc" and len(words) > 2 and words[1].isdigit() and words[2].isdigit():
                    key = c.pass_key.get(int(words[1]))
                    if key is not None:
                        index = int(words[2])
                        c.draw_sums.setdefault((key, index), Group((key, index))).add(
                            1, 0, (0, 1), parse_sites(words[3:], c, True))
                elif kind in ("summary", "end"):
                    setattr(c, kind, keys_of(words[1:]))
    return captures, groups


def dropped(c):
    """Lines lost at the max_mb cap: the end line's count (gpuprof 2), else the last summary's."""
    for source in (c.end, c.summary):
        if "dropped" in source:
            return int(number(source["dropped"]))
    return 0


class Frames:
    def __init__(self):
        self.n = 0
        self.us = collections.Counter()
        self.bin_us = collections.Counter()
        self.count = collections.Counter()

    def add(self, key, us, bin_us):
        self.us[key] += us
        self.bin_us[key] += bin_us
        self.count[key] += 1


def frame_split(c, anchor):
    """The complete frames of a capture: (Frames, how they were found, passes outside complete frames).

    With frame lines, frame i holds the passes whose fence lies in (fence of frame i-1, fence of frame i]; passes up to
    the first frame line and after the last one are outside. Without them (or when the fences do not order most passes),
    a frame starts at each anchor pass."""
    out = Frames()
    if len(c.frames) >= 2:
        fences = sorted(f for f, _ in c.frames)
        outside = 0
        for fence, key, us, bin_us in c.light:
            i = bisect.bisect_left(fences, fence)
            if fence and 0 < i < len(fences):
                out.add(key, us, bin_us)
            else:
                outside += 1
        if outside <= len(c.light) // 2:
            times = sorted(t for _, t in c.frames)
            out.n = len(fences) - 1
            return out, f"frame lines, {(times[-1] - times[0]) / out.n:.2f} ms apart", outside
        out = Frames()
        note = f"frame lines do not order the passes ({outside} of {len(c.light)} outside), "
    else:
        note = "no frame lines, "
    started = False
    for _, key, us, bin_us in c.light:
        if key == anchor:
            out.n += 1
            started = True
        if started:
            out.add(key, us, bin_us)
    out.n = max(out.n, 1)
    return out, note + f"cut at anchor '{' '.join(anchor[1:])}' (approximate)", 0


def rates(g):
    """Each ceiling for a group: {short: (per clk, share of ceiling, explained us)}; None without a clock."""
    clk, us = g.total("cp_always"), g.us()
    if not clk:
        return None
    out = {}
    for short, counter, ceiling, _ in CEILINGS:
        if g.has(counter):
            per_clk = g.total(counter) / clk
            out[short] = (per_clk, per_clk / ceiling, us * per_clk / ceiling)
    return out


def limiter(g):
    r = rates(g)
    if not r:
        return None, "cannot conclude: no cp_always cycles or no ceiling counter in this pass"
    short, (per_clk, share, _) = max(r.items(), key=lambda kv: kv[1][1])
    label = next(lbl for s, _, _, lbl in CEILINGS if s == short)
    if share >= BOUND:
        return short, (f"throughput-limited by {label}: {per_clk:.1f}/clk = {share * 100:.0f}% of its validated "
                       f"ceiling")
    return None, (f"at no validated throughput ceiling (highest: {label} {share * 100:.0f}%): the rest is latency, "
                  f"synchronization, occupancy or a unit without a validated ceiling")


def derived(g):
    out = []
    for label, num, den, scale, spec in DERIVED:
        if not g.has(*num) or not g.has(*den):
            continue
        n = sum(g.total(x) for x in num)
        d = sum(g.total(x) for x in den) if den else g.n
        if d:
            checked = all(x in VALIDATED for x in num + den)
            out.append((label, format(n / d * scale, spec) + ("" if checked else " [unvalidated]")))
    return out


def fmt(value, spec=".2f", none="n/a"):
    return none if value is None else format(value, spec)


def describe(g, indent="  "):
    """Every number per occurrence of the signature."""
    n = max(g.n, 1)
    lines = []
    us = g.us()
    clk = g.total("cp_always")
    lines.append(f"clock {fmt(clk / us if us and clk else None, '.0f')} MHz; {g.draws / n:.0f} draws and "
                 f"{g.calls[1] / n:.0f} rendering calls per occurrence; "
                 f"{fmt(us / g.draws if g.draws else None, '.1f')} us/draw")
    r = rates(g)
    if r:
        best = max(e for _, _, e in r.values())
        lines.append("work rates: " + ", ".join(
            f"{lbl} {r[s][0]:.1f}/clk ({r[s][1] * 100:.0f}% of {ceil:g})" for s, _, ceil, lbl in CEILINGS if s in r))
        rest = us - best
        shaded = g.total("rb_3d_pixels")
        draw_calls = g.draws / n * (g.calls[1] / n)
        lines.append(f"explained by the highest ceiling {best / n / 1e3:.3f} ms of {us / n / 1e3:.3f} ms; unexplained "
                     f"{rest / n / 1e3:.3f} ms" +
                     (f" = {rest * 1e3 / shaded:.2f} ns per shaded pixel" if shaded else "") +
                     (f", {rest / n / draw_calls:.1f} us per draw x call" if draw_calls else ""))
    lines.append(limiter(g)[1])
    if clk:
        busy = [f"{name} {g.total(c) / (clk * inst) * 100:.0f}%" for name, c, inst in NON_IDLE if g.has(c)]
        if busy:
            lines.append("non-idle per instance (not a bound): " + ", ".join(busy))
    if g.pixels:
        if g.has("rb_3d_pixels"):
            lines.append(f"overdraw {g.total('rb_3d_pixels') / g.pixels:.2f} (RB 3D pixels per target pixel)")
        if g.has("rb_blend_fp16"):
            lines.append(f"FP16 blend components per pixel {g.sites['r']['rb_blend_fp16'] / g.pixels:.2f} "
                         f"(UNVALIDATED: rb_blend_fp16 and rb_blender_cycles read 0 in every 12-24 capture)")
    if g.has("tp_l1_req", "tp_l1_miss") and g.total("tp_l1_req"):
        text = f"TP L1 miss {g.total('tp_l1_miss') / g.total('tp_l1_req') * 100:.1f}%"
        if g.has("uche_rd_req_tp", "uche_vbif_rd_tp") and g.total("uche_rd_req_tp"):
            text += (f", L2 miss {g.total('uche_vbif_rd_tp') / 2 / g.total('uche_rd_req_tp') * 100:.1f}%, texture "
                     f"DRAM {g.total('uche_vbif_rd_tp') * BEAT_BYTES / n / 1e6:.2f} MB")
        lines.append(text)
    if g.has("uche_vbif_rd_ch0", "uche_vbif_rd_ch1", "uche_vbif_wr_ch0", "uche_vbif_wr_ch1"):
        rd = (g.total("uche_vbif_rd_ch0") + g.total("uche_vbif_rd_ch1")) * BEAT_BYTES
        wr = (g.total("uche_vbif_wr_ch0") + g.total("uche_vbif_wr_ch1")) * BEAT_BYTES
        lines.append(f"DRAM r/w {rd / n / 1e6:.2f}/{wr / n / 1e6:.2f} MB "
                     f"({fmt((rd + wr) / (us * 1e3) if us else None, '.1f')} GB/s)")
    if g.has("lrz_total_pixel", "lrz_visible_pixel") and g.total("lrz_total_pixel"):
        lines.append(f"LRZ kept {g.total('lrz_visible_pixel') / g.total('lrz_total_pixel') * 100:.0f}%")
    if g.has("ccu_gmem_read", "ccu_gmem_write"):
        lines.append(f"GMEM r+w {(g.total('ccu_gmem_read') + g.total('ccu_gmem_write')) * BEAT_BYTES / n / 1e6:.2f} MB")
    d = derived(g)
    if d:
        lines.append("; ".join(f"{label} {value}" for label, value in d))
    return [indent + x for x in lines]


def signature_text(key, sets):
    s = " ".join(key[1:])
    return s if len(sets) == 1 else f"[{key[0]}] {s}"


CANNOT = [
    "Busy counters (sp/tp/rb/ras/uche/cp_busy) are instance sums of non-idle cycles; per instance SP and RB read "
    "96-100 % in the fill, tex and alu rows alike, so they never name a bound here.",
    "Ceilings exist for three rates only (FS instruction issue, RB pixels, TP L1 requests), measured on one tablet at "
    "1100 MHz; VPC, LRZ, CCU/GMEM, UCHE/DRAM bandwidth and EFU have none, so time spent there counts as unexplained.",
    "Unexplained time is time at no validated ceiling: latency, synchronization, low occupancy, or a unit without a "
    "ceiling. The sp and cp sets split it further; nothing here splits it to the cycle.",
    "rb_blend_fp16 and rb_blender_cycles read 0 in every 12-24 capture (WindowServer blending included): unvalidated. "
    "ras_8x4_tiles reads 16640 for 67 M pixels in the fill row: not a count of 8x4 tiles; its ratios are unvalidated.",
    "Metrics marked [unvalidated] use counters no known-positive row has checked (VALIDATED lists the checked ones); "
    "the sp, ras and cp sets need their own row capture before a number from them decides anything.",
    "The px ceiling is not core-clock invariant (fill row 32.0-38.5/clk at 1100 MHz, up to 46.8/clk at 600 MHz): px "
    "shares carry +-10 % and understate a pixel limit when the GPU clock is low.",
    "A830 countables are Mesa's generic A8XX enum (a8xx_perfcntrs.xml @cecc0e96d); a counter is only as good as a row "
    "that moves it.",
    "Binning runs on BR (concurrent binning off), so b.* are BR counters; BV groups are not read.",
    "Work outside render passes (blits, compute, drawless passes: skipped=no_call) has no line, so a frame's budget is "
    "a lower bound.",
    "Each draw IB call is bracketed by WFIs (and with brackets=draw, each draw): times are serialized times, overlap "
    "between passes or draws is removed.",
    "Beats are taken as 32 bytes; DRAM traffic of the display or other clients is not seen.",
]


def row_check(groups):
    """Every ROW_SIGNATURES row against the passes of that fragment function: (ok, lines)."""
    lines, ok = [], True
    for fs, want in ROW_SIGNATURES.items():
        g = Group(("rows", fs))
        for key, m in groups.items():
            if fs in key[3].split(","):
                g.merge(m)
        if not g.n:
            lines.append(f"ROW {fs}: MISSING (no pass with this fragment function)")
            ok = False
            continue
        r = rates(g) or {}
        if not r:
            lines.append(f"ROW {fs}: FAIL no clock or no ceiling counter")
            ok = False
            continue
        # A set without a ceiling's counter (sp, ras, cp) checks the ceilings it has and says which it could not.
        bad = [f"{s} {r[s][1] * 100:.1f}% outside {lo * 100:.0f}-{hi * 100:.0f}%"
               for s, (lo, hi) in want.items() if s in r and not lo <= r[s][1] <= hi]
        absent = [s for s in want if s not in r]
        expected = next(s for s, (lo, _) in want.items() if lo >= BOUND)
        got, _ = limiter(g)
        if expected in r and got != expected:
            bad.append(f"limiter {got or 'none'} != {expected}")
        shares = ", ".join(f"{s} {r[s][1] * 100:.1f}%" for s, *_ in CEILINGS if s in r)
        lines.append(f"ROW {fs}: {'PASS' if not bad else 'FAIL'} limiter {got or 'none'} ({shares}; {g.n} passes)" +
                     (f" [not in this set: {', '.join(absent)}]" if absent else "") +
                     ("" if not bad else ": " + "; ".join(bad)))
        extra = derived(g)
        if extra:
            lines.append("    " + "; ".join(f"{label} {value}" for label, value in extra))
        ok &= not bad
    return ok, lines


def print_draws(captures):
    for c in captures:
        if not c.variants and not c.draw_facts:
            continue
        print(f"\nfragment variants ({c.path}):")
        for vid, k in sorted(c.variants.items()):
            print(f"- {vid} {k.get('name')}: instrs {k.get('instrs')} (nops {k.get('nops')}), loops {k.get('loops')}, "
                  f"cat {k.get('cat')}, full/half regs {k.get('full_regs')}/{k.get('half_regs')}, max_waves "
                  f"{k.get('max_waves')}, ss/sy {k.get('ss')}/{k.get('sy')}, discard {k.get('discard')}, private "
                  f"{k.get('private_bytes')} B")
        by_key = collections.defaultdict(dict)
        for pass_id, draws in c.draw_facts.items():
            key = c.pass_key.get(pass_id)
            if key:
                for index, facts in draws.items():
                    by_key[key].setdefault(index, facts)
        for key, draws in by_key.items():
            sums = {i: c.draw_sums.get((key, i)) for i in draws}
            total = sum(g.us() / g.n for g in sums.values() if g and g.n)
            print(f"\ndraws of {' '.join(key[1:])} (set {key[0]}; facts of its first occurrence"
                  f"{'; time and rates per occurrence, serialized by the brackets' if total else ''}):")
            for i in sorted(draws):
                f = draws[i]
                g = sums[i]
                name = c.variants.get(f.get("fsv"), {}).get("name", f.get("fsv"))
                text = (f"  {i:3} {name} {f.get('prim')} v={f.get('vertices')} i={f.get('instances')} "
                        f"indirect={f.get('indirect')} params={f.get('params')} blend={f.get('blend')} "
                        f"fbf={f.get('fbf')} z={f.get('depth_test')}/{f.get('depth_write')} wfi={f.get('wfi')}")
                if g and g.n:
                    text += f"  {g.us() / g.n:.1f} us ({g.us() / g.n / total * 100 if total else 0:.0f}%)"
                    r = rates(g)
                    if r:
                        text += " " + ", ".join(f"{s} {v[1] * 100:.0f}%" for s, v in r.items())
                    extra = derived(g)[:4]
                    if extra:
                        text += "; " + "; ".join(f"{label} {value}" for label, value in extra)
                print(text)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--frame-anchor")
    ap.add_argument("--rows", action="store_true")
    ap.add_argument("--draws", action="store_true")
    args = ap.parse_args(argv)
    captures, groups = read(args.files)
    lost = 0
    for c in captures:
        h = c.header
        print(f"capture {c.path}: gpuprof {h.get('version')} program={h.get('program')} token={h.get('token')} "
              f"set={c.set} format={h.get('format', 'full')} draws={h.get('draws', 'none')} "
              f"status={h.get('status', 'ok')} generation={h.get('generation', '?')} "
              f"reapplies={h.get('reapplies', '?')}")
        if c.summary:
            s = c.summary
            print(f"  passes={s.get('passes')} skipped={s.get('skipped')} late={s.get('late')} lost={s.get('lost')}")
        if c.end:
            print(f"  end reason={c.end.get('reason')} passes={c.end.get('passes')} "
                  f"frames={c.end.get('frames', 'n/a')} reapplies={c.end.get('reapplies')}")
        n = dropped(c)
        lost += n
        print(f"  dropped lines: {n}" + (" -- INCOMPLETE: the max_mb cap was hit; rerun with format=compact or a "
                                         "larger max_mb" if n else ""))
    if not groups:
        print("no pass lines: nothing to analyse")
        return 1 if not captures else 0

    sets = {key[0] for key in groups}
    anchor = None
    if args.frame_anchor:
        anchor = next((k for k in groups if " ".join(k[1:]) == args.frame_anchor), None)
    if anchor is None:
        anchor = max(groups, key=lambda k: groups[k].us())
    frames = Frames()
    notes = []
    for c in captures:
        f, how, outside = frame_split(c, anchor)
        frames.n += f.n
        frames.us.update(f.us)
        frames.bin_us.update(f.bin_us)
        frames.count.update(f.count)
        notes.append(f"{c.path}: {f.n} frames from {how}" + (f"; {outside} passes outside complete frames"
                                                             if outside else ""))
    n = max(frames.n, 1)
    print(f"\nframes: {frames.n}")
    for note in notes:
        print(f"  {note}")
    print(f"{'pass signature':64} {'per frame':>9} {'GPU ms/frame':>12} {'bin ms':>7} {'share':>6} {'us/draw':>8}")
    frame_us = sum(frames.us.values()) / n
    ranked = sorted(groups.items(), key=lambda kv: -kv[1].us())
    for key, g in ranked:
        if not frames.count[key]:
            continue
        us = frames.us[key] / n
        print(f"{signature_text(key, sets)[:64]:64} {frames.count[key] / n:9.2f} {us / 1e3:12.3f} "
              f"{frames.bin_us[key] / n / 1e3:7.3f} {us / frame_us * 100 if frame_us else 0:5.1f}% "
              f"{fmt(g.us() / g.draws if g.draws else None, '.1f'):>8}")
    print(f"{'frame total':64} {'':9} {frame_us / 1e3:12.3f}")
    if lost:
        print(f"  ({lost} lines dropped: the table covers the captured passes only)")

    print("\ntop 3 signatures by GPU time (every number per occurrence):")
    for key, g in ranked[:3]:
        print(f"- {signature_text(key, sets)} x{g.n}: {g.us() / g.n / 1e3:.3f} ms each "
              f"(binning {g.us('b') / g.n / 1e3:.3f})")
        for line in describe(g):
            print(line)
    if args.draws:
        print_draws(captures)

    print("\nCANNOT be concluded from these counters:")
    for line in CANNOT:
        print(f"- {line}")
    if args.rows:
        ok, lines = row_check(groups)
        print("\nknown-positive rows:")
        for line in lines:
            print(line)
        return 0 if ok else 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
