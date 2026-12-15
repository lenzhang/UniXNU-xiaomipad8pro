#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""HARD gate for a system whose WindowServer renders through Direct (whole-system Direct kits, S36p37 and later).

Over a window of at least --min-desktop-s seconds of desktop (the console user's Dock up the whole window; the last
--max-window-s seconds of it at most), the unified log, read as root with `log show`, must hold none of the Direct
render failures in PATTERNS, WindowServer must not have crashed (no WindowServer*.ips newer than the window start)
or restarted (launchd `runs` unchanged, its process up the whole window). Any of these FAILs the install: this is
not a GUI-only waiver class. Strings agreed with the render lane 12-15 (its padread/ws-metal-gate.sh).

    python3 tooling/regress/ws-direct-gate.py PAD [--min-desktop-s 300] [--out DIR]
    python3 tooling/regress/ws-direct-gate.py --count LOGFILE MARKER [--window-s N] [--min-desktop-s 300]

The second form grades a saved `log show --style compact` file (host tests, re-reads).

Why (12-15, render lane, pad1 S36p38): since login WindowServer logged 11,286 "Failed to allocate MTLTexture from
IOSurface", 8,040 "nil linear texture", 8,046 "SYSMEM pass build failed" and 9,128 SkyLight command-buffer completion
failures, and the RenderBox clients (ControlCenter, the Dock's extras) "unable to create texture" without end: no
wallpaper, no menu bar, a screen-capture abort. Every older gate passed (WindowServer runs=1, timeout counters 0,
CA host 0 errors).

Known-positives, both required, else VOID (not measured), never PASS: PianoA830's kernel "R3b DISPLAY" line (about
one a minute) in the window, and a `logger` marker line with a fresh nonce written inside the window.

