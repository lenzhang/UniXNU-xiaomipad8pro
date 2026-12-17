#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""video-tour-review.py OUT: VIDEO-REVIEW.md of a video-tour.sh run (owner 2026-12-16).

FRAMERATE per tour step from the flip ring (ui-score VT metrics, active intervals <= 250 ms): window fps (presented new frames per
second of the step), active fps (1000 / mean active interval), 1 % low (1000 / p99), max frame time, frames over 8.3/16.7/33.3 ms,
and the panel rate (ring hz; display lit through the window). Video: camera fps actually delivered, per-step visible-hitch check
(camera frames whose luma difference to the previous frame stays at the idle noise floor while the step animates; the longest run
in ms), 1 frame/s plus a frame at each step's middle and end into OUT/frames/. framerate.json carries the rows for BEST-SCORES.
"""
import json
import re
import statistics
import subprocess
import sys
from pathlib import Path

MOTION = ["finder-scroll", "finder-select", "window-drag", "notification-center", "mission-control", "osk-type", "osk-drag",
          "safari-launch", "lock-login"]
ORDER = ["idle-clock"] + MOTION
LIMITS = (8.333, 16.667, 33.333)
TOL_MS = 2.0   # an interval counts as "over X ms" when it exceeds X + 2 ms (latch-time jitter of a single refresh)


def ff(args):
    return subprocess.run(["ffmpeg", "-hide_banner", "-nostdin"] + args, capture_output=True, text=True).stderr


def ydif(mp4, a, b):
    """(pts, YDIF) of the camera frames in [a, b) video seconds."""
    err = ff(["-ss", f"{max(0, a):.3f}", "-to", f"{b:.3f}", "-i", str(mp4), "-vf",
              "scale=480:-2,signalstats,metadata=print:key=lavfi.signalstats.YDIF", "-f", "null", "-"])
    out, t = [], None
    for line in err.splitlines():
        m = re.search(r"pts_time:([0-9.]+)", line)
        if m:
            t = float(m.group(1))
        m = re.search(r"YDIF=([0-9.]+)", line)
        if m and t is not None:
            out.append((t + max(0, a), float(m.group(1))))
    return out


def main(out):
    out = Path(out)
    vt = out / "ui" / "VT"
    met = json.loads((vt / "metrics.json").read_text())
    meta = json.loads((vt / "meta.json").read_text())
    wall = meta.get("extra", {}).get("wall", {})
    hz = met.get("ring_hz")
    rows = []
    for name in ORDER:
        fs = met.get("phases", {}).get(name)
        if not fs or name not in wall:
            rows.append({"step": name, "valid": False})
            continue
        iv = fs.get("intervals") or []
        dur = wall[name][1] - wall[name][0]
        r = {"step": name, "valid": True, "seconds": round(dur, 2), "latches": fs["latches"],
             "window_fps": round(fs["latches"] / dur, 1) if dur > 0 else None,
             "active_fps": round(1000.0 / statistics.mean(iv), 1) if iv else None,
             "low1_fps": round(1000.0 / fs["p99_ms"], 1) if fs.get("p99_ms") else None,
             "max_ms": round(fs["max_ms"], 1) if fs.get("max_ms") is not None else None,
             "over_8_3": sum(1 for d in iv if d > LIMITS[0] + TOL_MS), "over_16_7": sum(1 for d in iv if d > LIMITS[1] + TOL_MS),
             "over_33_3": sum(1 for d in iv if d > LIMITS[2] + TOL_MS), "missed_pct": fs.get("missed_pct"), "segments": fs.get("segments")}
        rows.append(r)
    # composed frames per step: the idle_state frames= counter sampled each second by ui-collect's sampler (S wall-us lines)
    smp, cur = [], None
    for line in (vt / "samples.txt").read_text().splitlines() if (vt / "samples.txt").exists() else []:
        f = line.split()
        if line.startswith("S ") and len(f) >= 3:
            cur = int(f[2]) / 1e6
        elif line.startswith("I ") and cur is not None:
            mf = re.search(r"(?:^| )frames=(\d+)", line[2:])
            mh = re.search(r" hz=(\d+)", line)
            md = re.search(r" display=(\w+)", line)
            ms = re.search(r"(?:^| )state=(\w+)", line[2:])
            if mf:
                smp.append((cur, int(mf.group(1)), int(mh.group(1)) if mh else None,
                            md.group(1) if md else "?", ms.group(1) if ms else "?"))

    def at(t):
        for (t0, f0, *_), (t1, f1, *_) in zip(smp, smp[1:]):
            if t0 <= t <= t1:
                return f0 + (f1 - f0) * (t - t0) / (t1 - t0) if t1 > t0 else f0
        return None
    for r in rows:
        if not r.get("valid") and r["step"] not in wall:
            continue
        a, b = wall[r["step"]]
        fa, fb = at(a), at(b)
        hzs = sorted({h for t, _, h, *_ in smp if a - 1 <= t <= b + 1 and h})
        # 12-16 (coordinator): every FRAMERATE row states the display/DPU state seen in the step, so a low fps cannot be the
        # dim/idle state: display=on count over the samples in the step, plus the idle_state states seen
        inside = [(d, st) for t, _, _, d, st in smp if a - 1 <= t <= b + 1]
        r["display_on"] = f"{sum(1 for d, _ in inside if d == 'on')}/{len(inside)}"
        r["dpu_state"] = "/".join(sorted({st for _, st in inside})) or None
        r["composed_fps"] = round((fb - fa) / (b - a), 1) if fa is not None and fb is not None and b > a else None
        r["refresh_hz"] = "/".join(str(h) for h in hzs) or None
    # injected input per step (host HID events in meta.events, host us) and the run's host timer probe: a step whose
    # continuous injection (scroll/drag) ran with gaps far above its design pace is input-starved -> its row is VOID
    ev = meta.get("events") or []
    ht = meta.get("host_timer") or {}
    DESIGN_GAP_MS = {"finder-scroll": 24.0, "window-drag": 8.0, "osk-drag": 8.0}
    for r in rows:
        ph = (meta.get("phases") or {}).get(r["step"])
        if not ph:
            continue
        ts = [t for t, _ in ev if ph[0] <= t <= ph[1]]
        gaps = sorted((y - x) / 1000.0 for x, y in zip(ts, ts[1:]))
        r["inj_hz"] = round(len(ts) / ((ph[1] - ph[0]) / 1e6), 1) if ph[1] > ph[0] else None
        r["inj_gap_p90_ms"] = round(gaps[int(len(gaps) * 0.9)], 1) if gaps else None
        want = DESIGN_GAP_MS.get(r["step"])
        if want and r["inj_gap_p90_ms"] and r["inj_gap_p90_ms"] > 2 * want:
            r["starved"] = True
    if ht.get("p50_ms") and ht["p50_ms"] > 20:   # sleep(8 ms) returning after > 20 ms: the host could not pace input
        for r in rows:
            if r.get("inj_hz"):
                r["starved"] = True
    for r in rows:
        if r.get("starved"):
            r["valid"] = False
    # video
    mp4 = out / "tour.mp4"
    vid = {"present": mp4.exists() and mp4.stat().st_size > 0}
    hitches = {}
    if vid["present"]:
        m = re.search(r"start: ([0-9.]+)", (out / "ffmpeg.log").read_text()) if (out / "ffmpeg.log").exists() else None
        v0 = float(m.group(1)) if m else None
        info = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v", "-count_frames", "-show_entries",
                               "stream=nb_read_frames,duration", "-of", "json", str(mp4)], capture_output=True, text=True).stdout
        st = (json.loads(info).get("streams") or [{}])[0]
        n, d = int(st.get("nb_read_frames", 0)), float(st.get("duration", 0) or 0)
        vid.update(start_wall=v0, frames=n, seconds=round(d, 2), camera_fps=round(n / d, 1) if d else None)
        frames = out / "frames"
        frames.mkdir(exist_ok=True)
        ff(["-i", str(mp4), "-vf", "fps=1,scale=1280:-2", "-q:v", "4", "-y", str(frames / "t%03d.jpg")])
        if v0:
            noise = [y for _, y in ydif(mp4, wall["idle-clock"][0] - v0, wall["idle-clock"][1] - v0)] if "idle-clock" in wall else []
            floor = statistics.median(noise) if noise else 0.5
            vid["noise_floor_ydif"] = round(floor, 3)
            for name in ORDER:
                if name not in wall:
                    continue
                a, b = wall[name][0] - v0, wall[name][1] - v0
                for tag, t in (("20", a + 0.2 * (b - a)), ("40", a + 0.4 * (b - a)), ("mid", (a + b) / 2),
                               ("60", a + 0.6 * (b - a)), ("80", a + 0.8 * (b - a)), ("end", b - 0.2)):
                    ff(["-ss", f"{max(0, t):.3f}", "-i", str(mp4), "-frames:v", "1", "-q:v", "3", "-y",
                        str(frames / f"step-{ORDER.index(name)}-{name}-{tag}.jpg")])
                if name == "idle-clock":
                    continue
                ys = ydif(mp4, a, b)
                still = [y <= max(1.5 * floor, floor + 0.2) for _, y in ys]
                run = best = 0
                best_t = None
                for (t, _), s in zip(ys, still):
                    run = run + 1 if s else 0
                    if run > best:
                        best, best_t = run, t
                step_ms = 1000.0 * (b - a) / max(1, len(ys))
                hitches[name] = {"camera_frames": len(ys), "still_frames": sum(still), "longest_still_ms": round(best * step_ms),
                                 "longest_still_at_video_s": round(best_t, 2) if best_t is not None else None}
    edge = None
    if vid["present"]:
        es = []
        for t in (5, 20, 40):
            e = ff(["-ss", str(t), "-i", str(mp4), "-frames:v", "1", "-vf",
                    "format=gray,edgedetect=low=0.02:high=0.08,signalstats,metadata=print", "-f", "null", "-"])
            m = re.findall(r"YAVG=([0-9.]+)", e)
            if m:
                es.append(float(m[-1]))
        edge = statistics.median(es) if es else None
    cam_ok = vid["present"] and edge is not None and edge >= 0.5
    res = {"panel_hz": hz, "display_ok": met.get("display_ok"), "rows": rows, "video": vid, "edge_median": edge,
           "camera_row": "PASS" if cam_ok else "FAIL", "hitches": hitches, "notes": met.get("notes"), "error": met.get("error"),
           "extra": {k: meta.get("extra", {}).get(k) for k in ("grabbed", "osk_before", "locked_seen", "relogin", "caps_after_drag", "caps_after_osk")}}
    (out / "framerate.json").write_text(json.dumps(res, indent=1))
    L = [f"# Video review: {out.name}", "",
         f"Host timer at run start: sleep(8 ms) p50 {ht.get('p50_ms')} / p90 {ht.get('p90_ms')} ms (VOID above 20 ms p50). "
         f"Panel rate (flip ring header): {hz} Hz; display lit through the tour: {met.get('display_ok')}. Tour notes: {met.get('notes')}; "
         f"error: {met.get('error')}; extra: {res['extra']}", "",
         f"Video: `{mp4}`: {vid.get('seconds')} s, {vid.get('frames')} camera frames = {vid.get('camera_fps')} fps delivered "
         f"(requested 1920x1080@60); edge density {edge} -> camera row **{res['camera_row']}**. The camera cannot resolve 120 Hz: "
         "stutter numbers come from the flip ring; the video shows what a user sees.", "",
         "## FRAMERATE (presented frames, flip ring)", "",
         "| step | s | display=on | DPU state | input Hz | input gap p90 ms | composed fps | refresh Hz | new-surface latches | latch fps | active fps | 1 % low fps | max ms | >8.3 ms | >16.7 ms | >33.3 ms | missed % |",
         "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for r in rows:
        if not r["valid"]:
            L.append(f"| {r['step']} | - | {r.get('display_on')} | {r.get('dpu_state')} | {r.get('inj_hz')} | {r.get('inj_gap_p90_ms')} | {r.get('composed_fps')} | {r.get('refresh_hz')} | VOID{' (input starved)' if r.get('starved') else ''} | | | | | | | | |")
            continue
        mp = "-" if r["missed_pct"] is None else f"{r['missed_pct']:.1f}"
        L.append(f"| {r['step']} | {r['seconds']} | {r.get('display_on')} | {r.get('dpu_state')} | {r.get('inj_hz')} | {r.get('inj_gap_p90_ms')} | {r.get('composed_fps')} | {r.get('refresh_hz')} | {r['latches']} | {r['window_fps']} | {r['active_fps']} | {r['low1_fps']} | "
                 f"{r['max_ms']} | {r['over_8_3']} | {r['over_16_7']} | {r['over_33_3']} | {mp} |")
    L += ["", "composed fps = the DPU's composed-frame counter (piano_dpu_idle_state frames=, sampled each second) over the step: "
          "what the panel was given. refresh Hz = the idle_state rate seen in the step. The latch columns come from the flip ring "
          "(latches of a NEW surface only; it undercounts when frames reuse a surface).", "", "latch fps = new-surface latches / step length (idle steps present only on change); active fps and the percentiles use the "
          "intervals <= 250 ms (content animating). missed % = refreshes that showed the previous frame inside active segments "
          "(at the 60 Hz target period). >X ms = interval longer than X + 2 ms.", "", "## Visible hitches (video)", "",
          f"Idle noise floor (YDIF median): {vid.get('noise_floor_ydif')}. A still camera frame inside an animating step = no visible "
          "change since the previous camera frame.", "", "| step | camera frames | still frames | longest still run ms | at video s |",
          "|---|---|---|---|---|"]
    for name, h in hitches.items():
        L.append(f"| {name} | {h['camera_frames']} | {h['still_frames']} | {h['longest_still_ms']} | {h['longest_still_at_video_s']} |")
    L += ["", "## Step timestamps (wall clock; video second = wall - video start)", ""]
    v0 = vid.get("start_wall")
    for name in ORDER:
        if name in wall:
            a, b = wall[name]
            L.append(f"- {name}: {a:.3f} .. {b:.3f}" + (f" (video {a - v0:.2f} .. {b - v0:.2f} s)" if v0 else ""))
    L += ["", "Frames: `frames/t*.jpg` (1/s), `frames/step-N-<step>-20|40|mid|60|80|end.jpg`.", "",
          "## Vision check (known defect list: rounded corners, sidebar/toolbar, partial redraw, OSK fills, shadows)", "",
          "(filled by the reviewer from the step frames)", ""]
    (out / "VIDEO-REVIEW.md").write_text("\n".join(L))
    worst = max((r["max_ms"] or 0) for r in rows if r["valid"]) if any(r["valid"] for r in rows) else None
    print(f"camera={res['camera_row']} camera_fps={vid.get('camera_fps')} panel_hz={hz} worst_max_ms={worst} "
          f"review={out / 'VIDEO-REVIEW.md'}")


if __name__ == "__main__":
    main(sys.argv[1])
