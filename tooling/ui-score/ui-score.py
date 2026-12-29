#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Desktop UI usability scorecard (owner goal 2, 2026-12-14; private/host-checks/20261214-ui-score/SPEC.md).

  ui-score.py run --pad pad2 --out DIR [--only S1,S3,A1] [--soak-min 10] [--with-sleep] [--assets DIR]
      One scripted run on a pad over its USB link: HID input (piano-input protocol), ssh reads, the pad-side collector
      (pad/ui-collect.sh) and probe (pad/uiprobe). Saves raw captures per scenario, metrics.json, scorecard.md/.json.
      The caller holds the pad's lock (/tmp/pad2.lock); the run never reboots, installs or changes settings beyond the
      wallpaper switch it restores, and deletes everything it copied.
  ui-score.py score DIR [--compare PREV_DIR]      re-score saved metrics (offline)
  ui-score.py mac-reference --out DIR             the headless-safe part on this Mac (no apps, no input)
"""
import argparse
import datetime
import json
import os
import shlex
import subprocess
import sys
import time
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from uiscore import parsers as P  # noqa: E402
from uiscore import scenarios as S  # noqa: E402
from uiscore import score as SC  # noqa: E402
from uiscore.pad import PAD_DIR, REPO, Clock, Hid, Pad, discover_fe80, now_us  # noqa: E402
from uiscore.runner import Run  # noqa: E402

PADS = {"pad2": {"serial": "private:pad2", "iface": "en11"}, "pad1": {"serial": "private:pad1", "iface": "en8"}}
APPS = ["Safari", "TextEdit", "Notes", "Preview", "Photos", "Music", "QuickTime Player", "Maps", "Calendar", "Reminders",
        "Mail", "Terminal", "System Settings", "App Store", "Photo Booth", "FaceTime"]
ORDER = ["S1", "S3", "S4", "S5", "S6", "S7", "A1", "A2", "A3", "A4", "A5", "A6", "A7", "A8", "A9", "A10", "A11", "S8", "S9"]


def log_to(path):
    f = open(path, "a")

    def log(msg):
        line = f"{datetime.datetime.now().strftime('%H:%M:%S')} {msg}"
        print(line, flush=True)
        f.write(line + "\n")
        f.flush()
    return log


def build_probe():
    out = REPO / "out/ui-score/uiprobe"
    out.parent.mkdir(parents=True, exist_ok=True)
    src = HERE / "pad/uiprobe.m"
    if not out.exists() or out.stat().st_mtime < src.stat().st_mtime:
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-O2", "-Wall", "-Wextra", "-Werror", "-arch", "arm64",
                        "-mmacosx-version-min=14.0", "-fobjc-arc", str(src), "-framework", "ApplicationServices", "-framework",
                        "Foundation", "-o", str(out)], check=True)
        subprocess.run(["codesign", "-s", "-", "-f", str(out)], check=True, capture_output=True)
    return out


def hid_device(serial):
    # port 2 = "piano input" (usb-console.py numbering); on macOS the CDC nodes end in 1/3/5 for ports 0/1/2
    cand = f"/dev/cu.usbmodemPIANO{serial}5"
    return cand if os.path.exists(cand) else None


def apps_inventory(pad):
    r = pad.run("for d in /Applications /System/Applications /System/Applications/Utilities; do for a in \"$d\"/*.app; do "
                "[ -d \"$a\" ] || continue; i=$(/usr/libexec/PlistBuddy -c 'Print CFBundleIdentifier' \"$a/Contents/Info.plist\" "
                "2>/dev/null); echo \"$i|$a\"; done; done")
    present, third = [], []
    for line in r.stdout.splitlines():
        bid, _, path = line.partition("|")
        name = path.rsplit("/", 1)[-1][:-4]
        present.append(name)
        if path.startswith("/Applications/") and not bid.startswith("com.apple.") and not bid.startswith("com.unixnu"):
            third.append(name)
    return present, third


def login_if_needed(run, secret_path, log):
    user = run.console_user()
    if user not in ("root", ""):
        return user
    log(f"console user is '{user}': HID login")
    run.ensure_lit()
    run.hid.key("shift")
    time.sleep(1.0)
    secret = Path(secret_path).read_text().splitlines()[0]
    run.hid.type_secret(secret)
    run.hid.key("return")
    for _ in range(60):
        time.sleep(1)
        user = run.console_user()
        if user not in ("root", ""):
            log(f"logged in as {user}; settling 15 s")
            time.sleep(15)
            return user
    raise RuntimeError("HID login did not reach a desktop in 60 s")


def cmd_run(a):
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    log = log_to(out / "run.log")
    info = PADS[a.pad]
    key = str(REPO / "out/desk-dev/id_ed25519")
    if not os.path.exists(key):
        key = "$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano/out/desk-dev/id_ed25519"
    host = a.host or discover_fe80(info["iface"], key, cache=f"/tmp/pssh-{info['iface']}.addr")
    if not host:
        sys.exit(f"no {a.pad} answering on {info['iface']}")
    secret = a.secret or str(REPO / "private/login.secret")
    if not os.path.exists(secret):
        secret = "$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano/private/login.secret"
    pad = Pad(host, key, secret, log=log)
    log(f"pad {a.pad} at {host}")
    ident = pad.run("/usr/sbin/sysctl -n kern.osversion kern.version; /usr/bin/uptime; /usr/sbin/sysctl -n kern.piano_bootargs "
                    "| /usr/bin/shasum -a 256 | /usr/bin/cut -c1-12").stdout
    (out / "pad-identity.txt").write_text(ident)
    log("identity: " + " | ".join(l.strip() for l in ident.splitlines()))
    probe = build_probe()
    pad.run(f"/bin/mkdir -p {PAD_DIR}/media", check=True)
    pad.push(str(probe), f"{PAD_DIR}/uiprobe", mode="755")
    pad.push(str(HERE / "pad/ui-collect.sh"), f"{PAD_DIR}/ui-collect.sh", mode="755")
    r = pad.run(f"{PAD_DIR}/uiprobe clock")
    if r.returncode != 0:
        sys.exit(f"uiprobe does not run on the pad: {r.stderr[:300]}")
    dev = a.hid or hid_device(info["serial"])
    if not dev:
        sys.exit("no HID input port for the pad on this Mac")
    hid = Hid(dev)
    clock = Clock(pad)
    off, half = clock.sync()
    log(f"clock: half round trip {half / 1000:.2f} ms")
    run = Run(pad, hid, clock, out, log=log)
    running_before = set(pad.run("/bin/ps -axo comm=").stdout.split("\n"))
    run_start = pad.run("/bin/date '+%Y-%m-%d %H:%M:%S'").stdout.strip()
    only = set(a.only.split(",")) if a.only else set(ORDER)
    skip = set(a.skip.split(",")) if a.skip else set()
    todo = [s for s in ORDER if s in only and s not in skip and (s != "S9" or a.with_sleep)]
    local_tmp = out / "pushed-content"
    local_tmp.mkdir(exist_ok=True)
    try:
        login_if_needed(run, secret, log)
        run.screen = run.probe("screen").split()
        log(f"screen (points, scale, Hz): {run.screen}")
        run.apps_present, run.third_party = apps_inventory(pad)
        (out / "apps.json").write_text(json.dumps({"present": run.apps_present, "third_party": run.third_party,
                                                   "spec_apps_missing": [x for x in APPS if x not in run.apps_present]}, indent=1))
        log(f"spec apps missing: {[x for x in APPS if x not in run.apps_present]}; third party: {run.third_party}")
        S.stage_media(run, str(local_tmp))
        run.qt_clip = None
        if any(s in todo for s in ("S8", "A5")):
            S.stage_aerials(run, a.assets)
            run.qt_clip = f"{run.home}/{S.AERIAL_DIR}/{S.AERIAL_A}.mov"
        steps = {
            "S1": lambda: S.s1_idle_static(run), "S3": lambda: S.s3_window_drag(run), "S4": lambda: S.s4_scroll(run),
            "S5": lambda: S.s5_mission_control(run), "S6": lambda: S.s6_spotlight(run), "S7": lambda: S.s7_launches(run),
            "A1": lambda: S.a1_safari(run, a.youtube, a.web), "A2": lambda: S.a2_textedit(run), "A3": lambda: S.a3_preview(run),
            "A4": lambda: S.launch_only(run, "A4", ["Photos"], "Photos (launch, grid scroll; no import)"),
            "A5": lambda: S.a5_media(run), "A6": lambda: S.a6_maps(run),
            "A7": lambda: S.launch_only(run, "A7", ["Calendar", "Reminders", "Mail"], "Calendar / Reminders / Mail"),
            "A8": lambda: S.a8_terminal(run), "A9": lambda: S.a9_settings(run), "A10": lambda: S.a10_camera(run),
            "A11": lambda: S.a11_third_party(run),
            "S8": lambda: S.s8_s2_s10(run, str(local_tmp), a.assets, soak_min=a.soak_min),
            "S9": lambda: S.s9_sleep_wake(run),
        }
        for sid in todo:
            try:
                steps[sid]()
            except Exception as e:
                log(f"{sid} FAILED: {type(e).__name__}: {e}")
                (out / f"{sid}-traceback.txt").write_text(traceback.format_exc())
                hid.release()
    finally:
        log("cleanup")
        try:
            hid.release()
            run_end = pad.run("/bin/date '+%Y-%m-%d %H:%M:%S'").stdout.strip()
            whole = pad.root(f"{PAD_DIR}/ui-collect.sh log {shlex.quote(run_start)} {shlex.quote(run_end)}", timeout=600).stdout
            (out / "whole-run-log.txt").write_text(whole)
            (out / "whole-run.json").write_text(json.dumps(P.log_counts(whole), indent=1))
            for name in APPS:
                if name not in running_before and not any(l.endswith("/" + name) for l in running_before):
                    pad.run(f"/usr/bin/pkill -x {shlex.quote(name)}")
            for path in run.added_aerials:
                pad.run(f"/bin/rm -f {shlex.quote(path)}")
                log(f"removed {path}")
            if run.store_orig is not None:
                cur = pad.run(f"/usr/bin/cmp -s {PAD_DIR}/Index.plist.orig '{run.home}/{S.STORE}' && echo same || echo differ").stdout
                if "differ" in cur:
                    providers = run.wallpaper_providers()
                    log(f"wallpaper store differs from the backup after restore (providers now {providers})")
            pad.root(f"/bin/rm -rf {PAD_DIR}")
            left = pad.run(f"/bin/ls -d {PAD_DIR} 2>/dev/null; /bin/ls '{run.home}/{S.AERIAL_DIR}' 2>/dev/null").stdout
            log(f"left on the pad: {left.strip() or 'nothing of ours'}")
        except Exception as e:
            log(f"cleanup error {e}")
        clock.close()
        hid.close()
        pad.close()
    write_scorecard(out, a)


def load_results(d):
    res = {}
    for m in sorted(Path(d).glob("*/metrics.json")):
        r = json.loads(m.read_text())
        res[r["sid"]] = r
    return res


def write_scorecard(out, a):
    out = Path(out)
    results = load_results(out)
    whole = json.loads((out / "whole-run.json").read_text()) if (out / "whole-run.json").exists() else None
    rows = SC.build(results, whole)
    if getattr(a, "compare", None):
        prev = {(r["scenario"], r["metric"]): r["value"] for r in json.loads((Path(a.compare) / "scorecard.json").read_text())}
        for r in rows:
            r["note"] = (f"prev {prev.get((r['scenario'], r['metric']), '-')}; " + r["note"]).strip()
    ident = (out / "pad-identity.txt").read_text().splitlines() if (out / "pad-identity.txt").exists() else []
    head = f"# UI usability scorecard v1: {out.name}\n\nimage: {' | '.join(ident[:1])}  \nscenarios: {', '.join(sorted(results))}"
    (out / "scorecard.json").write_text(json.dumps(rows, indent=1))
    md = SC.markdown(rows, head)
    (out / "scorecard.md").write_text(md)
    print(md)


def cmd_score(a):
    write_scorecard(a.dir, a)


def cmd_mac_reference(a):
    """Headless-safe: reads only (main display mode, WindowServer CPU over an idle window); never opens apps or moves input."""
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    probe = build_probe()
    screen = subprocess.run([str(probe), "screen"], capture_output=True, text=True).stdout.split()

    def ws_cpu():
        r = subprocess.run(["ps", "-axo", "pid=,time=,comm="], capture_output=True, text=True).stdout
        for line in r.splitlines():
            f = line.split(None, 2)
            if len(f) == 3 and f[2].endswith("/WindowServer"):
                return int(f[0]), P.parse_ps_time(f[1])
        return None, None
    p0, c0 = ws_cpu()
    t0 = time.time()
    time.sleep(a.seconds)
    p1, c1 = ws_cpu()
    ref = {"host": "mac-reference", "screen_points_scale_hz": screen, "windowserver_cpu_pct_idle":
           (100 * (c1 - c0) / (time.time() - t0)) if p0 and p0 == p1 else None, "window_s": a.seconds,
           "note": "GUI scenarios not run on this Mac: the owner's console session is live; frame times need input and apps"}
    (out / "mac-reference.json").write_text(json.dumps(ref, indent=1))
    print(json.dumps(ref, indent=1))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--pad", default="pad2", choices=sorted(PADS))
    r.add_argument("--out", required=True)
    r.add_argument("--host", help="ssh address (default: the link-local found on the pad's USB interface)")
    r.add_argument("--hid", help="the HID input port node (default /dev/cu.usbmodemPIANO<serial>5)")
    r.add_argument("--secret", help="login secret file (default private/login.secret)")
    r.add_argument("--only")
    r.add_argument("--skip")
    r.add_argument("--soak-min", type=int, default=120, help="S10 length in minutes (spec: 120; 0 skips S10)")
    r.add_argument("--with-sleep", action="store_true", help="run S9 (pmset sleepnow + RTC safety wake + HID wake)")
    r.add_argument("--assets", default="$HOME/scratch/aerial-re-1213/assets")
    r.add_argument("--youtube", default="https://www.youtube.com/watch?v=aqz-KE-bpKQ")
    r.add_argument("--web", default="https://en.wikipedia.org/wiki/Macintosh")
    r.add_argument("--compare")
    s = sub.add_parser("score")
    s.add_argument("dir")
    s.add_argument("--compare")
    m = sub.add_parser("mac-reference")
    m.add_argument("--out", required=True)
    m.add_argument("--seconds", type=int, default=20)
    a = ap.parse_args()
    {"run": cmd_run, "score": cmd_score, "mac-reference": cmd_mac_reference}[a.cmd](a)


if __name__ == "__main__":
    main()
