# SPDX-License-Identifier: MIT
"""Scenario runner of the desktop UI usability scorecard: one measurement window per scenario (sampler, flip ring,
counters before/after, log window, crash reports), the scenarios S1-S10 and the common apps A1-A11."""
import base64
import contextlib
import json
import os
import shlex
import time
from pathlib import Path

from . import content
from . import pace
from . import parsers as P
from .pad import PAD_DIR, now_us

MEDIA = f"{PAD_DIR}/media"
AERIAL_DIR = "Library/Application Support/com.apple.wallpaper/aerials/videos"   # under the console user's home
STORE = "Library/Application Support/com.apple.wallpaper/Store/Index.plist"
P60 = 1000.0 / 60
# window owners are localized (zh: Finder = 访达): uiprobe matches windows by the bundle's running pids instead
BUNDLES = {"Finder": "com.apple.finder", "Safari": "com.apple.Safari", "System Settings": "com.apple.systempreferences",
           "Terminal": "com.apple.Terminal", "TextEdit": "com.apple.TextEdit", "Notes": "com.apple.Notes",
           "Preview": "com.apple.Preview", "Photos": "com.apple.Photos", "Music": "com.apple.Music",
           "QuickTime Player": "com.apple.QuickTimePlayerX", "Maps": "com.apple.Maps", "Calendar": "com.apple.iCal",
           "Reminders": "com.apple.reminders", "Mail": "com.apple.mail", "App Store": "com.apple.AppStore",
           "Photo Booth": "com.apple.PhotoBooth", "FaceTime": "com.apple.FaceTime"}


class Measurement:
    def __init__(self, run, sid, procs, period_ms):
        self.run, self.sid, self.procs, self.period_ms = run, sid, procs, period_ms
        self.events = []          # (host_us, kind)
        self.phases = {}          # name -> [host start, host end]
        self.launches = []
        self.rings = []
        self.notes = []
        self.extra = {}

    def event(self, host_us, kind):
        self.events.append((host_us, kind))

    def phase_start(self, name):
        self.phases[name] = [now_us(), None]

    def phase_end(self, name):
        self.phases[name][1] = now_us()

    @contextlib.contextmanager
    def phase(self, name):
        self.phase_start(name)
        try:
            yield
        finally:
            self.phase_end(name)

    def checkpoint_ring(self):
        self.rings.append(self.run.read_ring())

    def note(self, text):
        self.notes.append(text)
        self.run.log(f"  {self.sid}: {text}")