Prints one line `WS-DIRECT-GATE PASS|FAIL|VOID: why`. Exit 0 PASS, 1 FAIL, 2 VOID. A caller treats VOID as FAIL.
"""
import argparse
import importlib.util
import os
import re
import secrets
import sys
import time
from collections import Counter, defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent

# (name, process the line must come from or None for any, (subsystem, category) or None, substring of the message).
# Apps render Core Animation through Direct too: all but the SkyLight completion line count in every process.
PATTERNS = (
    ("ca-metal-alloc", None, ("com.apple.coreanimation", "Metal"), "Failed to allocate"),   # MTLTexture, surface texture, buffer
    ("nil-linear-texture", None, None, "nil linear texture"),
    ("sysmem-pass-build", None, None, "SYSMEM pass build failed"),
    ("skylight-cb-completion", "WindowServer", None, "Detected command buffer completion failure"),
    ("renderbox-texture", None, None, "unable to create texture"),   # RenderBox clients: ControlCenter, dock.extra, ...
    ("render-aperture", None, None, "render aperture exhausted"),
    ("missing-render-bo", None, None, "missing render BO range"),
    ("used-mask-format", None, None, "used_mask names components"),
    ("skylight-texture-abort", None, None, "MTLTexture creation failed"),
    ("direct-timeout", None, None, "Direct timeout site="),   # com.unixnu.piano.direct:failure (DirectWait.inc)
)
KNOWN_POSITIVE = "R3b DISPLAY"   # PianoA830 (Adreno830Start.cpp), kernel, about once a minute
# The reading tools log their own command line ("log run noninteractively ... args: ... --predicate '...'", sudo's
# COMMAND=): it holds every pattern text and the marker. Their lines never count; the marker counts only from logger.
TOOLS = ("log", "sudo", "logger")
TAG = "piano-ws-direct-gate"
MIN_DESKTOP_S = 300
MAX_WINDOW_S = 900
HEAD_LINES = 40000     # lines fetched from the tablet (the head, never a tail); the total is counted there
# `log show --style compact`: "2026-12-15 12:39:36.117 E  WindowServer[169:55e4] [subsystem:category] message"
LINE = re.compile(r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+\s+\S+\s+(?P<proc>.+?)\[(?P<pid>\d+):[0-9a-fA-F]+\]\s(?P<msg>.*)$")
ETIME = re.compile(r"^(?:(?:(\d+)-)?(\d+):)?(\d+):(\d+)$")


def predicate(marker):
    """The `log show` predicate: every failure kind, the kernel known-positive and the marker line."""
    parts = []
    for _, process, scope, text in PATTERNS:
        terms = [f'process == "{process}"'] if process else []
        terms += [f'subsystem == "{scope[0]}"', f'category == "{scope[1]}"'] if scope else []
        terms.append(f'eventMessage CONTAINS "{text}"')
        parts.append("(" + " AND ".join(terms) + ")")
    parts.append(f'(processID == 0 AND eventMessage CONTAINS "{KNOWN_POSITIVE}")')
    tools = ", ".join(f'"{tool}"' for tool in TOOLS)
    return (f"(NOT (process IN {{{tools}}}) AND ({' OR '.join(parts)})) OR "
            f'(process == "logger" AND eventMessage CONTAINS "{marker}")')


def etime_seconds(text):
    """ps etime ([[dd-]hh:]mm:ss) in seconds, None when it does not parse."""
    match = ETIME.match(text.strip())
    if not match:
        return None
    days, hours, minutes, seconds = (int(group or 0) for group in match.groups())
    return ((days * 24 + hours) * 60 + minutes) * 60 + seconds


def count(lines, marker):
    """Grade compact log lines: {counts, by_process, markers, display, samples, other}."""
    counts, by_process, samples, other = Counter(), defaultdict(Counter), defaultdict(list), Counter()
    markers = display = 0
    for line in lines:
        match = LINE.match(line.rstrip("\n"))
        if not match:
            continue
        process, message = match["proc"], match["msg"]
        if process in TOOLS:
            markers += process == "logger" and marker in message
            continue
        if match["pid"] == "0" and KNOWN_POSITIVE in message:
            display += 1
            continue
        for name, want, scope, text in PATTERNS:
            if text not in message:
                continue
            if (want and process != want) or (scope and not message.startswith(f"[{scope[0]}:{scope[1]}]")):
                other[f"{name}@{process}"] += 1   # the same text outside the pattern's scope: shown, not graded
                continue
            counts[name] += 1
            by_process[name][process] += 1
            if len(samples[name]) < 2:
                samples[name].append(line.rstrip("\n")[:300])
    return {"counts": counts, "by_process": by_process, "markers": markers, "display": display, "samples": samples,
            "other": other}


def verdict(graded, window_s, min_desktop_s, total=None, fetched=None, ws=None):
    """(status, why) from count()'s result, the window that was read and the WindowServer facts
    (ws: {"ips": crash reports newer than the window start, "runs": (before, after), "up_s": process age} or None)."""
    counts = graded["counts"]
    partial = total is not None and fetched is not None and total > fetched
    bad = []
    if any(counts.values()):
        def shown(name):
            procs = ", ".join(f"{p} {n}" for p, n in graded["by_process"][name].most_common(3))
            return f"{name}={'>=' if partial else ''}{counts[name]} ({procs})"
        bad += [shown(name) for name, _, _, _ in PATTERNS if counts[name]]
    if ws is not None:
        if ws.get("ips"):
            bad.append(f"WindowServer crash reports in the window={ws['ips']}")
        before, after = ws.get("runs", (None, None))
        if before is not None and after is not None and before != after:
            bad.append(f"WindowServer runs {before} -> {after} in the window")
        if ws.get("up_s") is not None and window_s is not None and ws["up_s"] < window_s:
            bad.append(f"WindowServer up only {ws['up_s']} s of the {window_s} s window (restarted)")
    if bad:
        return "FAIL", "; ".join(bad) + f" in {window_s} s of desktop"
    if not graded["display"]:
        return "VOID", f"the kernel known-positive ({KNOWN_POSITIVE}) is missing from the read (log show window or access is wrong)"
    if not graded["markers"]:
        return "VOID", "the known-positive marker line is missing from the read (log show window or access is wrong)"
    if ws is not None and (None in ws.get("runs", (None, None)) or ws.get("ips") is None):
        return "VOID", f"WindowServer runs/crash reports not read ({ws})"
    if window_s is None or window_s < min_desktop_s:
        return "VOID", f"only {window_s} s of desktop in the window (need {min_desktop_s} s)"
    if partial:
        return "VOID", f"the read was cut at {fetched} of {total} lines"
    note = "; other processes: " + ", ".join(f"{k} {v}" for k, v in graded["other"].most_common(4)) if graded["other"] else ""
    return "PASS", (f"0 of {len(PATTERNS)} failure kinds, no WindowServer crash or restart in {window_s} s of desktop "
                    f"({KNOWN_POSITIVE} {graded['display']}, marker {graded['markers']}){note}")


def load_regress():
    spec = importlib.util.spec_from_file_location("run_regress", HERE / "run-regress.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# Read as root: the console user's Dock and WindowServer (pid, age) and launchd's run count of WindowServer.
DESKTOP = ('cu=$(stat -f %Su /dev/console); echo "console=$cu"; echo "now=$(date +%s)"; '
           'd=$(pgrep -x -u "$cu" Dock 2>/dev/null | head -n 1); echo "dock=$d"; '
           '[ -n "$d" ] && echo "dock_etime=$(ps -o etime= -p "$d" | tr -d " ")"; '
           'w=$(pgrep -x WindowServer | head -n 1); echo "ws=$w"; '
           '[ -n "$w" ] && echo "ws_etime=$(ps -o etime= -p "$w" | tr -d " ")"; '
           'echo "ws_runs=$(launchctl print system/com.apple.WindowServer 2>/dev/null | sed -n "s/^[[:space:]]*runs = //p" | head -n 1)"; true')


# The Direct bytes the window ran on, so a PASS names what it qualified (a kit built from other bytes needs its own PASS).
DIRECT_BYTES = ("for f in /Library/Application\\ Support/MetalDrivers/NativeAdrenoMetal.bundle/Contents/MacOS/* "
                "/private/var/ngpu/addons/NativeAdrenoMetal.bundle/Contents/MacOS/* "
                "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/*; do "
                '[ -f "$f" ] && [ ! -L "$f" ] && echo "direct-bytes: $(shasum -a 256 "$f" | cut -c1-16) $f"; done')


def facts_of(output):
    return dict(line.split("=", 1) for line in output.splitlines() if "=" in line and not line.startswith(" "))


def gate(transport, min_desktop_s, out, sleep=time.sleep, nonce=None, max_window_s=MAX_WINDOW_S):
    """Run the gate through transport.settled(what, command, timeout, sudo) -> (code, output, tries, host_now)."""
    nonce = nonce or secrets.token_hex(6)
    marker = f"{TAG} mark {nonce}"

    def read(what, command, timeout, sudo=False):
        code, output, tries, _ = transport.settled(what, command, timeout, sudo=sudo)
        if out:   # every answer is kept, also the ones that leave the gate VOID
            with (out / "ws-direct-gate.log").open("a") as handle:
                handle.write(f"### {what} (exit {code}, {tries} tries, {time.strftime('%H:%M:%S')})\n{output}\n")
        return code, output, tries, None
    code, output, _, _ = read("desktop", DESKTOP, 30, sudo=True)
    first = facts_of(output)
    age = etime_seconds(first.get("dock_etime", ""))
    if code != 0 or not first.get("now", "").isdigit():
        return "VOID", f"the desktop read did not answer (exit {code}): {output.strip()[-160:]!r}", None
    if first.get("console", "") in ("", "root") or not first.get("dock") or age is None:
        return "VOID", f"no desktop session (console {first.get('console') or '-'}, Dock {first.get('dock') or '-'}): not measured", None
    if age < min_desktop_s:
        sleep(min_desktop_s - age + 2)
    # The window: the desktop's whole life, at most max_window_s back from the first read; never less than min_desktop_s.
    start = int(first["now"]) - min(age, max(max_window_s, min_desktop_s))
    code, output, _, _ = read("marker", f'/usr/bin/logger -t {TAG} "{marker}"; sleep 2; echo "now=$(date +%s)"', 30)
    if code != 0 or not facts_of(output).get("now", "").isdigit():
        return "VOID", f"the marker write did not answer (exit {code})", None
    pred = predicate(marker).replace("'", "")
    tmp = f"/private/var/tmp/{TAG}-{nonce}.log"
    stamp = f'"$(date -r {start} "+%Y-%m-%d %H:%M:%S")"'
    command = (DESKTOP + "; "
            f"echo \"ws_ips=$(find /Library/Logs/DiagnosticReports -name 'WindowServer*.ips' -newermt {stamp} 2>/dev/null | wc -l | tr -d ' ')\"; "
            f"/usr/bin/log show --info --style compact --start {stamp} --predicate '{pred}' > {tmp} 2>&1; "
            f"echo \"logshow_rc=$?\"; echo \"total=$(wc -l < {tmp} | tr -d ' ')\"; {DIRECT_BYTES}; echo '== log'; "
            f"head -n {HEAD_LINES} {tmp} | cut -c1-400; rm -f {tmp}")
    code, output, _, _ = read("log show", command, 300, sudo=True)
    head, _, body = output.partition("\n== log\n")
    last = facts_of(head)
    if code != 0 or last.get("logshow_rc") != "0" or not last.get("now", "").isdigit():
        return "VOID", f"log show failed (exit {code}, rc {last.get('logshow_rc')}): {output.strip()[:200]!r}", None
    window_s = int(last["now"]) - start
    total = int(last["total"]) if last.get("total", "").isdigit() else None
    lines = body.splitlines()
    graded = count(lines, marker)

    def number(value):
        return int(value) if (value or "").isdigit() else None
    ws = {"ips": number(last.get("ws_ips")), "runs": (number(first.get("ws_runs")), number(last.get("ws_runs"))),
          "up_s": etime_seconds(last.get("ws_etime", ""))}
    if first.get("ws") != last.get("ws"):
        ws["up_s"] = min(ws["up_s"] or 0, int(last["now"]) - int(first["now"]))   # a new WindowServer pid: restarted
    status, why = verdict(graded, window_s, min_desktop_s, total, min(len(lines), HEAD_LINES), ws)
    graded["direct_bytes"] = [line[len("direct-bytes: "):] for line in head.splitlines() if line.startswith("direct-bytes: ")]
    why += (f" (console {first['console']}, Dock {first['dock']}, WindowServer {last.get('ws')} up {last.get('ws_etime')}, "
            f"runs {ws['runs'][1]})")
    return status, why, graded


def report(status, why, graded, out):
    print(f"WS-DIRECT-GATE {status}: {why}")
    if graded:
        for name, _, _, _ in PATTERNS:
            print(f"  {name}={graded['counts'][name]}" + "".join(f"\n    {s}" for s in graded["samples"][name]))
        print(f"  known-positive {KNOWN_POSITIVE}={graded['display']} marker={graded['markers']}")
        for entry in graded.get("direct_bytes", []):
            print(f"  direct bytes {entry}")
    if out:
        (out / "ws-direct-gate.txt").write_text(f"WS-DIRECT-GATE {status}: {why}\n" + "".join(
            f"direct bytes {entry}\n" for entry in (graded or {}).get("direct_bytes", [])))
    return {"PASS": 0, "FAIL": 1}.get(status, 2)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("pad", nargs="?", help="a unit label of the installer (pad1, pad2)")
    parser.add_argument("--min-desktop-s", type=int, default=MIN_DESKTOP_S)
    parser.add_argument("--max-window-s", type=int, default=MAX_WINDOW_S)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--count", nargs=2, metavar=("LOGFILE", "MARKER"), help="grade a saved compact log instead")
    parser.add_argument("--window-s", type=int, help="with --count: the desktop seconds the saved log covers")
    args = parser.parse_args(argv)
    if args.out:
        args.out.mkdir(parents=True, exist_ok=True)
    if args.count:
        logfile, marker = args.count
        graded = count(Path(logfile).read_text(errors="replace").splitlines(), marker)
        status, why = verdict(graded, args.window_s, args.min_desktop_s)
        return report(status, why, graded, args.out)
    if not args.pad:
        parser.error("PAD or --count is required")
    regress = load_regress()
    out = args.out or Path(regress.tempfile.mkdtemp(prefix=f"ws-direct-gate-{args.pad}-"))
    try:
        transport = regress.Regress(args.pad, out)
    except (regress.ConfigError, OSError) as error:
        return report("VOID", f"no transport: {error}", None, out)
    try:
        status, why, graded = gate(transport, args.min_desktop_s, out, max_window_s=args.max_window_s)
    except transport.errors + (OSError, ValueError) as error:
        status, why, graded = "VOID", f"stopped: {error}", None
    finally:
        transport.close()
    return report(status, why, graded, out)


if __name__ == "__main__":
    sys.exit(main())
