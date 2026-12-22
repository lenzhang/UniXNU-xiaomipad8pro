# SPDX-License-Identifier: MIT
"""Pure parsers and statistics of tooling/ui-score: no I/O, no clocks (host unit tests: tests/test_parsers.py).

Inputs are what the pad-side collector (pad/ui-collect.sh, pad/uiprobe) prints and the binary flip ring
(package/PianoDpu/DpuFlipRing.h, machdep.piano_dpu_flip_ring).
"""
import base64
import math
import re
import struct

# ------------------------------------------------------------------------------------------------ the flip ring
RING_MAGIC = 0x31524650   # "PFR1"
RING_HEADER = struct.Struct("<IIIIIIQQQII")
RING_ENTRY = struct.Struct("<QIIHHIII")
assert RING_HEADER.size == 56 and RING_ENTRY.size == 32


class RingError(ValueError):
    pass


def parse_ring(data):
    """The sysctl's bytes (or its base64 text) -> header fields and entries (oldest first) with their sequence numbers."""
    if isinstance(data, str):
        data = base64.b64decode("".join(data.split()))
    if len(data) < RING_HEADER.size:
        raise RingError("shorter than the header")
    magic, version, hbytes, ebytes, capacity, count, first, total, now_us, lines, hz = RING_HEADER.unpack_from(data)
    if magic != RING_MAGIC or version != 1 or hbytes != RING_HEADER.size or ebytes != RING_ENTRY.size:
        raise RingError("not a version 1 flip ring")
    if count > capacity or len(data) < RING_HEADER.size + count * RING_ENTRY.size:
        raise RingError("record count does not fit the buffer")
    entries = []
    for i in range(count):
        us, fb, fa, lb, la, latch, work, irqs = RING_ENTRY.unpack_from(data, RING_HEADER.size + i * RING_ENTRY.size)
        entries.append({"seq": first + i, "us": us, "frame_before": fb, "frame_after": fa, "line_before": lb,
                         "line_after": la, "latch_us": latch, "work_us": work, "irqs": irqs})
    return {"capacity": capacity, "count": count, "first": first, "total": total, "now_us": now_us, "lines": lines,
            "hz": hz, "entries": entries}


def build_ring(entries, now_us, lines=2400, hz=120, capacity=8192, first=None, total=None):
    """The inverse of parse_ring (test fixtures): entries are dicts with at least us and line_after."""
    first = entries[0]["seq"] if entries and first is None else (first or 0)
    total = first + len(entries) if total is None else total
    out = RING_HEADER.pack(RING_MAGIC, 1, RING_HEADER.size, RING_ENTRY.size, capacity, len(entries), first, total, now_us,
                           lines, hz)
    for e in entries:
        out += RING_ENTRY.pack(e["us"], e.get("frame_before", 0), e.get("frame_after", 0), e.get("line_before", 0),
                               e.get("line_after", 0), e.get("latch_us", 0), e.get("work_us", 0), e.get("irqs", 0))
    return out


def merge_rings(rings):
    """Several reads joined by sequence number; returns (entries sorted by seq, lost) where lost counts sequence gaps
    between consecutive reads (the ring wrapped between them)."""
    by_seq = {}
    lost = 0
    last_total = None
    for r in rings:
        if last_total is not None and r["entries"] and r["entries"][0]["seq"] > last_total:
            lost += r["entries"][0]["seq"] - last_total
        for e in r["entries"]:
            by_seq[e["seq"]] = e
        last_total = r["total"]
    return [by_seq[s] for s in sorted(by_seq)], lost


def reference_line(entries, lines):
    """The start of the occupied arc of line_after positions (grade_flip_ring.py / piano-frametime flip_ring.c)."""
    if not lines or lines > 65535:
        return 0
    seen = bytearray(lines)
    marked = 0
    for e in entries:
        if e["line_after"] < lines:
            seen[e["line_after"]] = 1
            marked += 1
    if not marked:
        return 0
    best = best_end = run = 0
    for i in range(2 * lines):
        if seen[i % lines]:
            run = 0
        else:
            run += 1
            if best < run <= lines:
                best, best_end = run, i % lines
    return (best_end + 1) % lines if best else 0


