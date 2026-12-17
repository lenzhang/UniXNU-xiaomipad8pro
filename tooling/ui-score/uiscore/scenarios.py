# SPDX-License-Identifier: MIT
"""The scripted scenarios (SPEC.md): desktop S1-S10 and common apps A1-A11. Each runs inside Run.measure().
Input only through HID; apps start through /usr/bin/open as the console user (uiprobe launch); no AppleScript."""
import contextlib
import math
import os
import plistlib
import re
import shlex
import time

from . import content
from . import pace
from . import parsers as P
from .pad import PAD_DIR, now_us
from .runner import MEDIA, P60, AERIAL_DIR, STORE

AERIAL_A = "4C108785-A7BA-422E-9C79-B0129F1D5550"   # Tahoe Day
AERIAL_B = "F604AF56-EA77-4960-AEF7-82533CC1A8B3"   # London
AERIAL_FILES = {AERIAL_A: "4C10.mov", AERIAL_B: "F604.mov"}


# ------------------------------------------------------------------------------------------------------ helpers
def screen_size(run):
    """Main screen size in points. uiprobe 'screen' prints the frame (x y w h) then scale and Hz; 12-16: the tour read x y (0 0),
    so its NC click went to the top-left corner instead of the menu-bar clock."""
    v = run.screen or []
    try:
        if len(v) >= 4:
            return int(float(v[2])), int(float(v[3]))
        if len(v) >= 2 and float(v[0]) > 0:
            return int(float(v[0])), int(float(v[1]))
    except ValueError:
        pass
    return 1512, 1008


def close_finder_windows(run):
    """GUI hygiene (standing rule 12-16): close every Finder window a run opened. Finder is activated (open -b, no AppleScript) and
    Cmd-Option-W closes all its windows; returns the window count left (None if unreadable)."""
    if not run.windows("Finder"):
        return 0
    run.pad.asuser("/usr/bin/open -b com.apple.finder")
    time.sleep(1.5)
    run.hid.key("cmd+alt+w")
    time.sleep(1.0)
    left = run.windows("Finder")
    return len(left) if left is not None else None


def center_of(run, owner):
    w = run.windows(owner)
    if not w:
        return None
    _, x, y, ww, hh = w[0]
    return x + ww // 2, y + hh // 2


def scroll_block(run, m, seconds, notch=-1, every=0.016, kind="scroll"):
    end = time.time() + seconds
    while time.time() < end:
        m.event(run.hid.scroll(notch, kind=kind), kind)
        pace.wait(every)


def scroll_probes(run, m, count=15, gap=0.45, notch=-1):
    with m.phase("null-before-scroll-probes"):
        time.sleep(2.0)
    for i in range(count):
        m.event(run.hid.scroll(notch if i % 2 == 0 else -notch, kind="probe-scroll"), "probe-scroll")
        time.sleep(gap)


def stage_media(run, local_dir):
    """Long page, PDF, WAV pushed to the pad (deleted by cleanup)."""
    run.pad.run(f"/bin/mkdir -p {MEDIA}")
    content.long_html(f"{local_dir}/long.html")
    content.pdf(f"{local_dir}/doc.pdf", 50)
    content.wav(f"{local_dir}/tone.wav", 30)
    with open(f"{local_dir}/note.txt", "w") as f:
        f.write("ui-score typing test\n")
    for n in ("long.html", "doc.pdf", "tone.wav", "note.txt"):
        run.pad.push(f"{local_dir}/{n}", f"{MEDIA}/{n}")


# ------------------------------------------------------------------------------------------------------ desktop
# Note (pad2 S36p29b, 2026-12-14): on the desktop an aerial settles to a still frame after the switch (macOS plays aerials
# on the lock screen and settles them on the desktop), so S2 measures a settled aerial; the decode checks come from S8.


def s1_idle_static(run, seconds=25):
    with run.measure("S1", title="idle desktop, static wallpaper") as m:
        m.extra["providers"] = run.wallpaper_providers()
        with m.phase("null-idle"):
            time.sleep(seconds)


def finder_drag(run, m, seconds):
    """S3's drag: a Finder window grabbed by its title bar, circles for `seconds` (phase "drag"), a hold, 15 probe drags, closed."""
    rec = run.launch(m, "Finder", ["-a", "Finder", "/System/Library"], "window")
    time.sleep(1.5)
    w = run.windows("Finder")
    if not w:
        m.note("no Finder window")
        return
    _, x, y, ww, hh = w[0]
    grabbed = False
    for fx, dy in ((0.5, 12), (0.62, 12), (0.5, 26), (0.3, 8)):
        run.mouse_to(x + int(ww * fx), y + dy)
        run.hid.button(True)
        for _ in range(8):
            run.hid.drag_step(5, 0)
            pace.wait(0.01)
        run.hid.button(False)
        time.sleep(0.4)
        w2 = run.windows("Finder")
        if w2 and (w2[0][1], w2[0][2]) != (x, y):
            grabbed = True
            _, x, y, ww, hh = w2[0]
            m.extra["grab_point"] = [fx, dy]
            break
    m.extra["grabbed"] = grabbed
    if not grabbed:
        m.note("could not grab a Finder title bar; drag phase measures pointer drags only")
    run.hid.button(True)
    pad_date = "/bin/date '+%Y-%m-%d %H:%M:%S'"
    m.extra["drag_pad"] = [run.pad.run(pad_date).stdout.strip()]   # the drag in the pad's log clock (whole seconds)
    with m.phase("drag"):
        t_end = time.time() + seconds
        k = 0
        while time.time() < t_end:
            a0, a1 = 2 * math.pi * k / 90, 2 * math.pi * (k + 1) / 90
            dx = int(round(160 * (math.cos(a1) - math.cos(a0))))
            dy = int(round(160 * (math.sin(a1) - math.sin(a0))))
            m.event(run.hid.drag_step(dx, dy, kind="drag"), "drag")
            pace.wait(0.008)
            k += 1
    m.extra["drag_pad"].append(run.pad.run(pad_date).stdout.strip())
    with m.phase("null-drag-hold"):
        time.sleep(1.5)
    for i in range(15):
        m.event(run.hid.drag_step(14 if i % 2 == 0 else -14, 0, kind="probe-drag"), "probe-drag")
        time.sleep(0.4)
    run.hid.button(False)
    run.hid.key("cmd+w")


def s3_window_drag(run, seconds=20):
    with run.measure("S3", procs=["Finder"], title="window drag (Finder, circles)") as m:
        finder_drag(run, m, seconds)


GPULOAD = "uigpuload"


