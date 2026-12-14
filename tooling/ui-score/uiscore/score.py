# SPDX-License-Identifier: MIT
"""The scorecard: SPEC.md's targets applied to the per-scenario metrics (runner.compute) -> rows and a markdown table.

Every row says how it was measured: 'direct' (the counter the spec names), 'proxy' (the best the image gives; the
follow-up counter is named in FOLLOW_UPS) or 'n/a'. A value whose known-positive did not move is VOID, never a PASS."""
from . import parsers as P

FOLLOW_UPS = {
    "i2p": "kernel: HID event arrival time (PianoDwc3 input report / IOHIDEvent timestamp) recorded next to the flip ring's "
           "latch times, e.g. a per-latch 'last input event us' field in DpuFlipRing.h Entry, so input-to-photon is one clock",
    "flicker": "machdep.native_gop_flip_trace (flip trace ring with copied / reshown / flicker-suspect counters; separate job)",
    "copied": "a live copied-frame counter sysctl (today only the 60 s 'flip mode:' log line carries it)",
    "launch": "none needed (uiprobe polls the window list every 5 ms); a WindowServer first-commit stamp per pid would be exact",
    "video-drop": "player-side dropped-frame counters (AVPlayer/VT 'frames dropped') or a per-session presented-frame counter "
                  "in PianoVideoVT; today: flip-ring cadence vs its median interval",
    "wake": "PianoSleep wake timestamp + first latch after wake in the ring (the mach clock pauses in sleep)",
    "cp": "cp timing is a 256-submission window; a per-frame cp-exec histogram since reset would remove the 2 s chunking",
}


def verdict(value, target, cmp="<="):
    if value is None:
        return "n/a"
    if isinstance(value, str):
        return value
    ok = {"<=": value <= target, "<": value < target, ">=": value >= target, "==": value == target}[cmp]
    return "PASS" if ok else "FAIL"


def row(rows, scen, metric, value, target, cmp, kind, note="", void=None):
    if void:
        v = f"VOID({void})"
    elif target == "" and cmp == "":
        v = "info"
    else:
        v = verdict(value, target, cmp)
    rows.append({"scenario": scen, "metric": metric, "value": value, "target": f"{cmp} {target}", "verdict": v, "kind": kind,
                 "note": note})


def pooled_intervals(results, picks):
    iv, missed, shown, lit = [], 0, 0, True
    for sid, phases in picks:
        r = results.get(sid)
        if not r:
            continue
        lit = lit and r["display_ok"]
        for name, fs in r["phases"].items():
            if any(name.startswith(p) for p in phases):
                iv += fs.get("intervals", [])
                missed += fs["missed"]
                shown += fs["active_intervals"] + fs["missed"]
    return iv, missed, shown, lit