def latch_times_us(entries, lines, hz):
    """Each record's latch time in microseconds: the record time minus the lines since the reference line."""
    if not entries:
        return []
    hz = hz or 120
    ref = reference_line(entries, lines)
    out = []
    for e in entries:
        t = float(e["us"])
        if lines and e["line_after"] < lines:
            t -= ((e["line_after"] + lines - ref) % lines) * 1e6 / (lines * hz)
        out.append(t)
    return out


# ------------------------------------------------------------------------------------------------ statistics
def percentile(values, p):
    """Nearest-rank percentile (p in 0..100) of a list; None when empty."""
    if not values:
        return None
    s = sorted(values)
    k = max(1, int(math.ceil(p / 100.0 * len(s))))
    return s[min(k, len(s)) - 1]


def frame_stats(times_us, start_us, end_us, period_ms=1000.0 / 60, active_gap_ms=250.0, keep_intervals=False):
    """Presented-frame statistics of the latches inside [start, end).

    Intervals longer than active_gap_ms split the window into active segments (content stopped changing: not a miss).
    Inside the segments, an interval of k target periods (rounded) holds k - 1 missed frames. Percentiles are over the
    active intervals in milliseconds. per_second is the latch count of each whole second from start.
    """
    kept = sorted(t for t in times_us if start_us <= t < end_us)
    span_s = max(1e-9, (end_us - start_us) / 1e6)
    intervals = [(b - a) / 1000.0 for a, b in zip(kept, kept[1:])]
    active = [d for d in intervals if d <= active_gap_ms]
    missed = sum(max(0, int(round(d / period_ms)) - 1) for d in active)
    seconds = int(span_s)
    per_second = [0] * max(seconds, 0)
    for t in kept:
        i = int((t - start_us) / 1e6)
        if 0 <= i < seconds:
            per_second[i] += 1
    shown = len(active) + missed
    extra = {"intervals": [round(d, 3) for d in active]} if keep_intervals else {}
    return {**extra,
        "latches": len(kept),
        "rate_hz": len(kept) / span_s,
        "active_intervals": len(active),
        "segments": 1 + sum(1 for d in intervals if d > active_gap_ms) if kept else 0,
        "p50_ms": percentile(active, 50),
        "p95_ms": percentile(active, 95),
        "p99_ms": percentile(active, 99),
        "max_ms": max(active) if active else None,
        "missed": missed,
        "missed_pct": (100.0 * missed / shown) if shown else None,
        "per_second": per_second,
        "per_10s": [sum(per_second[i:i + 10]) for i in range(0, len(per_second), 10)],
    }


def first_after(times_sorted, t):
    """The first latch time > t (binary search), or None."""
    lo, hi = 0, len(times_sorted)
    while lo < hi:
        mid = (lo + hi) // 2
        if times_sorted[mid] <= t:
            lo = mid + 1
        else:
            hi = mid
    return times_sorted[lo] if lo < len(times_sorted) else None


def input_to_photon(event_us, latch_us, limit_ms=500.0):
    """Latency of each input event to the first latch after it (ms); events with nothing within limit_ms count as
    'none'. Returns (latencies, none)."""
    s = sorted(latch_us)
    out, none = [], 0
    for e in event_us:
        t = first_after(s, e)
        if t is None or (t - e) / 1000.0 > limit_ms:
            none += 1
        else:
            out.append((t - e) / 1000.0)
    return out, none


def null_wait(latch_us, start_us, end_us, step_us=7919.0):
    """The wait from evenly spread instants of a window with no input to the next latch: what input_to_photon would
    report by chance from unrelated flips (caret blink, clock, animations). A low value means the probe is contaminated."""
    s = sorted(latch_us)
    out = []
    t = start_us
    while t < end_us:
        n = first_after(s, t)
        if n is not None:
            out.append((n - t) / 1000.0)
        t += step_us
    return out