def s3b_busy_drag(run, seconds=20, iters=0, target_ms=6.0, passes=2, fraction=0.85):
    """S3B: S3's drag over a busy GPU window (private REVIEW 20261214 #7: a flip that waits for the GPU's newest fence also waits
    for other clients' work). uigpuload (pad/uigpuload.m) draws a window of `fraction` of the screen every frame, calibrated in its
    first 2 s to `target_ms` of GPU time per frame (iters 0) or with fixed `iters`; Finder opens over it and is dragged as in S3.
    The load's own fps / GPU ms / iters go to extra['load']; without its window the scenario still runs and says so."""
    log = f"{PAD_DIR}/gpuload-S3B.log"
    with run.measure("S3B", procs=["Finder", GPULOAD], title="window drag over a busy GPU window (Finder over uigpuload)") as m:
        run.quit_app(GPULOAD)
        run.pad.asuser(f"/bin/rm -f {log}; /usr/bin/nohup {PAD_DIR}/{GPULOAD} run {int(seconds) + 25} {log} {passes} {iters} "
                       f"{fraction} {target_ms} </dev/null >/dev/null 2>&1 &")
        rec = P.parse_launch(run.probe(f"waitwin {GPULOAD} 15000", timeout=45)) or {"result": "unparsed"}
        m.extra["load_window"] = rec
        if rec.get("result") != "ok":
            m.note(f"no {GPULOAD} window (result {rec.get('result')}): the drag runs without the load")
        time.sleep(2.5)   # the load's calibration (2 s)
        with m.phase("null-load-only"):
            time.sleep(2.0)
        finder_drag(run, m, seconds)
        run.quit_app(GPULOAD)
        load = P.parse_gpuload(run.pad.run(f"/bin/cat {log} 2>/dev/null").stdout)
        m.extra["load"] = load
        if not P.gpuload_summary(load):
            m.note(f"{GPULOAD} ran no frames (summary: {load['result']})")


def s4_scroll(run, seconds=8):
    with run.measure("S4", procs=["Safari", "Finder"], title="scroll: Safari local long page, Finder list") as m:
        rec = run.launch(m, "Safari", ["-a", "Safari", f"{MEDIA}/long.html"], "page")
        time.sleep(3)
        c = center_of(run, "Safari")
        if c:
            run.mouse_to(*c)
        with m.phase("safari-scroll"):
            scroll_block(run, m, seconds, -1)
            scroll_block(run, m, seconds, 1)
        scroll_probes(run, m)
        run.quit_app("Safari")
        run.launch(m, "Finder", ["-a", "Finder", "/System/Library/Frameworks"], "list")
        time.sleep(1.0)
        c = center_of(run, "Finder")
        if c:
            run.mouse_to(*c)
        with m.phase("finder-scroll"):
            scroll_block(run, m, seconds, -1)
            scroll_block(run, m, seconds / 2, 1)
        run.hid.key("cmd+w")


def s5_mission_control(run, n=5):
    with run.measure("S5", procs=["Dock"], title="Mission Control open/close x5") as m:
        with m.phase("mission-control"):
            for _ in range(n):
                m.event(run.hid.key("ctrl+up", kind="probe-mc"), "probe-mc")
                time.sleep(1.4)
                m.event(run.hid.key("ctrl+up", kind="probe-mc"), "probe-mc")
                time.sleep(1.4)


def s6_spotlight(run, n=3):
    with run.measure("S6", procs=["Spotlight"], title="Spotlight open, type (Launchpad: none on 27)") as m:
        with m.phase("spotlight"):
            for _ in range(n):
                m.event(run.hid.key("cmd+space", kind="probe-open"), "probe-open")
                time.sleep(1.0)
                for t in run.hid.type("terminal", gap_s=0.15, kind="probe-type"):
                    m.event(t, "probe-type")
                time.sleep(1.0)
                run.hid.key("esc")
                time.sleep(0.4)
                run.hid.key("esc")
                time.sleep(1.0)


def s7_launches(run):
    apps = [("Safari", ["-a", "Safari", f"{run_media()}/long.html"]), ("System Settings", ["-a", "System Settings"]),
            ("Terminal", ["-a", "Terminal"])]
    with run.measure("S7", procs=[a for a, _ in apps] + ["Finder"], title="app launch cold then warm") as m:
        # Finder runs always: its 'launch' is a new window; cold = a restarted Finder
        run.pad.run("/usr/bin/killall Finder")
        time.sleep(0.3)
        run.pad.root("/usr/sbin/purge", timeout=120)
        run.launch(m, "Finder", ["-a", "Finder", "/Applications"], "cold")
        time.sleep(1.0)
        run.hid.key("cmd+w")
        time.sleep(1.0)
        run.launch(m, "Finder", ["-a", "Finder", "/Applications"], "warm")
        time.sleep(0.5)
        run.hid.key("cmd+w")
        for owner, args in apps:
            run.cold_warm(m, owner, args)


def run_media():
    return MEDIA


def s9_sleep_wake(run, safety_s=25):
    """pmset sleepnow with an RTC wake (the HID port cannot wake it: PianoDwc3's gadget disconnects in system sleep, so the
    host's input port is gone until the wake). Wake to display on / backlight on / first new latch from the kernel log's
    wake markers and the flip ring, all on the pad's clocks (the mach clock pauses in sleep: only post-wake pairs map)."""
    import datetime
    with run.measure("S9", title="sleep/wake: RTC wake to lit display and first frame") as m:
        t_sleep = run.pad.run("/bin/date '+%Y-%m-%d %H:%M:%S'").stdout.strip()
        tz = run.pad.run("/bin/date '+%z'").stdout.strip()
        run.pad.root(f"/usr/bin/pmset relative wake {safety_s}")
        run.pad.root("/usr/bin/pmset sleepnow")
        m.extra["sleep_at"] = t_sleep
        time.sleep(8)
        back = None
        for _ in range(90):   # up to ~6 min for the USB link and ssh
            r = run.pad.run("/usr/sbin/sysctl -n machdep.piano_sleep", timeout=15)
            if r.returncode == 0 and r.stdout:
                back = time.time()
                m.extra["sleep_line"] = r.stdout[:300]
                break
            time.sleep(3)
        if not back:
            m.note("pad not back over ssh within 6 min of the RTC wake")
            return
        run.reopen_hid()
        run.clock.sync()
        time.sleep(3)
        logt = run.pad.root(f"/usr/bin/log show --style compact --start {shlex.quote(t_sleep)} --predicate "
                            "'process BEGINSWITH \"kernel\" AND (eventMessage CONTAINS \"PMRD: requestUserActive\" OR "
                            "eventMessage CONTAINS \"PianoInput: wake\" OR eventMessage CONTAINS \"NativeGopDisplay: display on\" OR "
                            "eventMessage CONTAINS \"WindowServer 1: on\" OR eventMessage CONTAINS \"gpu resume\")' 2>&1 | "
                            "/usr/bin/grep -v '^Filtering\\|^Timestamp' | /usr/bin/cut -c1-300", timeout=120).stdout
        (run.out / "S9" / "wake-log.txt").write_text(logt)
        marks = wake_marks(logt, tz)
        m.extra.update({k: v for k, v in marks.items()})
        pair = run.probe("clock").split()
        ring = run.read_ring()
        if ring and marks.get("wake_epoch_us") and len(pair) == 2:
            off = int(pair[0]) - int(pair[1])   # post-wake mach - wall
            from . import parsers as P
            lat = sorted(P.latch_times_us(ring["entries"], ring["lines"], ring["hz"]))
            wake_mach = marks["wake_epoch_us"] + off
            first = P.first_after(lat, wake_mach)
            m.extra["first_latch_ms"] = (first - wake_mach) / 1000 if first else None
        m.extra["locked_after_wake"] = run.locked()