def build(results, whole=None):
    rows = []
    R = results
    # ---- presented frame time, S3-S5 pooled (flip ring: latched new surfaces = composed desktop frames)
    picks = [("S3", ["drag"]), ("S4", ["safari-scroll", "finder-scroll"]), ("S5", ["mission-control"])]
    iv, missed, shown, lit = pooled_intervals(R, picks)
    void = None if iv else "no latches in S3-S5"
    if iv and not lit:
        void = "display not lit"
    starved = input_starved(R.get("S3"))
    if iv and not void and starved:
        void = starved
    for p, tgt in ((50, 16.7), (95, 20.0), (99, 33.0)):
        row(rows, "S3-S5", f"presented frame p{p} (ms)", r1(P.percentile(iv, p)), tgt, "<=", "direct", "flip ring latches", void)
    row(rows, "S3-S5", "missed frames (%)", r1(100.0 * missed / shown) if shown else None, 2.0, "<", "proxy",
        "60 Hz grid gaps inside active segments", void)
    for sid, phases in picks:
        r = R.get(sid)
        if not r:
            continue
        ivs, ms, sh, l = pooled_intervals(R, [(sid, phases)])
        row(rows, sid, "presented p95 / missed% / latches/s",
            f"{r1(P.percentile(ivs, 95))} / {r1(100.0 * ms / sh) if sh else '-'} / {r1(r['frames']['rate_hz'])}", "", "", "direct",
            r.get("title", ""))
        for kind, d in sorted((r.get("input") or {}).items()):
            row(rows, sid, f"injected {kind} events/s (ack step p50 ms)", f"{d.get('per_s')} ({d.get('step_p50_ms')})", "", "", "direct",
                "known-positive for the frame numbers: under 60 drag events/s the input sets the rate")
    busy_drag(rows, R)
    # ---- GPU per frame
    for sid in ("S2", "S3", "S3B", "S4", "S5"):
        r = R.get(sid)
        if not r:
            continue
        cp = r["cp"]
        row(rows, sid, "GPU cp-exec p95 (ms)", r1(cp["p95_wmean_ms"]), 12.0, "<=", "direct",
            f"n={cp['n']} worst 2 s chunk {r1(cp['p95_max_ms'])}", None if cp["n"] else "no cp samples")
    # ---- copies, flicker, underruns
    cop = (whole or {}).get("copied_delta")
    row(rows, "run", "copy-path frames", cop, 0, "==", "direct",
        f"'flip mode:' cumulative copied, run end {(whole or {}).get('copied_last')} vs boot baseline {(whole or {}).get('baseline_copied_last')}",
        None if cop is not None else "no flip mode lines")
    whole = whole or {}
    ft = [r["flip_trace"] for r in R.values() if r.get("flip_trace") is not None]
    if ft:
        sus = sum(v for d in ft for k, v in d.items() if "flicker" in k or "suspect" in k)
        row(rows, "run", "flicker suspects", sus, 0, "==", "direct", "machdep.native_gop_flip_trace")
    else:
        row(rows, "run", "flicker suspects", None, 0, "==", "n/a",
            f"no flip trace on the image; proxy: PianoDpu recovery dropped frames delta = {whole.get('dpu_dropped_delta')}")
    und = [r["dpu"].get("clean_underruns", 0) + r["dpu"].get("underrun_frames", 0) for r in R.values() if r["dpu"]]
    if und:
        row(rows, "run", "DPU underruns", sum(und), 0, "==", "direct", "piano_dpu_snapshot clean/recovery counters")
    else:
        row(rows, "run", "DPU underruns", whole.get("dpu_underrun_delta"), 0, "==", "direct",
            f"'PianoDpu: recovery:' cumulative line vs the boot baseline; {whole.get('dpu_summary_lines')} 60 s summaries "
            f"(known positive), states {whole.get('dpu_states')}", None if whole.get("dpu_summary_lines") else "no PianoDpu summary line")
    ht = host_timer_info(R, whole)
    if ht and ht.get("p50_ms") is not None:
        gap = ht.get("gap_ms", 8.0)
        gap_s = int(gap) if float(gap).is_integer() else r1(gap)
        detail = ", ".join(p for p in (
            f"p90 {r1(ht['p90_ms'])} ms" if ht.get("p90_ms") is not None else "",
            f"max {r1(ht['max_ms'])} ms" if ht.get("max_ms") is not None else "",
            f"n={ht['n']}" if ht.get("n") is not None else "",
        ) if p)
        note = "pacing busy-waits; informational" + (f" ({detail})" if detail else "")
        row(rows, "run", "host timer", f"sleep({gap_s} ms) p50 {r1(ht['p50_ms'])} ms", "", "", "direct", note)
    # ---- input to photon
    for sid, kinds, tgt in (("S3", ["probe-drag"], 50.0), ("S3B", ["probe-drag"], 50.0), ("S4", ["probe-scroll"], 50.0), ("S6", ["probe-type"], 50.0),
                            ("A2", ["probe-key"], 50.0), ("A1", ["probe-scroll"], 50.0)):
        r = R.get(sid)
        if not r:
            continue
        lat = [v for k in kinds for v in r["i2p"].get(k, {}).get("lat", [])]
        none = sum(r["i2p"].get(k, {}).get("none", 0) for k in kinds)
        nulls = r["i2p"].get("null", {})
        null = ", ".join(f"{k} p50 {r1(v['p50_ms'])}" for k, v in nulls.items())
        row(rows, sid, f"input-to-photon p95 (ms) [{','.join(kinds)}]", r1(P.percentile(lat, 95)), tgt, "<=", "proxy",
            f"n={len(lat)} unanswered={none} clock +-{r1(r['clock_half_rtt_ms'])} ms; chance wait {null or '-'}",
            None if lat else "no answered probes")
    # ---- launches
    for sid in sorted(R):
        for l in R[sid]["launches"]:
            lab = l.get("label", "")
            if lab not in ("cold", "warm"):
                continue
            ms = l.get("window_ms")
            val = None if ms is None or ms < 0 else round(ms / 1000.0, 2)
            row(rows, sid, f"launch {l['owner']} {lab} (s)", val, 3.0 if lab == "cold" else 1.0, "<=", "direct",
                f"open -> first on-screen window ({l.get('result')})", None if val is not None else str(l.get("result")))
    # ---- wake
    r = R.get("S9")
    if r:
        e = r["extra"]
        v = e.get("first_latch_ms")
        row(rows, "S9", "wake to first new frame (s)", round(v / 1000, 3) if v is not None else None, 3.0, "<=", "proxy",
            f"RTC wake (kernel wake marker) -> first flip-ring latch; display on {r1(e.get('display_on_ms'))} ms, backlight "
            f"(WindowServer on) {r1(e.get('backlight_on_ms'))} ms; lock screen after wake {e.get('locked_after_wake')}",
            None if v is not None else "no wake marker or ring")
    # ---- aerial
    for sid in ("S8a", "S8b", "S2"):
        r = R.get(sid)
        if not r:
            continue
        lg = r["log"]
        if sid != "S2":
            row(rows, sid, "aerial hardware-decode rows", lg["aerial_hw_rows"], 1, ">=", "direct", "row66 sync-completion hardware-decode 1",
                None if lg["lines"] else "empty log window")
            row(rows, sid, "aerial refusals", lg["vt_refused"] + lg["vt_start_refuse"], 0, "==", "direct", "dfrm/load/cycle refused + decision refuse")
        sw = r["video"]["cpu_copy_frames"] + lg["aerial_sw_rows"]
        row(rows, sid, "aerial software fallbacks", sw, 0, "==", "direct",
            f"cpu_copy_frames {r['video']['cpu_copy_frames']} hw frames {r['video']['hw_decode_frames']}; VT software sessions {lg['vt_software_sessions']}")
    r = R.get("S2")
    if r:
        ph = r["phases"].get("aerial-idle", {})
        row(rows, "S2", "aerial idle latches/s, cadence drops (%)", f"{r1(ph.get('rate_hz'))}, {r1(ph.get('cadence_drop_pct'))}", "",
            "", "proxy", "ring cadence vs its median interval")
    # ---- stability (S10)
    r = R.get("S10")
    if r:
        ws = r["cpu"]["WindowServer"]
        row(rows, "S10", "WindowServer restarts", max(0, len(ws["pids"]) - 1) + r["log"]["ws_starts"], 0, "==", "direct", f"pids {ws['pids']}")
        row(rows, "S10", "GPU recoveries", r["gpu_recoveries"], 0, "==", "direct", "machdep.piano_gpu_recovery recoveries delta",
            None if r["gpu_recoveries"] is not None else "recovery sysctl absent")
        crashes, hangs, diags = split_reports(r["crashes"])
        row(rows, "S10", "crash reports", len(crashes) + len(hangs), 0, "==", "direct",
            "; ".join(c.rsplit("/", 1)[-1] for c in crashes + hangs)[:200] + (f" (+{len(diags)} .diag)" if diags else ""))
        row(rows, "S10", "WindowServer CPU mean (%)", r1(ws["pct"]), 30.0, "<", "direct", "ps cumulative CPU time")
    # ---- apps
    for sid in sorted(k for k in R if k.startswith("A")):
        r = R[sid]
        for name, fs in sorted(r["phases"].items()):
            if name.startswith("null"):
                continue
            if name.startswith(("video", "preview")):
                row(rows, sid, f"{name} dropped frames (%)", r1(fs.get("missed_pct")), 1.0, "<", "proxy",
                    f"gaps on the content's frame grid ({r1(r.get('period_ms'))} ms); {r1(fs['rate_hz'])} latches/s; "
                    f"vs own median {r1(fs.get('cadence_drop_pct'))}%", video_void(fs, r.get("period_ms")))
            elif fs["active_intervals"] >= 10:
                row(rows, sid, f"{name} frame p95 (ms)", r1(P.percentile(fs.get("intervals", []), 95)), 20.0, "<=", "direct",
                    f"{fs['latches']} latches, missed {r1(fs['missed_pct'])}%")
        crashes, hangs, diags = split_reports(r["crashes"])
        row(rows, sid, "crashes + hangs", len(crashes) + len(hangs) + r['log']['not_responding'], 0, "==", "direct", "; ".join(c.rsplit("/", 1)[-1] for c in crashes + hangs)[:200] +
            (f" (+{len(diags)} diagnostic .diag reports, not crashes)" if diags else ""))
        if r["cpu"]:
            app = {k: r1(v["pct"]) for k, v in r["cpu"].items() if v["pct"] is not None}
            row(rows, sid, "CPU % (mean over window)", ", ".join(f"{k} {v}" for k, v in app.items()), "", "", "direct", "")
        if r["audio_counters"]:
            row(rows, sid, "audio counter changes", str(r["audio_counters"])[:200], "", "", "direct", "")
        if r["extra"].get("missing"):
            row(rows, sid, "apps not on the image", ", ".join(r["extra"]["missing"]), "", "", "n/a", "")
    # ---- all scenarios: crashes, lit display
    for sid in sorted(R):
        r = R[sid]
        if not r["display_ok"] and sid != "S9":
            row(rows, sid, "display lit through the window", f"{r['display_samples']}", "", "", "direct",
                "every number of this scenario is VOID for frame metrics", "display off")
        if r.get("error"):
            row(rows, sid, "scenario error", r["error"][:160], "", "", "n/a", "")
    for x in rows:
        if x["verdict"] == "n/a" and x["target"].strip() in ("", " "):
            x["verdict"] = "info"
    return rows