# ------------------------------------------------------------------------------------------------ text counters
def sections(text):
    """'== name' blocks -> {name: text}."""
    out, name, buf = {}, None, []
    for line in text.splitlines():
        if line.startswith("== "):
            if name is not None:
                out[name] = "\n".join(buf).strip()
            name, buf = line[3:].strip(), []
        else:
            buf.append(line)
    if name is not None:
        out[name] = "\n".join(buf).strip()
    return out


KV_RE = re.compile(r'([A-Za-z_][\w.-]*)=("[^"]*"|\S+)')


def parse_kv(text):
    """key=value pairs (quoted values kept without quotes); later keys win except that repeated keys are listed."""
    out = {}
    for k, v in KV_RE.findall(text or ""):
        v = v.strip('"')
        if k in out:
            prev = out[k]
            out[k] = prev + [v] if isinstance(prev, list) else [prev, v]
        else:
            out[k] = v
    return out


def parse_word_numbers(text):
    """'replay 1 recoveries 0 jobs_replayed 0' -> {'replay': 1, 'recoveries': 0, ...} (a word followed by an integer)."""
    out = {}
    toks = (text or "").split()
    for a, b in zip(toks, toks[1:]):
        if re.fullmatch(r"[A-Za-z_][\w-]*", a) and re.fullmatch(r"-?\d+", b):
            out.setdefault(a, int(b))
    return out


CP_ROW = re.compile(r"(submit-to-start|cp-exec|fence-drain|signal) n=(\d+) mean=(\d+) p50=(\d+) p95=(\d+) max=(\d+)")


def parse_cp_timing(text):
    """machdep.piano_gpu_cp_timing -> {'samples', 'seen', rows: {name: {n, mean, p50, p95, max}}}; None for 'none'."""
    if not text or text.strip().startswith("none") or "cp-timing" not in text:
        return None
    head = parse_kv(text.split("(")[0])
    rows = {}
    for m in CP_ROW.finditer(text):
        rows[m.group(1)] = {k: int(v) for k, v in zip(("n", "mean", "p50", "p95", "max"), m.groups()[1:])}
    return {"samples": int(head.get("samples", 0)), "seen": int(head.get("seen", 0)), "rows": rows}


def parse_idle_state(text):
    kv = parse_kv(text)
    for k in ("hz", "target", "frames", "transitions", "failures", "inputs"):
        v = kv.get(k)
        if isinstance(v, list):
            v = v[0]
        if v is not None and re.fullmatch(r"-?\d+", str(v)):
            kv[k] = int(v)
    return kv


def display_on(idle_text):
    v = parse_kv(idle_text or "").get("display")
    return (v[0] if isinstance(v, list) else v) == "on"


# "m2 policy N writes N": captures from kernels before k27 0174, which could switch the clean policy.
SNAP_CLEAN = re.compile(r"clean: (?:m2 policy -?\d+ writes \d+ )?latched (\d+) full (\d+) to-boot (\d+) underruns (\d+)")
SNAP_RECOVERY = re.compile(r"recovery: dropped (\d+) frames \(cursor (\d+)\), underrun (\d+) frames stayed")


def parse_dpu_snapshot(text):
    """The counters the scorecard uses from machdep.piano_dpu_snapshot (absent fields stay out)."""
    out = {}
    m = SNAP_CLEAN.search(text or "")
    if m:
        out.update(latched=int(m.group(1)), clean_underruns=int(m.group(4)))
    m = SNAP_RECOVERY.search(text or "")
    if m:
        out.update(dropped=int(m.group(1)), cursor_dropped=int(m.group(2)), underrun_frames=int(m.group(3)))
    return out


def parse_flip_trace(text):
    """machdep.native_gop_flip_trace (optional, added by a separate job): every 'name=N' / 'name N' counter."""
    if not text or text.strip() == "absent":
        return None
    out = {k: int(v) for k, v in KV_RE.findall(text) if re.fullmatch(r"-?\d+", v)}
    for k, v in parse_word_numbers(text).items():
        out.setdefault(k, v)
    return out