def wake_marks(text, tz):
    """Kernel log wake markers -> epoch microseconds of the wake and ms from it to display on / backlight on / GPU resume."""
    import datetime
    import re

    def ts(line):
        mm = re.match(r"(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)", line)
        if not mm:
            return None
        dt = datetime.datetime.strptime(mm.group(1) + tz, "%Y-%m-%d %H:%M:%S.%f%z")
        return dt.timestamp() * 1e6

    out = {}
    wake = None
    for line in text.splitlines():
        t = ts(line)
        if t is None:
            continue
        if wake is None and ("PMRD: requestUserActive" in line or "PianoInput: wake" in line):
            wake = t
            out["wake_epoch_us"] = t
            out["wake_line"] = line[:160]
        elif wake is not None:
            for key, pat in (("display_on_ms", "NativeGopDisplay: display on"), ("backlight_on_ms", "WindowServer 1: on"),
                             ("gpu_resume_ms", "gpu resume")):
                if pat in line and key not in out:
                    out[key] = (t - wake) / 1000.0
    return out


# ------------------------------------------------------------------------------------------------------ wallpaper
def store_path(run):
    return f"{run.home}/{STORE}"


def wallpaper_backup(run, local_dir):
    data = run.pad.run(f"/bin/cat {shlex.quote(store_path(run))} | /usr/bin/base64", timeout=60).stdout
    import base64
    raw = base64.b64decode("".join(data.split()))
    plistlib.loads(raw)   # a valid plist or raise: never write over the store without a good backup
    with open(f"{local_dir}/Index.plist.orig", "wb") as f:
        f.write(raw)
    run.pad.run(f"/bin/cp -p {shlex.quote(store_path(run))} {PAD_DIR_Q()}/Index.plist.orig")
    run.store_orig = raw
    return raw


def PAD_DIR_Q():
    from .pad import PAD_DIR
    return PAD_DIR


def wallpaper_write(run, local_dir, raw, name):
    p = f"{local_dir}/{name}"
    with open(p, "wb") as f:
        f.write(raw)
    run.pad.push(p, f"{PAD_DIR_Q()}/{name}")
    run.pad.run(f"/bin/cp {PAD_DIR_Q()}/{name} {shlex.quote(store_path(run))} && /usr/bin/killall WallpaperAgent")


def stage_aerials(run, assets_dir):
    vdir = f"{run.home}/{AERIAL_DIR}"
    run.pad.run(f"/bin/mkdir -p {shlex.quote(vdir)}")
    for aid, fname in AERIAL_FILES.items():
        dst = f"{vdir}/{aid}.mov"
        if dst in run.added_aerials:
            continue
        if run.pad.run(f"/bin/test -e {shlex.quote(dst)}").returncode == 0:
            run.log(f"  aerial {aid} already on the pad: kept, not removed later")
            continue
        run.log(f"  pushing aerial {fname} -> {dst}")
        run.pad.push(f"{assets_dir}/{fname}", dst)
        run.added_aerials.append(dst)


def s8_s2_s10(run, local_dir, assets_dir, soak_min=10, s2_seconds=25):
    orig = wallpaper_backup(run, local_dir)
    stage_aerials(run, assets_dir)
    a_raw, n = content.aerial_index(orig, AERIAL_A)
    b_raw, _ = content.aerial_index(orig, AERIAL_B)
    try:
        with run.measure("S8a", procs=["WallpaperAgent", "WallpaperAerialsExtension", "VTDecoderXPCService"],
                         title="wallpaper switch static -> aerial (Tahoe)") as m:
            m.extra["desktops_set"] = n
            with m.phase("switch"):
                m.event(now_us(), "switch")
                wallpaper_write(run, local_dir, a_raw, "Index.plist.a")
                time.sleep(15)
        time.sleep(3)
        with run.measure("S2", procs=["WallpaperAerialsExtension", "VTDecoderXPCService"], period_ms=1000 / 30,
                         title="idle desktop, aerial playing") as m:
            with m.phase("aerial-idle"):
                time.sleep(s2_seconds)
        with run.measure("S8b", procs=["WallpaperAgent", "WallpaperAerialsExtension", "VTDecoderXPCService"],
                         title="wallpaper switch aerial -> aerial (London)") as m:
            with m.phase("switch"):
                wallpaper_write(run, local_dir, b_raw, "Index.plist.b")
                time.sleep(15)
        if soak_min:
            s10_soak(run, soak_min)
    finally:
        with run.measure("S8c", procs=["WallpaperAgent"], title="wallpaper switch aerial -> static (restore)") as m:
            with m.phase("switch"):
                run.pad.run(f"/bin/cp -p {PAD_DIR_Q()}/Index.plist.orig {shlex.quote(store_path(run))} && /usr/bin/killall WallpaperAgent")
                time.sleep(10)
            back = run.pad.run(f"/bin/cat {shlex.quote(store_path(run))} | /usr/bin/base64").stdout
            import base64
            cur = base64.b64decode("".join(back.split()))
            m.extra["restored_providers"] = content.wallpaper_providers(cur)
        for path in run.added_aerials:
            run.pad.run(f"/bin/rm -f {shlex.quote(path)}")
            run.log(f"  removed {path}")
        run.added_aerials = []


def s10_soak(run, minutes):
    with run.measure("S10", procs=["WallpaperAerialsExtension", "Safari", "Finder"], period_ms=P60,
                     title=f"soak {minutes} min: aerial + periodic drag/scroll") as m:
        t_end = time.time() + minutes * 60
        k = 0
        while time.time() < t_end:
            # periodic S3: a 10 s pointer circle with the button up over the desktop (no window needed)
            with m.phase(f"circle-{k}"):
                end = time.time() + 10
                j = 0
                while time.time() < end:
                    a0, a1 = 2 * math.pi * j / 90, 2 * math.pi * (j + 1) / 90
                    run.hid.move(int(round(120 * (math.cos(a1) - math.cos(a0)))), int(round(120 * (math.sin(a1) - math.sin(a0)))))
                    pace.wait(0.008)
                    j += 1
            # periodic S4: Safari scroll 10 s
            if k % 2 == 0:
                run.launch(m, "Safari", ["-a", "Safari", f"{MEDIA}/long.html"], f"soak-{k}")
                time.sleep(2)
                c = center_of(run, "Safari")
                if c:
                    run.mouse_to(*c)
                with m.phase(f"scroll-{k}"):
                    scroll_block(run, m, 5, -1)
                    scroll_block(run, m, 5, 1)
                run.quit_app("Safari")
            m.checkpoint_ring()
            rest = min(40, max(0, t_end - time.time()))
            with m.phase(f"aerial-{k}"):
                time.sleep(rest)
            m.checkpoint_ring()
            k += 1


# ------------------------------------------------------------------------------------------------------ apps
def a1_safari(run, youtube_url, web_url):
    def use(m):
        c = center_of(run, "Safari")
        if c:
            run.mouse_to(*c)
        with m.phase("scroll-local"):
            scroll_block(run, m, 6, -1)
            scroll_block(run, m, 6, 1)
        scroll_probes(run, m, count=10)
        with m.phase("tabs"):
            run.hid.key("cmd+t")
            time.sleep(1.5)
            for _ in range(5):
                m.event(run.hid.key("ctrl+tab", kind="probe-tab"), "probe-tab")
                time.sleep(0.8)
        run.pad.asuser(f"/usr/bin/open -a Safari {shlex.quote(web_url)}")
        time.sleep(6)
        with m.phase("scroll-web"):
            scroll_block(run, m, 6, -1)
        run.pad.asuser(f"/usr/bin/open -a Safari {shlex.quote(youtube_url)}")
        time.sleep(8)
        c = center_of(run, "Safari")
        run.hid.key("k")   # YouTube's play/pause key: a user gesture for the autoplay policy
        time.sleep(3)
        with m.phase("video-youtube"):
            time.sleep(30)

    with run.measure("A1", procs=["Safari", "com.apple.WebKit.WebContent", "com.apple.WebKit.GPU"], title="Safari") as m:
        run.cold_warm(m, "Safari", ["-a", "Safari", f"{MEDIA}/long.html"], use=use)