MIN_DRAG_EVENTS_PER_S = 60.0   # the drag loop sends one report per ~12 ms (88/s); under 60/s the input, not the desktop, sets the rate


def input_starved(r):
    """VOID reason when a drag scenario's injected events ran under MIN_DRAG_EVENTS_PER_S (each report waits for the pad's ack), else
    None. Old metrics without the input record are not judged."""
    d = ((r or {}).get("input") or {}).get("drag") or {}
    if d.get("per_s") is not None and d["per_s"] < MIN_DRAG_EVENTS_PER_S:
        return f"input-starved: {d['per_s']} drag events/s (ack step p50 {d.get('step_p50_ms')} ms)"
    return None


def host_timer_info(results, whole=None):
    """Host timer-slack probe recorded at run start (meta['host_timer'] -> metrics['host_timer']), else None."""
    if (whole or {}).get("host_timer"):
        return whole["host_timer"]
    for sid in sorted(results):
        r = results[sid] or {}
        ht = r.get("host_timer") or (r.get("extra") or {}).get("host_timer")
        if ht:
            return ht
    return None


def busy_drag(rows, R):
    """S3B (drag over a busy GPU window): its own rows, never pooled into S3-S5, so the desktop score stays comparable. The load
    (uigpuload) is the known-positive: without its summary or with no frames the rows are VOID, not a drag without load."""
    r = R.get("S3B")
    if not r:
        return
    load = (r.get("extra") or {}).get("load") or {}
    done = P.gpuload_summary(load) or {}
    void = None
    if not done.get("frames"):
        void = f"no GPU load (uigpuload {load.get('result', 'absent')})"
    elif not r["display_ok"]:
        void = "display not lit"
    iv, missed, shown, _ = pooled_intervals(R, [("S3B", ["drag"])])
    if not iv and not void:
        void = "no latches in the drag"
    if not void:
        void = input_starved(r)
    for p, tgt in ((50, 16.7), (95, 20.0), (99, 33.0)):
        row(rows, "S3B", f"presented frame p{p} (ms), drag over GPU load", r1(P.percentile(iv, p)), tgt, "<=", "direct",
            "flip ring latches (the load also composites every frame)", void)
    row(rows, "S3B", "missed frames (%), drag over GPU load", r1(100.0 * missed / shown) if shown else None, 2.0, "<", "proxy",
        "60 Hz grid gaps inside active segments", void)
    alone = r["phases"].get("null-load-only") or {}
    row(rows, "S3B", "load fps / GPU ms p50 / p95 / iters / latches/s load only",
        f"{r1(done.get('fps'))} / {r1(done.get('gpu_ms_p50'))} / {r1(done.get('gpu_ms_p95'))} / {done.get('iters', '-')} / "
        f"{r1(alone.get('rate_hz'))}", "", "", "direct",
        f"uigpuload {done.get('source', 'summary')}; pass --gpuload-iters to repeat the same work", void)
    s3 = R.get("S3")
    if s3 and not void:
        iv3, _, _, _ = pooled_intervals(R, [("S3", ["drag"])])
        if iv3:
            row(rows, "S3B", "drag p95 over load minus S3 p95 (ms)", r1(P.percentile(iv, 95) - P.percentile(iv3, 95)), "", "", "direct",
                "the cost of the busy window (REVIEW #7)")