def flip_trace_suspects(before, after):
    """Deltas of the flip trace counters that name copies, flicker suspects or underruns."""
    if before is None or after is None:
        return None
    out = {}
    for k, v in after.items():
        if re.search(r"cop(y|ied)|flicker|suspect|underrun|tear|black", k) and k in before:
            out[k] = v - before[k]
    return out


VT_HEVC = re.compile(r"(\S+) hw_decode_frames (\d+) zero_copy_frames (\d+) cpu_copy_frames (\d+)")


def parse_video_vt(text):
    """Read per-codec frame counters from archived UI score captures."""
    return {m.group(1): (int(m.group(2)), int(m.group(3)), int(m.group(4))) for m in VT_HEVC.finditer(text or "")}


def video_delta(before, after):
    hw = zc = cpu = 0
    for k, (h, z, c) in after.items():
        b = before.get(k, (0, 0, 0))
        hw, zc, cpu = hw + h - b[0], zc + z - b[1], cpu + c - b[2]
    return {"hw_decode_frames": hw, "zero_copy_frames": zc, "cpu_copy_frames": cpu}


def parse_ps_time(s):
    """ps TIME ('1:02.34', '12:01:02.34' or '1-02:03:04') -> seconds."""
    days = 0
    if "-" in s:
        d, s = s.split("-", 1)
        days = int(d)
    parts = [float(p) for p in s.split(":")]
    secs = 0.0
    for p in parts:
        secs = secs * 60 + p
    return days * 86400 + secs


def parse_snap_ps(text):
    """'pid ppid time etime comm' rows -> {basename: [(pid, cpu_s, etime_s)]}."""
    out = {}
    for line in (text or "").splitlines():
        f = line.split(None, 4)
        if len(f) < 5:
            continue
        name = f[4].rsplit("/", 1)[-1]
        out.setdefault(name, []).append((int(f[0]), parse_ps_time(f[2]), parse_ps_time(f[3])))
    return out


def parse_samples(text):
    """The sampler file -> {'clock': [(mach_us, wall_us)], 'display': [bool], 'proc': {name: [(i, pid, cpu_s)]},
    'cp': [parsed cp timing], 'cpreset': 'ok'|'refused'|None, 'ended': bool}."""
    out = {"clock": [], "display": [], "proc": {}, "cp": [], "cpreset": None, "ended": False}
    for line in (text or "").splitlines():
        if line.startswith("cpreset "):
            out["cpreset"] = line.split()[1]
        elif line.startswith("S "):
            f = line.split()
            if len(f) >= 3:
                out["clock"].append((int(f[1]), int(f[2])))
        elif line.startswith("I "):
            out["display"].append(display_on(line[2:]))
        elif line.startswith("P "):
            f = line.split()
            if len(f) >= 4:
                out["proc"].setdefault(f[1], []).append((len(out["clock"]) - 1, int(f[2]), parse_ps_time(f[3])))
        elif line.startswith("C "):
            cp = parse_cp_timing(line[2:].replace("|", "\n"))
            if cp:
                out["cp"].append(cp)
        elif line.strip() == "END":
            out["ended"] = True
    return out


def cpu_percent(samples, name):
    """Mean CPU % of a process over the sampler window from its cumulative CPU time; a pid change (restart) is
    reported and the time of each pid is summed. Returns (percent or None, pids seen)."""
    rows = samples["proc"].get(name.replace(" ", "_"), [])
    clock = samples["clock"]
    if len(rows) < 2 or len(clock) < 2:
        return None, sorted({r[1] for r in rows})
    by_pid = {}
    for i, pid, cpu in rows:
        by_pid.setdefault(pid, []).append((i, cpu))
    used = sum(v[-1][1] - v[0][1] for v in by_pid.values())
    i0, i1 = rows[0][0], rows[-1][0]
    span = (clock[i1][0] - clock[i0][0]) / 1e6 if i1 > i0 else 0
    return (100.0 * used / span if span > 0 else None), sorted(by_pid)