def a2_textedit(run, chars=200):
    def use(m):
        c = center_of(run, "TextEdit")
        if c:
            run.mouse_to(*c)
            run.hid.click()
        time.sleep(0.5)
        run.hid.key("cmd+down")
        with m.phase("null-before-typing"):
            time.sleep(2.0)
        text = ("the quick brown fox jumps over the lazy dog " * 6)[:chars]
        with m.phase("typing"):
            for t in run.hid.type(text, gap_s=0.09, kind="probe-key"):
                m.event(t, "probe-key")
        with m.phase("scroll"):
            scroll_block(run, m, 4, 1)

    with run.measure("A2", procs=["TextEdit"], title="TextEdit typing (Notes: launch only, no notes written)") as m:
        run.cold_warm(m, "TextEdit", ["-a", "TextEdit", f"{MEDIA}/note.txt"], use=use)
        if "Notes" in run.apps_present:
            run.cold_warm(m, "Notes", ["-a", "Notes"])


def a3_preview(run):
    def use(m):
        c = center_of(run, "Preview")
        if c:
            run.mouse_to(*c)
        with m.phase("page-through"):
            for _ in range(20):
                m.event(run.hid.key("pagedown", kind="probe-page"), "probe-page")
                time.sleep(0.35)
        with m.phase("scroll"):
            scroll_block(run, m, 5, -1)
        with m.phase("zoom"):
            for k in ("cmd+=", "cmd+=", "cmd+=", "cmd+minus", "cmd+minus", "cmd+minus"):
                m.event(run.hid.key(k, kind="probe-zoom"), "probe-zoom")
                time.sleep(0.6)

    with run.measure("A3", procs=["Preview"], title="Preview 50-page PDF") as m:
        run.cold_warm(m, "Preview", ["-a", "Preview", f"{MEDIA}/doc.pdf"], use=use)


def launch_only(run, sid, owners, title):
    present = [o for o in owners if o in run.apps_present]
    with run.measure(sid, procs=present, title=title) as m:
        m.extra["missing"] = [o for o in owners if o not in run.apps_present]
        for o in present:
            def use(m, o=o):
                c = center_of(run, o)
                if c:
                    run.mouse_to(*c)
                with m.phase(f"scroll-{o}"):
                    scroll_block(run, m, 4, -1)
            run.cold_warm(m, o, ["-a", o], use=use)


def a5_media(run):
    with run.measure("A5", procs=["QuickTime Player", "VTDecoderXPCService", "coreaudiod"], period_ms=1000 / 30,
                     title="QuickTime 4K HEVC clip + local audio") as m:
        clip = run.qt_clip
        if not clip:
            m.note("no 4K HEVC clip on the pad: video part skipped")
        else:
            rec = run.launch(m, "QuickTime Player", ["-a", "QuickTime Player", clip], "cold-video")
            time.sleep(2)
            run.hid.key("space")
            with m.phase("video-4k-hevc"):
                time.sleep(30)
            run.quit_app("QuickTime Player")
        run.launch(m, "QuickTime Player", ["-a", "QuickTime Player", f"{MEDIA}/tone.wav"], "audio")
        time.sleep(1.5)
        run.hid.key("space")
        with m.phase("audio"):
            time.sleep(10)
        run.quit_app("QuickTime Player")
        if "Music" in run.apps_present:
            run.cold_warm(m, "Music", ["-a", "Music"])