class Run:
    def __init__(self, pad, hid, clock, out, log=print, user="leo"):
        self.pad, self.hid, self.clock, self.out, self.log, self.user = pad, hid, clock, Path(out), log, user
        self.results = {}
        self.home = f"/Users/{user}"
        self.screen = None
        self.cleanup = []          # (description, pad shell command as user, root?)
        self.apps_present = []
        self.added_aerials = []
        self.store_orig = None
        self.bundle_ids = dict(BUNDLES)
        self.secret_path = None
        self.host_timer = None

    def key(self, owner):
        return self.bundle_ids.get(owner, owner)

    # ---------------------------------------------------------------------------------------------- pad reads
    def snap(self):
        r = self.pad.root(f"{PAD_DIR}/ui-collect.sh snap", timeout=120)
        return r.stdout

    def read_ring(self):
        r = self.pad.run(f"{PAD_DIR}/ui-collect.sh ring", timeout=120)
        try:
            return P.parse_ring(r.stdout)
        except (P.RingError, ValueError) as e:
            self.log(f"  ring read failed: {e}")
            return None

    def crashes(self):
        return self.pad.root(f"{PAD_DIR}/ui-collect.sh crashes").stdout

    def probe(self, args, timeout=60):
        return self.pad.asuser(f"{PAD_DIR}/uiprobe {args}", timeout=timeout).stdout

    def mouse(self):
        try:
            x, y = self.probe("mouse").split()[:2]
            return float(x), float(y)
        except ValueError:
            return None

    def idle_state(self):
        return self.pad.run("/usr/sbin/sysctl -n machdep.piano_dpu_idle_state").stdout

    def ensure_lit(self, tries=6):
        for i in range(tries):
            if P.display_on(self.idle_state()):
                return True
            self.hid.key("shift", kind="wake")
            time.sleep(1.5)
        return P.display_on(self.idle_state())

    def wallpaper_providers(self):
        from . import content
        import base64
        raw = self.pad.run(f"/bin/cat '{self.home}/{STORE}' | /usr/bin/base64").stdout
        try:
            return sorted(set(content.wallpaper_providers(base64.b64decode("".join(raw.split())))))
        except Exception as e:
            return [f"unreadable: {e}"]

    def locked(self):
        """True when the GUI session shows the lock screen (None when it cannot be read)."""
        out = self.probe("session")
        if "locked=1" in out:
            return True
        if "locked=0" in out:
            return False
        return None

    def caps_lock_on(self):
        """True/False from the HID system's modifier state (CGEventSourceFlagsState, AlphaShift 0x10000); None if unreadable."""
        out = self.pad.run("/usr/bin/osascript -l JavaScript -e 'ObjC.import(\"CoreGraphics\"); $.CGEventSourceFlagsState(1)'",
                           timeout=30).stdout.strip()
        try:
            return bool(int(out) & 0x10000)
        except ValueError:
            return None

    def caps_off(self):
        """Caps Lock off before any typing (12-16: a Caps Lock left on made every HID unlock of the secret fail)."""
        if self.caps_lock_on():
            self.hid.key("capslock")
            time.sleep(0.5)
            self.log(f"  Caps Lock was on: toggled off (now on={self.caps_lock_on()})")

    def unlock(self, secret_path):
        """HID: wake, type the login secret into the lock screen's focused field, Return; True once unlocked."""
        from pathlib import Path
        for attempt in range(2):
            self.ensure_lit()
            self.hid.key("shift")
            time.sleep(1.0)
            self.caps_off()
            self.hid.type_secret(Path(secret_path).read_text().splitlines()[0])
            self.hid.key("return")
            for _ in range(20):
                time.sleep(1)
                if self.locked() is False:
                    self.log("  unlocked the lock screen (HID)")
                    time.sleep(3)
                    return True
        return False

    def reopen_hid(self, wait_s=120):
        """The HID port after a sleep (the gadget re-enumerates): wait for the node, open it again."""
        from .pad import Hid
        dev = self.hid.device
        try:
            self.hid.port.close()
        except Exception:
            pass
        for _ in range(wait_s):
            if os.path.exists(dev):
                try:
                    self.hid = Hid(dev)
                    return True
                except Exception:
                    pass
            time.sleep(1)
        return False

    def console_user(self):
        return self.pad.run("/usr/bin/stat -f %Su /dev/console").stdout.strip()

    # ---------------------------------------------------------------------------------------------- pointer
    def mouse_to(self, x, y, tol=8):
        """Closed loop on the pointer (relative HID moves, the pad's acceleration unknown): read, move, read."""
        gain = 1.0
        pos = self.mouse()
        if pos is None:
            return False
        for _ in range(10):
            dx, dy = x - pos[0], y - pos[1]
            if abs(dx) <= tol and abs(dy) <= tol:
                return True
            ux, uy = int(dx / gain), int(dy / gain)
            steps = max(1, int(max(abs(ux), abs(uy)) / 10))
            self.hid.move(ux, uy, steps=steps)
            time.sleep(0.15)
            new = self.mouse()
            if new is None:
                return False
            moved = abs(new[0] - pos[0]) + abs(new[1] - pos[1])
            asked = abs(ux) + abs(uy)
            if moved > 4 and asked > 4:
                gain = max(0.2, min(5.0, moved / asked))
            pos = new
        return abs(x - pos[0]) <= tol * 3 and abs(y - pos[1]) <= tol * 3

    def windows(self, owner):
        out = []
        for line in self.probe(f"wins {shlex.quote(self.key(owner))}").splitlines():
            f = line.split()
            if len(f) == 6 and f[5] == "0":
                out.append(tuple(int(float(v)) for v in f[:5]))
        out.sort(key=lambda w: -w[3] * w[4])
        return out   # (pid, x, y, w, h), largest first

    # ---------------------------------------------------------------------------------------------- apps
    def quit_app(self, name, wait_s=8):
        q = shlex.quote(name)
        self.pad.run(f"/usr/bin/pkill -x {q}")
        for _ in range(int(wait_s * 4)):
            if self.pad.run(f"/usr/bin/pgrep -x {q}").returncode != 0:
                return True
            time.sleep(0.25)
        self.pad.run(f"/usr/bin/pkill -9 -x {q}")
        time.sleep(0.5)
        return self.pad.run(f"/usr/bin/pgrep -x {q}").returncode != 0

    def launch(self, m, owner, open_args, label, timeout_ms=20000):
        args = " ".join(shlex.quote(a) for a in open_args)
        t0 = now_us()
        out = self.probe(f"launch {shlex.quote(self.key(owner))} {timeout_ms} -- {args}", timeout=timeout_ms / 1000 + 30)
        rec = P.parse_launch(out) or {"owner": owner, "result": "unparsed", "raw": out.strip()[:200]}
        rec.update(label=label, host_us=t0, owner=owner)
        m.launches.append(rec)
        self.log(f"  {m.sid}: launch {owner} {label}: window {rec.get('window_ms')} ms ({rec.get('result')})")
        return rec

    def cold_warm(self, m, owner, open_args, use=None, quit_after=True):
        """Cold (quit + purge) launch, optional use, quit, warm launch."""
        self.quit_app(owner)
        self.pad.root("/usr/sbin/purge", timeout=120)
        time.sleep(1.0)
        cold = self.launch(m, owner, open_args, "cold")
        if use and cold.get("result") == "ok":
            time.sleep(1.5)
            use(m)
        self.quit_app(owner)
        time.sleep(1.0)
        warm = self.launch(m, owner, open_args, "warm")
        if quit_after:
            time.sleep(1.0)
            self.quit_app(owner)
        return cold, warm

    # ---------------------------------------------------------------------------------------------- the window
    @contextlib.contextmanager
    def measure(self, sid, procs=(), period_ms=P60, title=""):
        d = self.out / sid
        d.mkdir(parents=True, exist_ok=True)
        if self.host_timer is None:
            self.host_timer = pace.probe_timer_slack()
            self.log(f"host timer: sleep({self.host_timer['gap_ms']} ms) p50 {self.host_timer['p50_ms']} ms "
                     f"p90 {self.host_timer['p90_ms']} ms max {self.host_timer['max_ms']} ms")
        self.log(f"{sid} {title}")
        m = Measurement(self, sid, list(procs), period_ms)
        lit0 = self.ensure_lit()
        if self.locked() and self.secret_path:
            self.unlock(self.secret_path)
        locked0 = self.locked()
        before = self.snap()
        crash0 = self.crashes()
        self.clock.sync()
        pdir = f"{PAD_DIR}/run/{sid}"
        names = " ".join(shlex.quote(p) for p in procs)
        self.pad.root(f"/bin/mkdir -p {pdir}; /usr/bin/nohup {PAD_DIR}/ui-collect.sh sampler {pdir} {names} "
                      f"</dev/null >/dev/null 2>&1 &")
        for _ in range(40):
            if self.pad.root(f"/usr/bin/grep -q '^S ' {pdir}/samples.txt").returncode == 0:
                break
            time.sleep(0.25)
        t_start = now_us()
        err = None
        try:
            yield m
        except Exception as e:   # a scenario failure is recorded, the window still closes and is saved
            err = f"{type(e).__name__}: {e}"
            self.log(f"  {sid}: scenario error {err}")
            try:
                self.hid.release()
            except Exception:
                pass
        t_end = now_us()
        self.pad.root(f"/usr/bin/touch {pdir}/stop")
        for _ in range(40):
            if self.pad.root(f"/usr/bin/grep -q '^END' {pdir}/samples.txt").returncode == 0:
                break
            time.sleep(0.25)
        samples_text = self.pad.root(f"/bin/cat {pdir}/samples.txt").stdout
        m.checkpoint_ring()
        after = self.snap()
        crash1 = self.crashes()
        sb, sa = P.sections(before), P.sections(after)
        log_text = self.pad.root(f"{PAD_DIR}/ui-collect.sh log {shlex.quote(sb.get('date', ''))} "
                                 f"{shlex.quote(sa.get('date', ''))}", timeout=300).stdout
        (d / "before.txt").write_text(before)
        (d / "after.txt").write_text(after)
        (d / "samples.txt").write_text(samples_text)
        (d / "log.txt").write_text(log_text)
        (d / "crashes-before.txt").write_text(crash0)
        (d / "crashes-after.txt").write_text(crash1)
        rings = [r for r in m.rings if r]
        if rings:
            entries, lost = P.merge_rings(rings)
            (d / "ring-latches.json").write_text(json.dumps({"lines": rings[-1]["lines"], "hz": rings[-1]["hz"], "lost": lost,
                                                             "entries": entries}))
        meta = {"sid": sid, "title": title, "t_start_host_us": t_start, "t_end_host_us": t_end, "clock_offset": self.clock.offset,
                "clock_half_rtt_us": self.clock.half_rtt, "events": m.events, "phases": m.phases, "launches": m.launches,
                "notes": m.notes, "extra": m.extra, "error": err, "lit_at_start": lit0, "locked_at_start": locked0,
                "locked_at_end": self.locked(), "procs": m.procs,
                "period_ms": m.period_ms, "host_timer": self.host_timer}
        (d / "meta.json").write_text(json.dumps(meta, indent=1))
        self.results[sid] = compute(meta, before, after, samples_text, rings, log_text, crash0, crash1)
        (d / "metrics.json").write_text(json.dumps(self.results[sid], indent=1))
        self.log(f"  {sid}: {summary_line(self.results[sid])}")