def cp_exec_p95(samples):
    """GPU cp-exec p95 over the sampler's 2 s chunks: n-weighted mean of the chunk p95s, and the largest chunk p95 (us)."""
    rows = [c["rows"]["cp-exec"] for c in samples["cp"] if "cp-exec" in c["rows"] and c["rows"]["cp-exec"]["n"] > 0]
    n = sum(r["n"] for r in rows)
    if not n:
        return None, None, 0
    return sum(r["p95"] * r["n"] for r in rows) / n, max(r["p95"] for r in rows), n


# ------------------------------------------------------------------------------------------------ the unified log
FLIP_MODE = re.compile(r"flip mode: (\d+) swaps flipped .*?, (\d+) copied \(")
FRAME_INFO = re.compile(r"frame info: mode \d+ phase -?\d+ us send \d+; .*?(\d+) swaps reported with their latch, (\d+) without one")


DPU_FLIPS = re.compile(r"PianoDpu: flips: (\d+) in the last (\d+) s \((\d+) in all: .*?; (\d+) shown again; .*?refused: format (\d+) "
                       r"planes (\d+) size (\d+) stride (\d+) align (\d+) memory (\d+) slots (\d+) clean (\d+) off (\d+);.*?state (.+)$")
DPU_RECOVERY = re.compile(r"PianoDpu: recovery: dropped (\d+) frames \(cursor (\d+)\), underrun (\d+) frames stayed")


def dpu_lines(text):
    """PianoDpu's 60 s summary and its recovery line: [(flips in window, refused total, state)], last recovery (dropped,
    underrun) or None."""
    flips, rec = [], None
    for line in (text or "").splitlines():
        m = DPU_FLIPS.search(line)
        if m:
            flips.append((int(m.group(1)), sum(int(m.group(i)) for i in range(5, 14)), m.group(14).strip()))
        m = DPU_RECOVERY.search(line)
        if m:
            rec = (int(m.group(1)), int(m.group(3)))
    return flips, rec


def log_counts(text):
    """Counts and the first/last cumulative values of the lines the scorecard reads from the window's log."""
    flips = [(int(m.group(1)), int(m.group(2))) for m in FLIP_MODE.finditer(text or "")]
    infos = [(int(m.group(1)), int(m.group(2))) for m in FRAME_INFO.finditer(text or "")]
    lines = (text or "").splitlines()

    def count(pattern):
        r = re.compile(pattern)
        return sum(1 for l in lines if r.search(l))

    return {
        "flip_mode_lines": len(flips),
        "flipped_delta": flips[-1][0] - flips[0][0] if len(flips) >= 2 else None,
        "copied_delta": flips[-1][1] - flips[0][1] if len(flips) >= 2 else None,
        "copied_last": flips[-1][1] if flips else None,
        "frame_info_lines": len(infos),
        "frame_info_stamped_delta": infos[-1][0] - infos[0][0] if len(infos) >= 2 else None,
        "aerial_hw_rows": count(r"sync-completion: dsta pid \d+ name WallpaperAerials .*hardware-decode 1"),
        "aerial_sw_rows": count(r"sync-completion: dsta pid \d+ name WallpaperAerials .*hardware-decode 0"),
        "vt_start_admit": count(r"PianoVideoVT start codec .* decision admit"),
        "vt_start_refuse": count(r"PianoVideoVT start codec .* decision refuse"),
        "vt_refused": count(r"dfrm refused|measured load refused|cycle refused reason load"),
        "vt_software_sessions": count(r"decodes this VT session in software"),
        "gpu_recover": count(r"GPU RECOVER"),
        "gpu_fault": count(r"gpu fault"),
        "ws_starts": count(r"WindowServer.*Server is starting"),
        "not_responding": count(r"is not responding"),
        "lines": len(lines),
        "dpu_summary_lines": len(dpu_lines(text)[0]),
        "dpu_refused_last": dpu_lines(text)[0][-1][1] if dpu_lines(text)[0] else None,
        "dpu_states": sorted({f[2] for f in dpu_lines(text)[0]}),
        "dpu_recovery_last": dpu_lines(text)[1],
    }