def a6_maps(run):
    def use(m):
        c = center_of(run, "Maps")
        if c:
            run.mouse_to(*c)
        with m.phase("pan"):
            run.hid.button(True)
            for i in range(300):
                run.hid.drag_step(4 if (i // 75) % 2 == 0 else -4, 2 if (i // 150) == 0 else -2)
                pace.wait(0.008)
            run.hid.button(False)
        with m.phase("zoom"):
            scroll_block(run, m, 4, 1, every=0.03)
            scroll_block(run, m, 4, -1, every=0.03)

    with run.measure("A6", procs=["Maps"], title="Maps pan/zoom") as m:
        run.cold_warm(m, "Maps", ["-a", "Maps"], use=use)


def a8_terminal(run):
    def use(m):
        time.sleep(1)
        run.hid.type("ls -R /System/Library | head -20000")
        with m.phase("ls-scroll"):
            run.hid.key("return")
            time.sleep(10)

    with run.measure("A8", procs=["Terminal"], title="Terminal ls -R scroll") as m:
        run.cold_warm(m, "Terminal", ["-a", "Terminal"], use=use)


SETTINGS_PANES = ["com.apple.Displays-Settings.extension", "com.apple.Sound-Settings.extension",
                  "com.apple.wifi-settings-extension", "com.apple.Battery-Settings.extension",
                  "com.apple.Keyboard-Settings.extension"]


def a9_settings(run):
    def use(m):
        with m.phase("panes"):
            for p in SETTINGS_PANES:
                m.event(now_us(), "probe-pane")
                run.pad.asuser(f"/usr/bin/open {shlex.quote('x-apple.systempreferences:' + p)}")
                time.sleep(2.0)

    with run.measure("A9", procs=["System Settings", "App Store"], title="System Settings 5 panes, App Store") as m:
        run.cold_warm(m, "System Settings", ["-a", "System Settings"], use=use)
        if "App Store" in run.apps_present:
            run.cold_warm(m, "App Store", ["-a", "App Store"])


def a10_camera(run):
    with run.measure("A10", procs=["Photo Booth", "FaceTime"], period_ms=1000 / 30, title="Photo Booth / FaceTime camera preview") as m:
        for o in ("Photo Booth", "FaceTime"):
            if o not in run.apps_present:
                continue
            run.quit_app(o)
            rec = run.launch(m, o, ["-a", o], "cold")
            with m.phase(f"preview-{o}"):
                time.sleep(10)
            run.quit_app(o)


def a11_third_party(run, limit=5):
    names = run.third_party[:limit]
    with run.measure("A11", procs=names, title="third-party apps (launch)") as m:
        m.extra["third_party"] = run.third_party
        for o in names:   # by bundle id: open -a misses names like "GravityMark_1.89" (status 256 on S36p29b)
            run.cold_warm(m, o, ["-b", run.key(o)] if "." in run.key(o) else ["-a", o])


# ------------------------------------------------------------------------------------------------ VT: video tour
# Owner 2026-12-16 17:3x: the pad1 visual check is a VIDEO of a scripted UI tour (HID only, no AppleScript) recorded by the
# iPhone camera (tooling/ui-score/video-tour.sh), with the compositor's presented frames (flip ring) per step. Every step is a
# phase; its wall-clock window goes to extra["wall"] (the video's clock) and the flip ring is read after each step (the ring
# holds 8192 latches, 68 s at 120 Hz). Steps: idle across a minute change, Finder scroll + select, window drag, Notification
# Center, Mission Control, OSK + typing, lock screen + login.
VT_STEPS = ["idle-clock", "finder-scroll", "finder-select", "window-drag", "notification-center", "mission-control",
            "osk-type", "osk-drag", "safari-launch", "lock-login"]
# 12-17 21:0x (owner on pad1, step 59: the OSK and a browser window drag "very stuttery"; a browser launch flashes the desktop: the
# desktop, the clock widget behind it and other desktop elements turn transparent while it loads): two more rows on every step.
# (h) osk-drag: the on-screen keyboard (Assistive Control's panel, frame from its PanelFrame pref) dragged by its title bar in
#     circles for 6 s, like window-drag.
# (i) safari-launch: Safari quit, then launched by a click on its Dock icon, 10 s of loading recorded.
OSK_BUNDLE = "com.apple.inputmethod.AssistiveControl"


def mc_open(run):
    """Mission Control is up when WindowManager has a full-screen window at layer >= 14 (27.3: layers 19 and 14; smoke3 12-17)."""
    for line in run.probe("wins WindowManager").splitlines():
        f = line.split()
        if len(f) == 6 and f[5].lstrip("-").isdigit() and int(f[5]) >= 14 and float(f[3]) >= 800:
            return True
    return False


def vt_mission_control(run, m, reps=2, hold_s=1.6):
    """One verified Mission Control open/close per rep. 12-17: the old step (ctrl+up pairs 1.6 s apart straight after the NC clicks)
    never opened MC on S48/S49 (4-14 composed frames, no WindowManager layer >= 14 window), while one ctrl+up from a quiet desktop
    did (smoke3). So: Escape first (closes a left-over NC panel / menu), settle, ONE ctrl+up, read the window list, hold, Escape to close
    (ctrl+up again only when Escape left it open). Records per rep whether MC opened and closed."""
    run.hid.key("escape")
    time.sleep(1.0)
    log = m.extra.setdefault("mc", [])
    for _ in range(reps):
        m.event(run.hid.key("ctrl+up", kind="probe-mc"), "probe-mc")
        time.sleep(0.9)
        opened = mc_open(run)
        time.sleep(max(0.0, hold_s - 0.9))
        m.event(run.hid.key("escape", kind="probe-mc"), "probe-mc")
        time.sleep(1.2)
        closed = not mc_open(run)
        if not closed:
            m.event(run.hid.key("ctrl+up", kind="probe-mc"), "probe-mc")
            time.sleep(1.2)
            closed = not mc_open(run)
        log.append({"opened": opened, "closed": closed})
        if not opened:
            m.note("mission control did not open on ctrl+up (no WindowManager layer >= 14 window)")
    m.extra["mc_opened"] = sum(1 for x in log if x["opened"])


def osk_panel(run, sh):
    """The OSK panel's frame (pid 0, x, y, w, h; top-left origin points). Assistive Control's panel is NOT in CGWindowList (12-17 pad1:
    visible on the camera, absent from the on-screen window list), so the frame comes from its own pref PanelFrame (Cocoa, bottom-left
    origin), which follows every move."""
    out = run.pad.asuser("/usr/bin/defaults read com.apple.AssistiveControl.virtualKeyboard PanelFrame 2>/dev/null").stdout
    v = re.findall(r"-?[0-9]+(?:[.][0-9]+)?", out)
    if len(v) != 4:
        return None
    x, y, w, h = (float(t) for t in v)
    return (0, int(x), int(sh - y - h), int(w), int(h))


def osk_show(run, m, sh):
    """The OSK on (virtualKeyboardOnOff=1 and Assistive Control running; the pref path of osk-type when off) and its frame."""
    on = run.pad.asuser("/usr/bin/defaults read com.apple.universalaccess virtualKeyboardOnOff 2>/dev/null").stdout.strip() == "1"
    up = run.pad.run("/usr/bin/pgrep -x 'Assistive Control'").returncode == 0
    if not (on and up):
        run.pad.asuser("/usr/bin/defaults write com.apple.universalaccess virtualKeyboardOnOff -int 1; /System/Library/PrivateFrameworks/"
                       "SystemAdministration.framework/Resources/activateSettings -u")
        time.sleep(2.5)
    m.extra["osk_shown_by"] = "already" if (on and up) else "pref"
    return osk_panel(run, sh)


def grab_osk_title_bar(run, sh, fracs=((0.5, 9), (0.3, 9), (0.7, 9), (0.5, 14))):
    """Press on the OSK panel's title bar, nudge 40 pt, release, and check the panel's frame moved; on a move press again at the
    pointer (now over the moved title bar) and return True with the button DOWN."""
    w = osk_panel(run, sh)
    if not w:
        return False
    _, x, y, ww, hh = w
    for fx, dy in fracs:
        run.mouse_to(x + int(ww * fx), y + dy)
        run.hid.button(True)
        for _ in range(8):
            run.hid.drag_step(5, 0)
            pace.wait(0.01)
        run.hid.button(False)
        time.sleep(0.6)
        w2 = osk_panel(run, sh)
        if w2 and (w2[1], w2[2]) != (x, y):
            run.hid.button(True)
            return True
        time.sleep(0.3)
    return False


def _split(v, n):
    """v as n integer steps that sum to v (sizes differ by at most 1, same sign)."""
    q, r = divmod(abs(v), n)
    sgn = -1 if v < 0 else 1
    return [sgn * (q + (1 if i < r else 0)) for i in range(n)]


def drag_to(run, x, y, tol=6):
    """Closed-loop pointer move with the button HELD (drag_step reports): read the pointer, step toward (x, y), read again."""
    gain = 1.0
    pos = run.mouse()
    for _ in range(12):
        if pos is None:
            return False
        dx, dy = x - pos[0], y - pos[1]
        if abs(dx) <= tol and abs(dy) <= tol:
            return True
        ux, uy = int(dx / gain), int(dy / gain)
        n = max(1, -(-max(abs(ux), abs(uy)) // 10))   # steps of at most 10 units
        for sx, sy in zip(_split(ux, n), _split(uy, n)):
            run.hid.drag_step(sx, sy)
            pace.wait(0.01)
        time.sleep(0.2)
        new = run.mouse()
        if new is None:
            return False
        moved, asked = abs(new[0] - pos[0]) + abs(new[1] - pos[1]), abs(ux) + abs(uy)
        if moved > 4 and asked > 4:
            gain = max(0.2, min(5.0, moved / asked))
        pos = new
    return False


def osk_recentre(run, m, sw, sh):
    """Drag the OSK panel so it starts every osk-drag centred on the screen (12-17: each 6 s circle run left it ~70 pt lower, and the
    replay lag after the drag varied 1.1-40 s with where it sat). Returns the panel frame after the move (None if not grabbed)."""
    if not grab_osk_title_bar(run, sh):
        return None
    _, x, y, w, h = osk_panel(run, sh) or (0, 0, 0, 0, 0)
    pos = run.mouse()
    if pos and w:
        tx, ty = (sw - w) // 2, (sh - h) // 2
        drag_to(run, pos[0] + (tx - x), pos[1] + (ty - y))
    run.hid.button(False)
    settle(run, m, "osk-recentre")
    return osk_panel(run, sh)


def drag_circles(run, m, secs, radius=160):
    t_end = time.time() + secs
    k = 0
    while time.time() < t_end:
        a0, a1 = 2 * math.pi * k / 90, 2 * math.pi * (k + 1) / 90
        dx = int(round(radius * (math.cos(a1) - math.cos(a0))))
        dy = int(round(radius * (math.sin(a1) - math.sin(a0))))
        m.event(run.hid.drag_step(dx, dy, kind="drag"), "drag")
        pace.wait(0.008)
        k += 1


def dock_icon_guesses(sw, sh, index, n_items, n_seps, pitch=69, sep=9):
    """Dock icon centre guesses (points) for the INDEX-th Dock item (Finder = 0), nearest first: a bottom Dock centred on the screen,
    N_ITEMS tiles of PITCH and N_SEPS separators of SEP (pad1 12-17: pitch 69 pt, Safari verified at x 308 = Finder 170 + 2 x 69 with
    19 items and 2 separators). The click is verified by the launched process, so a wrong guess costs one retry."""
    left = sw / 2 - (n_items * pitch + n_seps * sep) / 2
    x0 = int(left + pitch / 2 + index * pitch)
    y = sh - 34
    return [(x0, y), (x0 - pitch, y), (x0 + pitch, y)]


def ws_cpu_s(run):
    """WindowServer's cumulative CPU seconds (ps time: [[dd-]hh:]mm:ss.xx), None if unreadable."""
    t = run.pad.run("/bin/ps -o time= -p $(/usr/bin/pgrep -x WindowServer)").stdout.strip()
    try:
        days, _, hms = t.rpartition("-")
        v = 0.0
        for x in hms.split(":"):
            v = v * 60 + float(x)
        return v + (int(days) * 86400 if days else 0)
    except ValueError:
        return None


def settle(run, m, name, max_s=60.0, quiet=0.35, need=2):
    """12-17 s59hi2: a 6 s drag left WindowServer replaying the moves for 8 s (Finder) to 19 s (OSK) after the input ended, and that
    tail ran into the next steps (Notification Center never visibly opened in the 57/59 tours; the Safari launch was hidden by the OSK
    tail). Wait until WindowServer's CPU stays under QUIET cores for NEED whole seconds (idle ~0.22), at most MAX_S, and record the
    lag: input end -> the end of WindowServer's last busy second."""
    t0 = time.time()
    prev, prev_t = ws_cpu_s(run), time.time()
    series, ok, last_busy = [], 0, t0
    while time.time() - t0 < max_s:
        time.sleep(1.0)
        cur, now = ws_cpu_s(run), time.time()
        if cur is None or prev is None:
            prev, prev_t = cur, now
            continue
        rate = (cur - prev) / max(1e-3, now - prev_t)
        prev, prev_t = cur, now
        series.append(round(rate, 2))
        if rate < quiet:
            ok += 1
            if ok >= need:
                break
        else:
            ok, last_busy = 0, now
    rec = {"lag_s": round(last_busy - t0, 1), "ws_cores": series, "timed_out": ok < need}
    m.extra.setdefault("settle", {})[name] = rec
    run.log(f"  VT settle after {name}: lag {rec['lag_s']} s (WindowServer cores per s {series}){' TIMED OUT' if rec['timed_out'] else ''}")
    return rec


def app_pids(run):
    """pids of the console user's app processes (an executable inside an .app bundle), Safari excluded."""
    out = set()
    for line in run.pad.run("/bin/ps -x -o pid=,comm=").stdout.splitlines():
        f = line.strip().split(None, 1)
        if len(f) == 2 and f[0].isdigit() and ".app/Contents/MacOS/" in f[1] and "/Safari.app/" not in f[1] \
                and "/Contents/XPCServices/" not in f[1] and "/Library/" not in f[1].split(".app/")[0]:
            out.add(int(f[0]))
    return out


def vt_safari_launch(run, m, step, sw, sh, load_s=10.0):
    """(i): Safari quit, then ONE verified click on its Dock icon (no AX on the pad: the icon's place is guessed from the Dock order
    and checked by the Safari process appearing; a calibration launch + quit happens BEFORE the recorded step), 10 s of loading."""
    pid = lambda: run.pad.run("/usr/bin/pgrep -x Safari").stdout.split()
    was = bool(pid())
    m.extra["safari_was_running"] = was
    rd = lambda key: run.pad.asuser(f"/usr/bin/defaults read com.apple.dock {key} 2>/dev/null").stdout
    ids = re.findall(r'"bundle-identifier" = "([^"]+)"', rd("persistent-apps"))
    index = 1 + ids.index("com.apple.Safari") if "com.apple.Safari" in ids else None
    recents = 0 if rd("show-recents").strip() == "0" else len(re.findall(r'"bundle-identifier" =', rd("recent-apps")))
    others = len(re.findall(r'"file-label" =', rd("persistent-others")))
    n_items, n_seps = 1 + len(ids) + recents + others + 1, 1 + (1 if recents else 0)
    m.extra["safari_dock_index"] = index
    m.extra["dock_items"] = [n_items, n_seps]
    spot = None
    before = app_pids(run)
    if index is not None:
        for gx, gy in dock_icon_guesses(sw, sh, index, n_items, n_seps):
            run.quit_app("Safari")
            time.sleep(1.0)
            run.mouse_to(gx, gy)
            run.hid.click()
            ok = False
            for _ in range(16):
                time.sleep(0.25)
                if pid():
                    ok = True
                    break
            if ok:
                spot = (gx, gy)
                break
            # a wrong item: Escape (the Apps launcher's grid), then end any app process the click started
            run.hid.key("escape")
            time.sleep(0.8)
            for p in sorted(app_pids(run) - before):
                run.pad.run(f"/bin/kill {p}")
            time.sleep(0.5)
    m.extra["safari_dock_spot"] = spot
    run.quit_app("Safari")
    time.sleep(2.0)
    run.mouse_to(sw // 2, sh // 2)
    settle(run, m, "pre-safari-launch")
    with step("safari-launch"):
        t0 = time.time()
        if spot:
            run.mouse_to(*spot)
            m.event(run.hid.click(), "probe-launch")
            m.extra["safari_launched_by"] = "dock-click"
        else:
            m.event(run.hid.key("shift", kind="probe-launch"), "probe-launch")
            run.pad.asuser("/usr/bin/open -b com.apple.Safari")
            m.extra["safari_launched_by"] = "open-b (no verified Dock spot)"
            m.note("safari-launch: Dock icon not verified, launched with open -b")
        first = None
        while time.time() < t0 + load_s:
            if first is None:
                w = run.windows("Safari")
                if w:
                    first = round(time.time() - t0, 2)
            time.sleep(0.3)
        m.extra["safari_first_window_s"] = first
    if not was:
        run.quit_app("Safari")


def vt_video_tour(run, drag_s=6.0, scroll_s=3.0):
    # VT_ONLY=step,step (env, optional): run only those steps (12-17: the MC + finder-scroll repeats); default = the whole tour
    only = [x for x in os.environ.get("VT_ONLY", "").split(",") if x]
    bad = [x for x in only if x not in VT_STEPS]
    if bad:
        raise SystemExit(f"VT_ONLY: unknown step(s) {bad}; steps: {VT_STEPS}")
    want = lambda name: not only or name in only
    with run.measure("VT", procs=["Finder", "WindowServer"], title="video tour (HID only)") as m:
        wall = m.extra.setdefault("wall", {})
        if only:
            m.extra["vt_only"] = only

        @contextlib.contextmanager
        def step(name):
            w0 = time.time()
            run.log(f"  VT step {name} start {w0:.3f}")
            with m.phase(name):
                yield
            wall[name] = [w0, time.time()]
            run.log(f"  VT step {name} end {wall[name][1]:.3f}")
            m.checkpoint_ring()

        sw, sh = screen_size(run)
        run.caps_off()
        run.mouse_to(sw // 2, sh // 2)
        # 1) idle across a minute change: start at :52 on the pad's clock, 12 s
        if want("idle-clock"):
            sec = run.pad.run("/bin/date +%S").stdout.strip()
            wait = (52 - int(sec)) % 60 if sec.isdigit() else 0
            time.sleep(wait)
            with step("idle-clock"):
                time.sleep(12)
        # 2) Finder: a long list, scroll down/up, then select items
        if any(want(x) for x in ("finder-scroll", "finder-select", "window-drag", "osk-type")):
            run.launch(m, "Finder", ["-a", "Finder", "/System/Library/Frameworks"], "list")
            time.sleep(1.5)
            c = center_of(run, "Finder")
            if c:
                run.mouse_to(*c)
            else:
                m.note("no Finder window for the scroll")
        if want("finder-scroll"):
            with step("finder-scroll"):
                scroll_block(run, m, scroll_s, -1)
                scroll_block(run, m, scroll_s / 2, 1)
        if want("finder-select"):
            with step("finder-select"):
                run.hid.click()
                time.sleep(0.4)
                for _ in range(5):
                    m.event(run.hid.key("down", kind="probe-select"), "probe-select")
                    time.sleep(0.35)
        # 3) window drag (Finder title bar, circles)
        if want("window-drag"):
            w = run.windows("Finder")
            grabbed = False
            if w:
                _, x, y, ww, hh = w[0]
                for fx, dy in ((0.5, 12), (0.62, 12), (0.5, 26), (0.3, 8)):
                    run.mouse_to(x + int(ww * fx), y + dy)
                    run.hid.button(True)
                    for _ in range(8):
                        run.hid.drag_step(5, 0)
                        pace.wait(0.01)
                    run.hid.button(False)
                    time.sleep(0.4)
                    w2 = run.windows("Finder")
                    if w2 and (w2[0][1], w2[0][2]) != (x, y):
                        grabbed = True
                        break
            m.extra["grabbed"] = grabbed
            if not grabbed:
                m.note("could not grab a Finder title bar: the drag step moves the pointer only")
            run.hid.button(True)
            with step("window-drag"):
                t_end = time.time() + drag_s
                k = 0
                while time.time() < t_end:
                    a0, a1 = 2 * math.pi * k / 90, 2 * math.pi * (k + 1) / 90
                    dx = int(round(160 * (math.cos(a1) - math.cos(a0))))
                    dy = int(round(160 * (math.sin(a1) - math.sin(a0))))
                    m.event(run.hid.drag_step(dx, dy, kind="drag"), "drag")
                    pace.wait(0.008)
                    k += 1
            run.hid.button(False)
            settle(run, m, "window-drag")
            # 12-16 run 1819: Caps Lock turned on between idle-clock and window-drag (the OSK floats over Finder's toolbar: a title-bar
            # grab click can hit its caps key). Record where, and switch it off again so later typing is not in caps.
            m.extra["caps_after_drag"] = run.caps_lock_on()
            run.caps_off()
        # 4) Notification Center: click the menu-bar clock (top right), then close it again
        if want("notification-center"):
            with step("notification-center"):
                run.mouse_to(sw - 40, 6)
                m.event(run.hid.click(), "probe-nc")
                time.sleep(2.5)
                m.event(run.hid.click(), "probe-nc")
                time.sleep(1.5)
            run.mouse_to(sw // 2, sh // 2)
        # 5) Mission Control: one verified ctrl+up open / Escape close per rep (vt_mission_control; 12-17 fix of the ctrl+up pairs)
        if want("mission-control"):
            with step("mission-control"):
                vt_mission_control(run, m, reps=2)
        # 6) OSK (the Accessibility Keyboard, as the piano-osk policy turns it on) + a few keys into Finder's type-select
        if want("osk-type"):
            was = run.pad.asuser("/usr/bin/defaults read com.apple.universalaccess virtualKeyboardOnOff 2>/dev/null").stdout.strip()
            osk_on = ("/usr/bin/defaults write com.apple.universalaccess virtualKeyboardOnOff -int 1; /System/Library/PrivateFrameworks/"
                      "SystemAdministration.framework/Resources/activateSettings -u")
            with step("osk-type"):
                if was != "1":
                    run.pad.asuser(osk_on)
                    time.sleep(2.0)
                for t in run.hid.type("system", gap_s=0.3, kind="probe-type"):
                    m.event(t, "probe-type")
                time.sleep(1.0)
            if was not in ("1", ""):
                run.pad.asuser(f"/usr/bin/defaults write com.apple.universalaccess virtualKeyboardOnOff -int {int(was)}; "
                               "/System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings -u")
            m.extra["osk_before"] = was
            run.hid.key("cmd+w")
            time.sleep(0.8)
            m.extra["caps_after_osk"] = run.caps_lock_on()
            run.caps_off()
        # (h) the on-screen keyboard dragged by its title bar (the owner's 12-17 21:0x "very stuttery" OSK drag)
        if want("osk-drag"):
            # the scene matters (12-17 pad1 59): the OSK over a Finder window left WindowServer replaying for 40 s after 6 s of drag
            # (s59hi3), over the bare desktop 1 s (s59osk). The owner drags it over app windows: always over a Finder window.
            if not run.windows("Finder"):
                run.launch(m, "Finder", ["-a", "Finder", "/System/Library/Frameworks"], "under-osk")
                time.sleep(1.5)
            m.extra["osk_over_finder"] = bool(run.windows("Finder"))
            p = osk_show(run, m, sh)
            if p:
                p = osk_recentre(run, m, sw, sh) or p
            m.extra["osk_panel"] = list(p) if p else None
            grabbed = grab_osk_title_bar(run, sh) if p else False
            m.extra["osk_grabbed"] = grabbed
            if not grabbed:
                m.note("osk-drag: could not grab the OSK title bar: no drag (12-17 s59hi: a blind press dragged piano-osk-watch's dot)")
            with step("osk-drag"):
                if grabbed:
                    drag_circles(run, m, drag_s)
                else:
                    time.sleep(drag_s)
            run.hid.button(False)
            settle(run, m, "osk-drag")
            p2 = osk_panel(run, sh)
            m.extra["osk_panel_after"] = list(p2) if p2 else None
            m.extra["caps_after_osk_drag"] = run.caps_lock_on()
            run.caps_off()
        # (i) Safari launched from the Dock, 10 s of loading (the owner's 12-17 21:0x "desktop turns transparent while it loads")
        if want("safari-launch"):
            vt_safari_launch(run, m, step, sw, sh)
        # 7) lock screen, then log back in (HID secret, never printed)
        if want("lock-login"):
            with step("lock-login"):
                m.event(run.hid.key("ctrl+cmd+q", kind="probe-lock"), "probe-lock")
                seen = False
                for _ in range(8):   # the lock screen within ~6 s, read by the session probe
                    time.sleep(0.75)
                    if run.locked() is True:
                        seen = True
                        break
                m.extra["locked_seen"] = seen
                time.sleep(1.5)
                # the secret is typed ONLY into a lock screen the probe confirmed (never into whatever has focus)
                ok = run.unlock(run.secret_path) if (seen and run.secret_path) else False
                if not seen:
                    m.note("lock screen did not engage (ctrl+cmd+q): no unlock typed")
                m.extra["relogin"] = ok
                time.sleep(2.0)
        m.extra["finder_windows_closed"] = close_finder_windows(run)


# ------------------------------------------------------------------------------------------- PF: smoothness profile (12-16)
PF_STEPS = ("finder-scroll", "mission-control", "osk-type", "lock-login")
PF_COUNTERS = ("/usr/sbin/sysctl machdep.piano_dpu_idle_state machdep.piano_gpu_state machdep.piano_gpu_busy machdep.piano_gpu_cp_timing "
               "machdep.piano_gpu_recovery machdep.piano_gpu_limits machdep.piano_cpufreq_state machdep.native_gop_flip_trace "
               "machdep.native_gop_flip_lossless machdep.native_gop_frame_info_send machdep.native_gop_frame_info_phase_us 2>&1; "
               "echo '== ioreg PianoA830'; /usr/sbin/ioreg -r -c PianoA830 -l -w0 -d1 | /usr/bin/grep -E 'piano-gpu' ; "
               "echo '== dmesg (NativeGopDisplay / A830 / fence / submit)'; /sbin/dmesg | /usr/bin/grep -E "
               "'NativeGopDisplay|PianoA830|A830|NativeAdreno|fence|submit' | /usr/bin/tail -n 120")
PF_WS_LOG = ("process == \"WindowServer\" AND (eventMessage CONTAINS[c] \"drop\" OR eventMessage CONTAINS[c] \"deadline\" OR "
             "eventMessage CONTAINS[c] \"timeout\" OR eventMessage CONTAINS[c] \"missed\" OR eventMessage CONTAINS[c] \"late\" OR "
             "eventMessage CONTAINS[c] \"stall\")")


def pf_profile(run, reps=3, secs=10.0, sample_rep=2):
    """Per bad VT step, `reps` windows of ~secs s each (HID only, display=on checked), with the pad-side timeline (uiprof: GPU level/MHz
    and busy every 10 ms, CPU cluster MHz + per-CPU ticks every 50 ms), top at 1 s, counters and the kernel's NativeGop/A830 lines
    before/after, and (rep `sample_rep` only: sampling perturbs WindowServer) `sample WindowServer 5` + `sample Dock 3` as root."""
    import shlex
    from .pad import PAD_DIR
    sw, sh = screen_size(run)
    run.caps_off()

    def finder_front(m):
        run.launch(m, "Finder", ["-a", "Finder", "/System/Library/Frameworks"], "list")
        time.sleep(1.5)
        c = center_of(run, "Finder")
        run.mouse_to(*(c or (sw // 2, sh // 2)))
        return c

    def act_scroll(m):
        for k in range(int(secs // 2)):
            scroll_block(run, m, 1.0, -1)
            scroll_block(run, m, 1.0, 1)

    def act_mc(m):
        end = time.time() + secs
        while time.time() < end:
            m.event(run.hid.key("ctrl+up", kind="probe-mc"), "probe-mc")
            time.sleep(1.6)

    def act_osk(m):
        keys = "abcdefghijklmnopqrstuvwxyz"
        end, i = time.time() + secs, 0
        while time.time() < end:
            m.event(run.hid.key(keys[i % len(keys)], kind="probe-type"), "probe-type")
            i += 1
            time.sleep(0.3)

    def act_lock(m):
        m.event(run.hid.key("ctrl+cmd+q", kind="probe-lock"), "probe-lock")
        seen = False
        for _ in range(8):
            time.sleep(0.75)
            if run.locked() is True:
                seen = True
                break
        m.extra.setdefault("locked_seen", []).append(seen)
        if seen and run.secret_path:
            m.extra.setdefault("unlocked", []).append(run.unlock(run.secret_path))
        else:
            m.note("lock screen did not engage: no unlock typed")

    acts = {"finder-scroll": act_scroll, "mission-control": act_mc, "osk-type": act_osk, "lock-login": act_lock}
    for step in PF_STEPS:
        t_group0 = run.pad.run("/bin/date '+%Y-%m-%d %H:%M:%S'").stdout.strip()
        for rep in range(1, reps + 1):
            sid = f"PF-{step}-{rep}"
            pd = f"{PAD_DIR}/prof/{sid}"
            run.pad.root(f"/bin/rm -rf {pd}; /bin/mkdir -p {pd}; /bin/chmod 777 {pd}")
            with run.measure(sid, procs=["Finder", "WindowServer", "Dock"], title=f"profile {step} rep {rep}") as m:
                if step in ("finder-scroll", "osk-type"):
                    finder_front(m)
                if step == "osk-type":
                    run.pad.asuser("/usr/bin/defaults write com.apple.universalaccess virtualKeyboardOnOff -int 1; /System/Library/"
                                   "PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings -u")
                    time.sleep(1.0)
                run.caps_off()
                st = run.pad.run("/usr/sbin/sysctl -n machdep.piano_dpu_idle_state").stdout.strip()
                m.extra["idle_state_at_start"] = st
                if "display=on" not in st:
                    m.note("display not on at the window start: this window is VOID for fps")
                run.pad.root(f"{PF_COUNTERS} > {pd}/counters-before.txt 2>&1")
                run.pad.root(f"/usr/bin/nohup {PAD_DIR}/uiprof {pd}/prof.txt 10 50 {pd}/stop </dev/null >/dev/null 2>&1 &")
                run.pad.root(f"/usr/bin/nohup /usr/bin/top -l {int(secs) + 3} -s 1 -o cpu -n 15 -stats pid,command,cpu,th,state "
                             f"> {pd}/top.txt 2>&1 </dev/null &")
                if rep == sample_rep:
                    run.pad.root(f"/usr/bin/nohup /usr/bin/sample WindowServer 5 -file {pd}/sample-WindowServer.txt >/dev/null 2>&1 </dev/null &"
                                 f" /usr/bin/nohup /usr/bin/sample Dock 3 -file {pd}/sample-Dock.txt >/dev/null 2>&1 </dev/null &")
                time.sleep(0.3)
                with m.phase(step):
                    acts[step](m)
                run.pad.root(f"/usr/bin/touch {pd}/stop")
                run.pad.root(f"{PF_COUNTERS} > {pd}/counters-after.txt 2>&1")
            for _ in range(20):   # sample writes its report after the sampling window; top ends by itself
                ls = run.pad.run(f"/bin/ls {pd}").stdout.split()
                if "END" in run.pad.run(f"/usr/bin/tail -n 1 {pd}/prof.txt").stdout and (rep != sample_rep or
                                                                                      {"sample-WindowServer.txt", "sample-Dock.txt"} <= set(ls)):
                    break
                time.sleep(1)
            d = run.out / sid / "prof"
            d.mkdir(parents=True, exist_ok=True)
            for name in run.pad.run(f"/bin/ls {pd}").stdout.split():
                if name != "stop":
                    (d / name).write_text(run.pad.root(f"/bin/cat {pd}/{name}", timeout=300).stdout)
            if step == "osk-type":
                run.hid.key("cmd+w")
        t_group1 = run.pad.run("/bin/date '+%Y-%m-%d %H:%M:%S'").stdout.strip()
        ws = run.pad.root(f"/usr/bin/log show --style compact --start {shlex.quote(t_group0)} --end {shlex.quote(t_group1)} "
                          f"--predicate {shlex.quote(PF_WS_LOG)} | /usr/bin/head -n 2000", timeout=600).stdout
        (run.out / f"PF-{step}-ws-log.txt").write_text(ws)
    run.caps_off()
    close_finder_windows(run)