# -------------------------------------------------------------------------------------------------- metrics

def input_rates(events, kinds=("drag", "scroll", "move")):
    """{kind: {"n", "per_s", "step_p50_ms"}} for the injected HID events of each kind (host clock, us)."""
    out = {}
    for kind in kinds:
        ts = sorted(t for t, k in events if k == kind)
        if len(ts) < 3:
            continue
        steps = sorted((b - a) / 1000.0 for a, b in zip(ts, ts[1:]))
        out[kind] = {"n": len(ts), "per_s": round(len(ts) / ((ts[-1] - ts[0]) / 1e6), 1) if ts[-1] > ts[0] else None,
                     "step_p50_ms": round(steps[len(steps) // 2], 1)}
    return out

def compute(meta, before, after, samples_text, rings, log_text, crash0, crash1):
    sb, sa = P.sections(before), P.sections(after)
    samples = P.parse_samples(samples_text)
    off = meta["clock_offset"] or 0
    start, end = meta["t_start_host_us"] + off, meta["t_end_host_us"] + off
    rings = [r for r in rings if r]
    lat = []
    lost = 0
    ring_moved = None
    if rings:
        entries, lost = P.merge_rings(rings)
        lat = P.latch_times_us(entries, rings[-1]["lines"], rings[-1]["hz"])
        ring_moved = any(start <= t < end for t in lat)
    res = {"sid": meta["sid"], "title": meta["title"], "period_ms": meta["period_ms"], "error": meta["error"], "notes": meta["notes"],
           "clock_half_rtt_ms": (meta["clock_half_rtt_us"] or 0) / 1000.0, "ring_present": bool(rings), "ring_lost": lost,
           "ring_hz": rings[-1]["hz"] if rings else None}
    res["frames"] = P.frame_stats(lat, start, end, meta["period_ms"])
    res["phases"] = {}
    for name, (a, b) in meta["phases"].items():
        if a is None or b is None:
            continue
        fs = P.frame_stats(lat, a + off, b + off, meta["period_ms"], keep_intervals=True)
        fs["cadence_drop_pct"] = cadence_drop_pct(lat, a + off, b + off)
        res["phases"][name] = fs
    # display lit through the window (every sampler read and both ends)
    disp = samples["display"]
    res["display_ok"] = bool(disp) and all(disp) and P.display_on(sb.get("idle_state", "")) and P.display_on(sa.get("idle_state", ""))
    res["display_samples"] = [len(disp), sum(1 for d in disp if d)]
    res["locked"] = [meta.get("locked_at_start"), meta.get("locked_at_end")]
    if meta["sid"] != "VT" and not meta["sid"].startswith("PF-lock") and (meta.get("locked_at_start") or meta.get("locked_at_end")):   # VT locks on purpose (last step)
        res["display_ok"] = False   # the lock screen, not the desktop: frame numbers are not the scenario's
        res["notes"] = res["notes"] + ["lock screen shown: scenario VOID"]
    # GPU per frame
    wmean, worst, n = P.cp_exec_p95(samples)
    res["cp"] = {"p95_wmean_ms": wmean / 1000 if wmean else None, "p95_max_ms": worst / 1000 if worst else None, "n": n,
                 "reset": samples["cpreset"]}
    # CPU
    res["cpu"] = {}
    for name in ["WindowServer"] + meta["procs"]:
        pct, pids = P.cpu_percent(samples, name)
        res["cpu"][name] = {"pct": pct, "pids": pids}
    # DPU counters
    db, da = P.parse_dpu_snapshot(sb.get("dpu_snapshot", "")), P.parse_dpu_snapshot(sa.get("dpu_snapshot", ""))
    res["dpu"] = {k: da[k] - db[k] for k in da if k in db}
    res["flip_trace"] = P.flip_trace_suspects(P.parse_flip_trace(sb.get("flip_trace")), P.parse_flip_trace(sa.get("flip_trace")))
    res["flip_trace_present"] = sa.get("flip_trace", "absent").strip() != "absent"
    res["video"] = P.video_delta(P.parse_video_vt(sb.get("video_vt", "")), P.parse_video_vt(sa.get("video_vt", "")))
    rb, ra = P.parse_word_numbers(sb.get("gpu_recovery", "")), P.parse_word_numbers(sa.get("gpu_recovery", ""))
    res["gpu_recoveries"] = ra.get("recoveries", 0) - rb.get("recoveries", 0) if "recoveries" in ra and "recoveries" in rb else None
    res["audio_counters"] = audio_delta(sb.get("audio", ""), sa.get("audio", ""))
    psb, psa = P.parse_snap_ps(sb.get("ps", "")), P.parse_snap_ps(sa.get("ps", ""))
    res["ws_pids"] = [sorted(p[0] for p in psb.get("WindowServer", [])), sorted(p[0] for p in psa.get("WindowServer", []))]
    res["log"] = P.log_counts(log_text)
    res["crashes"] = P.new_crashes(P.parse_crashes(crash0), P.parse_crashes(crash1))
    # input to photon, by probe kind
    res["i2p"] = {}
    kinds = sorted({k for _, k in meta["events"] if k.startswith("probe")})
    for kind in kinds:
        ev = [t + off for t, k in meta["events"] if k == kind]
        lats, none = P.input_to_photon(ev, lat)
        res["i2p"][kind] = {"lat": [round(v, 2) for v in lats], "n": len(ev), "answered": len(lats), "none": none, "p50_ms": P.percentile(lats, 50),
                            "p95_ms": P.percentile(lats, 95), "max_ms": max(lats) if lats else None}
    for name, (a, b) in meta["phases"].items():
        if name.startswith("null") and a and b:
            nw = P.null_wait(lat, a + off, b + off)
            res["i2p"].setdefault("null", {})[name] = {"p50_ms": P.percentile(nw, 50), "n": len(nw)}
    # the injected input itself (known-positive for every drag/scroll number): events/s and the median step per kind. Each HID report
    # waits for the pad's "ok" (PianoDwc3 answers after IOHIDDevice::handleReport), so a slow pad-side dispatch starves the input.
    res["input"] = input_rates(meta["events"])
    res["launches"] = [{k: v for k, v in l.items() if k in ("owner", "label", "window_ms", "pid_ms", "open_ms", "result")}
                       for l in meta["launches"]]
    res["extra"] = meta["extra"]
    if meta.get("host_timer") is not None:
        res["host_timer"] = meta["host_timer"]
    res["known_positive"] = {"ring_moved": ring_moved, "cp_samples": n, "ws_cpu_rows": len(samples["proc"].get("WindowServer", [])),
                             "log_lines": res["log"]["lines"], "sampler_ended": samples["ended"]}
    return res


def cadence_drop_pct(lat, start, end):
    """Video playback proxy for dropped frames: intervals of k times the window's median interval hold k - 1 drops."""
    kept = sorted(t for t in lat if start <= t < end)
    iv = [b - a for a, b in zip(kept, kept[1:])]
    if len(iv) < 10:
        return None
    med = P.percentile(iv, 50)
    if not med:
        return None
    drops = sum(max(0, int(round(d / med)) - 1) for d in iv if d < 250_000)
    return 100.0 * drops / (len(iv) + drops)


def audio_delta(before, after):
    import re
    def nums(t):
        out = {}
        for line in t.splitlines():
            name = line.split(":", 1)[0]
            for k, v in re.findall(r"([A-Za-z_]*(?:underrun|overrun|dropout|xrun|glitch|error)[A-Za-z_]*)[=: ]+(\d+)", line):
                out[f"{name}.{k}"] = int(v)
        return out
    b, a = nums(before), nums(after)
    return {k: a[k] - b[k] for k in a if k in b and a[k] != b[k]}


def summary_line(r):
    f = r["frames"]
    return (f"latches {f['latches']} ({f['rate_hz']:.1f}/s) p95 {fmt(f['p95_ms'])} ms missed {fmt(f['missed_pct'])}% "
            f"cp95 {fmt(r['cp']['p95_wmean_ms'])} ms WS {fmt(r['cpu']['WindowServer']['pct'])}% lit {r['display_ok']} "
            f"crashes {len(r['crashes'])}" + (f" ERROR {r['error']}" if r["error"] else ""))


def fmt(v, nd=1):
    return "-" if v is None else (f"{v:.{nd}f}" if isinstance(v, float) else str(v))