def parse_crashes(text):
    """'mtime path' rows -> {path: mtime}."""
    out = {}
    for line in (text or "").splitlines():
        f = line.split(" ", 1)
        if len(f) == 2 and f[0].isdigit():
            out[f[1]] = int(f[0])
    return out


def new_crashes(before, after):
    return sorted(p for p, m in after.items() if p not in before or before[p] != m)


LAUNCH_RE = re.compile(r"launch owner=(.+?) t0_mach_us=(\d+) open_ms=([\d.]+) pid_ms=(-?[\d.]+) window_ms=(-?[\d.]+) "
                       r"t1_mach_us=(\d+) pid=(\d+) result=(\w+)")


def parse_launch(text):
    m = LAUNCH_RE.search(text or "")
    if not m:
        return None
    return {"owner": m.group(1), "t0_mach_us": int(m.group(2)), "open_ms": float(m.group(3)), "pid_ms": float(m.group(4)),
            "window_ms": float(m.group(5)), "t1_mach_us": int(m.group(6)), "pid": int(m.group(7)), "result": m.group(8)}


def clock_offset(samples):
    """Host-to-pad clock: samples of (host_send_us, pad_mach_us, host_recv_us); the minimum round trip wins.
    Returns (offset such that pad = host + offset, half round trip us)."""
    best = min(samples, key=lambda s: s[2] - s[0])
    return best[1] - (best[0] + best[2]) / 2.0, (best[2] - best[0]) / 2.0


# uigpuload (pad/uigpuload.m) log: per-second rows, calibration steps and the summary ("gpuload done ...").
GPULOAD_RE = re.compile(r"^gpuload (done|calibrate|t=)(.*)$")


def _kv(text):
    out = {}
    for k, v in re.findall(r"(\w+)=(\S+)", text):
        try:
            out[k] = int(v)
        except ValueError:
            try:
                out[k] = float(v)
            except ValueError:
                out[k] = v
    return out


def parse_gpuload(text):
    """{'done': summary dict or None, 'calibrate': [...], 'seconds': [...]} from uigpuload's log; result 'absent' without a summary."""
    res = {"done": None, "calibrate": [], "seconds": []}
    for line in (text or "").splitlines():
        m = GPULOAD_RE.match(line.strip())
        if not m:
            continue
        kind, rest = m.group(1), m.group(2)
        if kind == "done":
            res["done"] = _kv(rest)
        elif kind == "calibrate":
            res["calibrate"].append(_kv(rest))
        else:
            res["seconds"].append(_kv("t=" + rest))
    res["result"] = res["done"].get("result", "?") if res["done"] else "absent"
    res["iters"] = (res["done"] or {}).get("iters") or (res["seconds"][-1].get("iters") if res["seconds"] else None)
    return res


def gpuload_summary(load):
    """The load's summary: its own 'done' line, or (a load ended by a signal before it wrote one, or an older uigpuload) one rebuilt
    from the per-second rows after calibration: frames, mean fps, median of the rows' GPU p50 / p95, last iters. None: no load."""
    load = load or {}
    if load.get("done") and load["done"].get("result") == "ok":
        return dict(load["done"], source="summary")
    rows = [r for r in load.get("seconds") or [] if r.get("t", 0) >= 2.0 and r.get("fps") is not None]
    if not rows:
        return None
    med = lambda v: sorted(v)[(len(v) - 1) // 2]
    return {"frames": rows[-1].get("frames"), "fps": sum(r["fps"] for r in rows) / len(rows),
            "gpu_ms_p50": med([r["gpu_ms_p50"] for r in rows]), "gpu_ms_p95": med([r["gpu_ms_p95"] for r in rows]),
            "iters": rows[-1].get("iters"), "result": "ok", "source": f"{len(rows)} per-second rows (no summary line)"}