def video_void(fs, period_ms):
    """A playback window whose latch rate is under half the content rate did not play (autoplay refused, page not loaded)."""
    if fs["latches"] < 10:
        return "fewer than 10 latches"
    if period_ms and fs["rate_hz"] < 0.5 * 1000.0 / period_ms:
        return f"not playing: {fs['rate_hz']:.1f} latches/s"
    return None


def split_reports(paths):
    """Crash (.ips/.crash), hang (.hang/.spin) and diagnostic (.diag, autobugcapture performance) reports."""
    hangs = [c for c in paths if c.endswith((".hang", ".spin"))]
    diags = [c for c in paths if c.endswith(".diag")]
    crashes = [c for c in paths if c not in hangs and c not in diags]
    return crashes, hangs, diags




def r1(v):
    return None if v is None else round(float(v), 1)


def markdown(rows, header=""):
    out = [header, "", "| scenario | metric | value | target | verdict | kind | note |", "|---|---|---|---|---|---|---|"]
    for x in rows:
        val = "-" if x["value"] is None else x["value"]
        out.append(f"| {x['scenario']} | {x['metric']} | {val} | {x['target']} | {x['verdict']} | {x['kind']} | {x['note']} |")
    out += ["", "Follow-up counters for the proxy rows:"] + [f"- {k}: {v}" for k, v in FOLLOW_UPS.items()]
    return "\n".join(out) + "\n"
