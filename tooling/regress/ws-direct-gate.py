#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""HARD gate for a system whose WindowServer renders through Direct (whole-system Direct kits, S36p37 and later).

    python3 tooling/regress/ws-direct-gate.py PAD [--since dock|now|EPOCH] [--min-desktop-s 300] [--out DIR]
    python3 tooling/regress/ws-direct-gate.py --count FILE.ndjson --boot UUID --start EPOCH --end EPOCH --marker TEXT

The window: from --since (the tablet's own clock: `dock` = the console user's Dock start, for an install's post check;
`now` = this run's first read, for a live apply made just before; or an epoch) to at least --min-desktop-s later (it
waits), at most --max-window-s long. The same console user and the same Dock must hold the desktop over the window.

Over the window, one root `log show --style ndjson` (every event of this boot, transferred whole and checked against
log's own count) must hold none of the Direct render failures in PATTERNS, and per client our own Direct failure
accounting (DIRECT_REASONS: command_buffer_failed, selector_fallthrough, dispatch_variant_failed) must be 0 or within
--direct-allow; WindowServer must not crash (no
WindowServer*.ips newer than the window start, read by a find that succeeded), restart (launchd runs, pid and age),
and the RenderBox spinner clients must stay under --spinner-max-pct of one CPU. Any of these FAILs the install: this is
not a GUI-only waiver class. Strings agreed with the render lane 12-15 (its padread/ws-metal-gate.sh).

Known-positives, all required, else VOID (not measured, never PASS, also when failures were counted):
  - WindowServer ran on Direct over the window: at its first and last read it has the Pure NativeAdrenoMetal executable
    and libpiano_a830_direct.dylib mapped and no libvulkan_freedreno.dylib (lsof, the render lane's 12-15 check);
  - PianoA830's kernel "R3b DISPLAY" line of this boot inside the window;
  - this run's `logger` marker (exact message, this boot, inside the window).
Recorded with the verdict: the sha256 of the mapped Direct files, WindowServer's GPU import residency
(machdep.piano_gpu_refusals: imports, import-bytes, window) at both reads, the spinners' CPU share.

Why (12-15, render lane, pad1 S36p38): since login WindowServer logged 11,286 "Failed to allocate MTLTexture from
IOSurface", 8,040 "nil linear texture", 8,046 "SYSMEM pass build failed" and 9,128 SkyLight command-buffer completion
failures, and the RenderBox clients "unable to create texture" without end, while every older gate passed.

Prints one line `WS-DIRECT-GATE PASS|FAIL|VOID: why`. Exit 0 PASS, 1 FAIL, 2 VOID. A caller treats VOID as FAIL.
"""
import argparse
import base64
import gzip
import hashlib
import importlib.util
import json
import os
import re
import secrets
import subprocess
import sys
import time
from collections import Counter, defaultdict
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
_plugin_spec = importlib.util.spec_from_file_location("plugin_name", ROOT / "tooling/k27/plugin-name.py")
plugin_name = importlib.util.module_from_spec(_plugin_spec)
_plugin_spec.loader.exec_module(plugin_name)
BUNDLE = plugin_name.definition(ROOT / "package/PianoA830/adreno830/NativeAdrenoABI.h")[1] + ".bundle"

# (name, process the event must come from or None for any, (subsystem, category) or None, substring of the message).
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
# Our own Direct failure accounting (DirectFailureAccounting: a first and milestone line per reason, a 10 s summary with
# the process's cumulative counts). Owner 12-15 23:5x: installed S41 passed every PATTERN with 0 while pad1's WindowServer
# had 5,622 failed command buffers ("Invalid Direct shared event signal") and 17,883 NAMDirectSharedEvent eventPort
# fall-throughs, and the RenderBox clients failed their FramebufferFetch pipelines (20261215-pad1-render-errors cap-2345;
# the owner saw a black Finder sidebar and toolbar without glyphs). Per client these reasons are 0 or within an explicit
# --direct-allow; benchmark and probe tools are graded by their own gates.
DIRECT_SCOPE = ("com.unixnu.piano.direct", "failure")
DIRECT_REASONS = ("command_buffer_failed", "selector_fallthrough", "dispatch_variant_failed")
DIRECT_EXEMPT = re.compile(r"(?i)geekbench|mpsprobe|bytestore")
DF_SUMMARY = re.compile(r"direct-failure summary total=\d+((?: \w+=\d+)*)")
DF_ONE = re.compile(r"direct-failure (?:first|milestone) reason=(\w+) count=(\d+)")
COMPACT = re.compile(r"^\d{4}-\d\d-\d\d [\d:.]+\S*\s+\w+\s+(.+?)\[(\d+)(?::[0-9a-fx]+)?\] \[([\w.]+):(\w+)\] (.*)$")
KNOWN_POSITIVE = "R3b DISPLAY"   # PianoA830 (Adreno830Start.cpp), kernel, about once a minute
# The reading tools log their own command line ("log run noninteractively ... args: ... --predicate '...'", sudo's
# COMMAND=): it holds every pattern text and the marker. Their events never count; the marker counts only from logger.
TOOLS = ("log", "sudo", "logger")
SPINNERS = ("ControlCenter", "NotificationCenter", "com.apple.dock.extra")
TAG = "piano-ws-direct-gate"
MIN_DESKTOP_S = 300
MAX_WINDOW_S = 900
SPINNER_MAX_PCT = 10.0
TRANSFER_CAP = 20000   # ndjson lines sent whole; beyond it the tablet counts and the head gives the samples
ETIME = re.compile(r"^(?:(?:(\d+)-)?(\d+):)?(\d+):(\d+)$")
MAPPED = re.compile(r"/" + re.escape(BUNDLE) + r"/Contents/MacOS/(NativeAdrenoMetal|libpiano_a830_direct\.dylib|libvulkan_freedreno\.dylib)$")
RESIDENCY = re.compile(r"\b(imports|import-bytes|window)=(\d+)")


def predicate(marker):
    """The `log show` predicate: every failure kind and the kernel known-positive (reading tools left out), the marker."""
    parts = []
    for _, process, scope, text in PATTERNS:
        terms = [f'process == "{process}"'] if process else []
        terms += [f'subsystem == "{scope[0]}"', f'category == "{scope[1]}"'] if scope else []
        terms.append(f'eventMessage CONTAINS "{text}"')
        parts.append("(" + " AND ".join(terms) + ")")
    parts.append(f'(subsystem == "{DIRECT_SCOPE[0]}" AND category == "{DIRECT_SCOPE[1]}" AND eventMessage CONTAINS "direct-failure")')
    parts.append(f'(processID == 0 AND eventMessage CONTAINS "{KNOWN_POSITIVE}")')
    tools = ", ".join(f'"{tool}"' for tool in TOOLS)
    return (f"(NOT (process IN {{{tools}}}) AND ({' OR '.join(parts)})) OR "
            f'(process == "logger" AND eventMessage == "{marker}")')


def direct_counts(records):
    """({client: Counter(reason: n)}, {exempt tool: Counter}) from (process, pid, subsystem, category, message) records of
    our Direct failure lines: per process instance the highest cumulative count it logged (summary, first or milestone),
    summed over the instances of one client name."""
    best = defaultdict(Counter)
    for process, pid, subsystem, category, message in records:
        if (subsystem, category) != DIRECT_SCOPE or "direct-failure" not in message:
            continue
        summary = DF_SUMMARY.search(message)
        if summary:
            found = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", summary.group(1))}
        else:
            one = DF_ONE.search(message)
            found = {one.group(1): int(one.group(2))} if one else {}
        for reason, n in found.items():
            best[(process, str(pid))][reason] = max(best[(process, str(pid))][reason], n)
    clients, exempt = defaultdict(Counter), defaultdict(Counter)
    for (process, _), counter in best.items():
        (exempt if DIRECT_EXEMPT.search(process) else clients)[process].update(counter)
    return clients, exempt


def compact_records(text):
    """(process, pid, subsystem, category, message) of `log show --style compact` lines (a saved capture)."""
    for line in text.splitlines():
        match = COMPACT.match(line)
        if match:
            yield match.groups()


def parse_allow(items):
    """--direct-allow CLIENT:REASON=N (CLIENT may be *) -> {(client, reason): n}."""
    allow = {}
    for item in items or []:
        match = re.fullmatch(r"(.+):(\w+)=(\d+)", item.strip())
        if not match or match.group(2) not in DIRECT_REASONS:
            raise ValueError(f"--direct-allow takes CLIENT:REASON=N with REASON one of {', '.join(DIRECT_REASONS)}: {item!r}")
        allow[(match.group(1), match.group(2))] = int(match.group(3))
    return allow


def direct_failures(clients, allow=None):
    """The FAIL texts of the Direct client row: every graded reason above its allowance (default 0)."""
    allow, bad = allow or {}, []
    for process in sorted(clients):
        for reason in DIRECT_REASONS:
            n = clients[process][reason]
            limit = allow.get((process, reason), allow.get(("*", reason), 0))
            if n > limit:
                bad.append(f"direct {reason}@{process}={n}" + (f" (allowance {limit})" if limit else ""))
    return bad


def etime_seconds(text):
    """ps etime ([[dd-]hh:]mm:ss) in seconds, None when it does not parse."""
    match = ETIME.match((text or "").strip())
    if not match:
        return None
    days, hours, minutes, seconds = (int(group or 0) for group in match.groups())
    return ((days * 24 + hours) * 60 + minutes) * 60 + seconds


def cpu_seconds(text):
    """ps time ([[hh:]mm:]ss.ss) in seconds, None when it does not parse."""
    try:
        value = 0.0
        for part in (text or "").strip().split(":"):
            value = value * 60 + float(part)
        return value
    except ValueError:
        return None


def event_epoch(stamp):
    """log's ndjson timestamp ("2026-12-15 13:51:29.858311+0800") as epoch seconds, None when it does not parse."""
    try:
        return datetime.strptime(stamp, "%Y-%m-%d %H:%M:%S.%f%z").timestamp()
    except (TypeError, ValueError):
        return None


def parse_ndjson(text):
    """(events, trailer) of `log show --style ndjson`; trailer = the closing {"count": N, "finished": 1} or None."""
    events, trailer = [], None
    for line in text.splitlines():
        if not line.strip():
            continue
        record = json.loads(line)
        if "eventMessage" in record or "eventType" in record:
            events.append(record)
        elif "finished" in record:
            trailer = record
    return events, trailer


def count(events, marker, boot, start, end):
    """Grade ndjson events of [start, end] of boot: {counts, by_process, markers, display, samples, other, stale}."""
    counts, by_process, samples, other = Counter(), defaultdict(Counter), defaultdict(list), Counter()
    markers = display = stale = 0
    records = []
    for event in events:
        process = Path(event.get("processImagePath") or "").name
        message = event.get("eventMessage") or ""
        stamp = event_epoch(event.get("timestamp"))
        if event.get("bootUUID") != boot or stamp is None or not (start - 1 <= stamp <= end + 1):
            stale += 1   # another boot's or outside the window: never a positive, never a failure
            continue
        if process in TOOLS:
            markers += process == "logger" and message == marker
            continue
        if event.get("processID") == 0 and KNOWN_POSITIVE in message:
            display += 1
            continue
        if "direct-failure" in message:
            records.append((process, event.get("processID"), event.get("subsystem"), event.get("category"), message))
        for name, want, scope, text in PATTERNS:
            if text not in message:
                continue
            if (want and process != want) or (scope and (event.get("subsystem"), event.get("category")) != scope):
                other[f"{name}@{process}"] += 1   # the same text outside the pattern's scope: shown, not graded
                continue
            counts[name] += 1
            by_process[name][process] += 1
            if len(samples[name]) < 2:
                samples[name].append(f"{event.get('timestamp')} {process}[{event.get('processID')}] {message[:220]}")
    direct, exempt = direct_counts(records)
    return {"counts": counts, "by_process": by_process, "markers": markers, "display": display, "samples": samples,
            "other": other, "stale": stale, "direct": direct, "direct_exempt": exempt}


def verdict(graded, window_s, min_desktop_s, ws=None, spinner_max_pct=SPINNER_MAX_PCT, allow=None):
    """(status, why) from count()'s result, the window and the facts of the two reads (ws, see facts())."""
    void = []
    if ws is not None:
        void += ws.get("void", [])
    if not graded["display"]:
        void.append(f"the kernel known-positive ({KNOWN_POSITIVE}) of this boot is missing from the window")
    if not graded["markers"]:
        void.append("this run's logger marker is missing from the window (log show window or access is wrong)")
    if window_s is None or window_s < min_desktop_s:
        void.append(f"only {window_s} s of desktop in the window (need {min_desktop_s} s)")
    if void:
        return "VOID", "; ".join(void)
    counts, bad = graded["counts"], []
    for name, _, _, _ in PATTERNS:
        if counts[name]:
            procs = ", ".join(f"{p} {n}" for p, n in graded["by_process"][name].most_common(3))
            bad.append(f"{name}={counts[name]} ({procs})")
    bad += direct_failures(graded.get("direct", {}), allow)
    if ws is not None:
        bad += ws.get("fail", [])
        for name, pct in sorted(ws.get("spinners", {}).items()):
            if pct is not None and pct >= spinner_max_pct:
                bad.append(f"spinner {name} {pct:.1f} % of a CPU (limit {spinner_max_pct:g} %)")
    if bad:
        return "FAIL", "; ".join(bad) + f" in {window_s} s of desktop"
    note = "; other processes: " + ", ".join(f"{k} {v}" for k, v in graded["other"].most_common(4)) if graded["other"] else ""
    return "PASS", (f"0 of {len(PATTERNS)} failure kinds, 0 Direct client {'/'.join(DIRECT_REASONS)} (beyond allowances), "
                    f"WindowServer on Direct, no crash or restart, spinners under "
                    f"{spinner_max_pct:g} % in {window_s} s of desktop ({KNOWN_POSITIVE} {graded['display']}, marker "
                    f"{graded['markers']}){note}")


def main_checkout():
    """The main checkout of this repository (a worktree has no private/ of its own), or None."""
    try:
        common = subprocess.run(["git", "-C", str(HERE), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                                capture_output=True, text=True, timeout=30).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return None
    return Path(common).parent if common else None


def load_regress():
    spec = importlib.util.spec_from_file_location("run_regress", HERE / "run-regress.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# Read as root at both ends of the window: desktop, WindowServer, its mapped Metal driver files, GPU import residency,
# the spinners' CPU time. "map:" and "ps:" lines repeat; the rest are key=value.
PROBE = ('cu=$(stat -f %Su /dev/console); echo "console=$cu"; echo "now=$(date +%s)"; '
         'echo "boot=$(sysctl -n kern.bootsessionuuid)"; '
         'd=$(pgrep -x -u "$cu" Dock 2>/dev/null | head -n 1); echo "dock=$d"; '
         '[ -n "$d" ] && echo "dock_etime=$(ps -o etime= -p "$d" | tr -d " ")"; '
         'w=$(pgrep -x WindowServer | head -n 1); echo "ws=$w"; '
         '[ -n "$w" ] && echo "ws_etime=$(ps -o etime= -p "$w" | tr -d " ")"; '
         'echo "ws_runs=$(launchctl print system/com.apple.WindowServer 2>/dev/null | sed -n "s/^[[:space:]]*runs = //p" | head -n 1)"; '
         '[ -n "$w" ] && { echo "lsof_rc=$(lsof -p "$w" -Fn > /private/var/tmp/' + TAG + '.lsof 2>/dev/null; echo $?)"; '
         'sed -n "s/^n//p" /private/var/tmp/' + TAG + '.lsof | grep -E "' + re.escape(BUNDLE) + '/Contents/MacOS/" | sort -u | '
         'while IFS= read -r f; do echo "map: $(shasum -a 256 "$f" 2>/dev/null | cut -c1-16) $f"; done; '
         'rm -f /private/var/tmp/' + TAG + '.lsof; }; '
         'echo "ws_res=$(sysctl -n machdep.piano_gpu_refusals 2>/dev/null | grep -m 1 "name=WindowServer")"; '
         'ps -axo pid=,time=,comm= | grep -E "/(' + "|".join(re.escape(s) for s in SPINNERS) + ')$" | sed "s/^/ps: /"; true')


def facts(output):
    """The PROBE output: key=value facts, the mapped Metal driver files [(sha16, path)], spinners {name: [(pid, cpu_s)]}."""
    values, mapped, spinners = {}, [], defaultdict(list)
    for line in output.splitlines():
        if line.startswith("map: "):
            sha, _, path = line[5:].partition(" ")
            mapped.append((sha, path))
        elif line.startswith("ps: "):
            fields = line[4:].split(None, 2)
            if len(fields) == 3:
                spinners[Path(fields[2]).name].append((fields[0], cpu_seconds(fields[1])))
        elif "=" in line and not line.startswith((" ", "\t")):
            key, _, value = line.partition("=")
            values.setdefault(key, value)
    return values, mapped, spinners


def on_direct(mapped):
    """(ok, why) of WindowServer's mapped Metal driver files: the Direct executable + dylib, no Turnip ICD."""
    names = {MAPPED.search(path)[1] for _, path in mapped if MAPPED.search(path)}
    if "libvulkan_freedreno.dylib" in names:
        return False, "WindowServer has the Turnip ICD (libvulkan_freedreno.dylib) mapped: not on Direct"
    missing = {"NativeAdrenoMetal", "libpiano_a830_direct.dylib"} - names
    if missing:
        return False, f"WindowServer has no {', '.join(sorted(missing))} mapped: not shown to run on Direct"
    return True, ""


def residency(values):
    """WindowServer's import residency {imports, import-bytes, window} from the probe, {} when unread."""
    return {key: int(value) for key, value in RESIDENCY.findall(values.get("ws_res", ""))}


def compare(first, last, spinners_first, spinners_last, mapped_first, mapped_last):
    """The facts of the two reads -> {"void": [...], "fail": [...], "spinners": {name: pct}}."""
    void, fail = [], []
    if first.get("boot") != last.get("boot") or not first.get("boot"):
        void.append("the two reads are not one boot")
    if first.get("console") != last.get("console"):
        void.append(f"the console user changed in the window ({first.get('console')} -> {last.get('console')})")
    if last.get("dock") != first.get("dock"):
        fail.append(f"the Dock restarted in the window (pid {first.get('dock')} -> {last.get('dock') or '-'})")
    for name, mapped in (("first", mapped_first), ("last", mapped_last)):
        ok, why = on_direct(mapped)
        if not ok:
            void.append(f"{why} ({name} read)")
    if sorted(mapped_first) != sorted(mapped_last):
        void.append("WindowServer's mapped Direct files changed in the window")
    for key in ("lsof_rc",):
        if first.get(key) != "0" or last.get(key) != "0":
            void.append("lsof on WindowServer failed")
    ages = [etime_seconds(first.get("ws_etime")), etime_seconds(last.get("ws_etime"))]
    if None in ages or not first.get("ws_runs", "").isdigit() or not last.get("ws_runs", "").isdigit():
        void.append("WindowServer's age or launchd run count was not read")
    else:
        if first.get("ws") != last.get("ws") or ages[1] < ages[0]:
            fail.append(f"WindowServer restarted in the window (pid {first.get('ws')} -> {last.get('ws')})")
        if first["ws_runs"] != last["ws_runs"]:
            fail.append(f"WindowServer runs {first['ws_runs']} -> {last['ws_runs']} in the window")
    span = int(last["now"]) - int(first["now"]) if first.get("now", "").isdigit() and last.get("now", "").isdigit() else 0
    pct = {}
    for name in SPINNERS:
        a, b = dict(spinners_first.get(name, [])), dict(spinners_last.get(name, []))
        common = set(a) & set(b)
        if span > 0 and common:
            pct[name] = max((b[pid] - a[pid]) * 100.0 / span for pid in common if a[pid] is not None and b[pid] is not None)
        elif b and not common and a:
            fail.append(f"spinner {name} restarted in the window")
    return {"void": void, "fail": fail, "spinners": pct}


def gate(transport, min_desktop_s, out, since="dock", sleep=time.sleep, nonce=None, max_window_s=MAX_WINDOW_S,
         spinner_max_pct=SPINNER_MAX_PCT, transfer_cap=TRANSFER_CAP, allow=None):
    """Run the gate through transport.settled(what, command, timeout, sudo) -> (code, output, tries, host_now)."""
    nonce = nonce or secrets.token_hex(6)
    marker = f"{TAG} mark {nonce}"

    def read(what, command, timeout, sudo=True):
        code, output, tries, _ = transport.settled(what, command, timeout, sudo=sudo)
        if out:   # every answer is kept, also the ones that leave the gate VOID
            with (out / "ws-direct-gate.log").open("a") as handle:
                shown = output if len(output) < 200000 else output[:2000] + f"\n... ({len(output)} bytes)\n"
                handle.write(f"### {what} (exit {code}, {tries} tries, {time.strftime('%H:%M:%S')})\n{shown}\n")
        return code, output

    code, output = read("first read", PROBE, 60)
    first, mapped_first, spin_first = facts(output)
    if code != 0 or not first.get("now", "").isdigit():
        return "VOID", f"the first read did not answer (exit {code}): {output.strip()[-160:]!r}", None
    dock_age = etime_seconds(first.get("dock_etime"))
    if first.get("console", "") in ("", "root") or not first.get("dock") or dock_age is None:
        return "VOID", f"no desktop session (console {first.get('console') or '-'}, Dock {first.get('dock') or '-'}): not measured", None
    now = int(first["now"])
    desktop = now - dock_age
    if since == "dock":
        start = max(desktop, now - max(max_window_s, min_desktop_s))
    elif since == "now":
        start = now
    else:
        start = max(int(since), desktop)
    # Always a full --min-desktop-s between the two reads: the spinners' CPU share, the residency and the WindowServer/Dock
    # identity are measured over it; the log window may reach further back (--since dock), never shorter.
    sleep(min_desktop_s + 2)
    code, output = read("marker", f'/usr/bin/logger -t {TAG} "{marker}"; sleep 2', 30, sudo=False)
    if code != 0:
        return "VOID", f"the marker write did not answer (exit {code})", None
    code, output = read("last read", PROBE, 60)
    last, mapped_last, spin_last = facts(output)
    if code != 0 or not last.get("now", "").isdigit():
        return "VOID", f"the last read did not answer (exit {code})", None
    end = int(last["now"])
    ws = compare(first, last, spin_first, spin_last, mapped_first, mapped_last)
    tmp = f"/private/var/tmp/{TAG}-{nonce}"
    stamp = lambda epoch: f'"$(date -r {epoch} "+%Y-%m-%d %H:%M:%S")"'
    pred = predicate(marker).replace("'", "")
    # A broken desktop logs millions of matching events (pad1 S36p38 12-15: 1.8 M in 10 min, 42 MB compressed, 13 GB
    # in the host's json parse). Sent whole: the known-positive lines and the first --transfer-cap lines. Counted on the
    # tablet over the whole read: every line per failure text (the predicate already applied each pattern's scope).
    hits = "; ".join(f'echo "hits_{name}=$(grep -c -F \'{text}\' {tmp}.ndjson)"' for name, _, _, text in PATTERNS)
    command = (f"d=/Library/Logs/DiagnosticReports; [ -d $d ] && find $d -name 'WindowServer*.ips' -newermt {stamp(start)} "
               f"> {tmp}.ips 2>/dev/null; echo \"ips_rc=$?\"; echo \"ws_ips=$(grep -c . {tmp}.ips 2>/dev/null)\"; "
               f"/usr/bin/log show --info --style ndjson --start {stamp(start)} --end {stamp(end + 1)} "
               f"--predicate '{pred}' > {tmp}.ndjson 2>{tmp}.err; echo \"logshow_rc=$?\"; "
               f"echo \"lines=$(wc -l < {tmp}.ndjson | tr -d ' ')\"; tail -n 1 {tmp}.ndjson | sed 's/^/trailer=/'; {hits}; "
               f"{{ grep -F -e '{marker}' {tmp}.ndjson | head -n 10; grep -F -e '{KNOWN_POSITIVE}' {tmp}.ndjson | head -n {transfer_cap}; "
               f"grep -F -e 'direct-failure' {tmp}.ndjson | head -n {transfer_cap}; }} > {tmp}.kp; "
               f"head -n {transfer_cap} {tmp}.ndjson > {tmp}.head; "
               f"for f in kp head; do echo \"sha_$f=$(shasum -a 256 < {tmp}.$f | cut -c1-64) $(wc -l < {tmp}.$f | tr -d ' ')\"; done; "
               f"head -c 300 {tmp}.err | tr '\\n' ' ' | sed 's/^/err=/'; echo; "
               f"for f in kp head; do echo \"== $f\"; gzip -c {tmp}.$f | base64; done; "
               f"echo '== end'; rm -f {tmp}.ndjson {tmp}.err {tmp}.ips {tmp}.kp {tmp}.head")
    code, output = read("log show", command, 900)
    head, _, rest = output.partition("\n== kp\n")
    kp_data, _, rest = rest.partition("\n== head\n")
    head_data, _, _ = rest.partition("\n== end")
    meta = facts(head)[0]
    if code != 0 or meta.get("logshow_rc") != "0" or "== end" not in rest:
        return "VOID", f"log show failed (exit {code}, rc {meta.get('logshow_rc')}, {meta.get('err', '')[:160]})", None
    parts = {}
    for name, data in (("kp", kp_data), ("head", head_data)):
        try:
            text = gzip.decompress(base64.b64decode(data)).decode()
        except (ValueError, OSError, EOFError) as error:
            return "VOID", f"the log transfer ({name}) did not decode: {error}", None
        if f"{hashlib.sha256(text.encode()).hexdigest()} {len(text.splitlines())}" != meta.get(f"sha_{name}"):
            return "VOID", f"the log transfer ({name}) is incomplete (sha256/line count differ from the tablet's)", None
        parts[name] = text
    try:
        trailer = json.loads(meta.get("trailer", ""))
        lines = int(meta.get("lines", ""))
    except ValueError:
        trailer, lines = None, -1
    if not isinstance(trailer, dict) or not trailer.get("finished") or trailer.get("count") != lines - 1:
        return "VOID", f"log show did not finish its read (trailer {meta.get('trailer', '')[:80]!r}, {lines} lines)", None
    whole = lines <= transfer_cap
    events, _ = parse_ndjson(parts["head"])
    graded = count(events, marker, first["boot"], start, end + 1)
    positives = count(parse_ndjson(parts["kp"])[0], marker, first["boot"], start, end + 1)
    graded["display"], graded["markers"] = positives["display"], positives["markers"]
    # the Direct failure lines travel whole with the known-positives (a few per process per 10 s), also past the head cap
    graded["direct"], graded["direct_exempt"] = positives["direct"], positives["direct_exempt"]
    if not whole:   # the head holds the samples; the counts are the tablet's over every line
        graded["counts"] = Counter({name: int(meta.get(f"hits_{name}", "0") or 0) for name, _, _, _ in PATTERNS})
        if any(not meta.get(f"hits_{name}", "").isdigit() for name, _, _, _ in PATTERNS):
            return "VOID", "the tablet's failure counts were not read", None
    graded["events"] = (trailer["count"], whole)
    if meta.get("ips_rc") != "0" or not meta.get("ws_ips", "").isdigit():
        ws["void"].append("the crash report scan failed")
    elif int(meta["ws_ips"]):
        ws["fail"].append(f"WindowServer crash reports in the window={meta['ws_ips']}")
    graded["direct_bytes"] = [f"{sha} {path}" for sha, path in mapped_last]
    graded["residency"] = (residency(first), residency(last))
    graded["spinners"] = ws["spinners"]
    status, why = verdict(graded, end - start, min_desktop_s, ws, spinner_max_pct, allow)
    r0, r1 = graded["residency"]
    why += (f" (console {first['console']}, Dock {first['dock']}, WindowServer {last.get('ws')} up {last.get('ws_etime')}, "
            f"runs {last.get('ws_runs')}; WS imports {r0.get('imports')}->{r1.get('imports')}, import-bytes "
            f"{r0.get('import-bytes')}->{r1.get('import-bytes')} of window {r1.get('window')}; spinners "
            + ", ".join(f"{k} {v:.1f}%" for k, v in sorted(ws["spinners"].items())) + ")")
    return status, why, graded


def report(status, why, graded, out):
    print(f"WS-DIRECT-GATE {status}: {why}")
    lines = []
    if graded:
        for name, _, _, _ in PATTERNS:
            lines.append(f"  {name}={graded['counts'][name]}" + "".join(f"\n    {s}" for s in graded["samples"][name]))
        lines.append(f"  known-positive {KNOWN_POSITIVE}={graded['display']} marker={graded['markers']} stale={graded['stale']}")
        for key, label in (("direct", "direct client"), ("direct_exempt", "direct exempt tool")):
            for process, counter in sorted((graded.get(key) or {}).items()):
                lines.append(f"  {label} {process}: " + " ".join(f"{r}={n}" for r, n in sorted(counter.items())))
        if graded.get("events"):
            total, whole = graded["events"]
            lines.append(f"  events read {total}" + ("" if whole else f" (counts by the tablet; samples from the first {TRANSFER_CAP})"))
        lines += [f"  direct bytes {entry}" for entry in graded.get("direct_bytes", [])]
        if graded.get("residency"):
            lines.append(f"  WindowServer residency first {graded['residency'][0]} last {graded['residency'][1]}")
        if graded.get("spinners") is not None:
            lines.append("  spinners " + (", ".join(f"{k} {v:.1f} %" for k, v in sorted(graded["spinners"].items())) or "none read"))
    print("\n".join(lines))
    if out:
        (out / "ws-direct-gate.txt").write_text(f"WS-DIRECT-GATE {status}: {why}\n" + "\n".join(lines) + "\n")
    return {"PASS": 0, "FAIL": 1}.get(status, 2)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("pad", nargs="?", help="a unit label of the installer (pad1, pad2)")
    parser.add_argument("--since", default="dock", help="dock (default), now, or a tablet epoch: where the window starts")
    parser.add_argument("--min-desktop-s", type=int, default=MIN_DESKTOP_S)
    parser.add_argument("--max-window-s", type=int, default=MAX_WINDOW_S)
    parser.add_argument("--spinner-max-pct", type=float, default=SPINNER_MAX_PCT)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--count", type=Path, metavar="FILE", help="grade a saved `log show --style ndjson` file instead")
    parser.add_argument("--boot", help="with --count: the boot UUID the events must carry")
    parser.add_argument("--start", type=float, help="with --count: the window start (epoch)")
    parser.add_argument("--end", type=float, help="with --count: the window end (epoch)")
    parser.add_argument("--marker", help="with --count: the exact marker message")
    parser.add_argument("--direct-allow", action="append", default=[], metavar="CLIENT:REASON=N",
                        help="a whitelisted baseline of one Direct client reason (CLIENT may be *); default 0 for all")
    parser.add_argument("--count-direct", type=Path, metavar="FILE",
                        help="grade only the Direct client row of a saved `log show --style compact` capture")
    args = parser.parse_args(argv)
    try:
        allow = parse_allow(args.direct_allow)
    except ValueError as error:
        parser.error(str(error))
    if args.count_direct:
        if args.out:
            args.out.mkdir(parents=True, exist_ok=True)
        clients, exempt = direct_counts(compact_records(args.count_direct.read_text(errors="replace")))
        bad = direct_failures(clients, allow)
        status = "FAIL" if bad else "PASS"
        why = "; ".join(bad) if bad else f"0 Direct client {'/'.join(DIRECT_REASONS)} beyond allowances"
        return report(status, f"(Direct client row only) {why}", {"counts": Counter(), "samples": defaultdict(list),
                      "display": "-", "markers": "-", "stale": "-", "direct": clients, "direct_exempt": exempt}, args.out)
    if args.since not in ("dock", "now") and not args.since.isdigit():
        parser.error("--since takes dock, now or an epoch")
    if args.out:
        args.out.mkdir(parents=True, exist_ok=True)
    if args.count:
        if not (args.boot and args.marker and args.start is not None and args.end is not None):
            parser.error("--count needs --boot, --start, --end and a non-empty --marker")
        events, _ = parse_ndjson(args.count.read_text(errors="replace"))
        graded = count(events, args.marker, args.boot, args.start, args.end)
        status, why = verdict(graded, int(args.end - args.start), args.min_desktop_s, None, args.spinner_max_pct, allow)
        return report(status, why, graded, args.out)
    if not args.pad:
        parser.error("PAD or --count is required")
    if not os.environ.get("PAD_INSTALL_SUDO_SECRET"):
        for root in (HERE.parents[1], main_checkout()):
            if root and (root / "private" / "login.secret").is_file():
                os.environ["PAD_INSTALL_SUDO_SECRET"] = str(root / "private" / "login.secret")
                break
    regress = load_regress()
    out = args.out or Path(regress.tempfile.mkdtemp(prefix=f"ws-direct-gate-{args.pad}-"))
    try:
        transport = regress.Regress(args.pad, out)
    except (regress.ConfigError, OSError) as error:
        return report("VOID", f"no transport: {error}", None, out)
    try:
        transport.run.configure_ssh(needs_sudo=True)   # as run-regress.py does before its first read (ssh_override et al.)
        status, why, graded = gate(transport, args.min_desktop_s, out, since=args.since, max_window_s=args.max_window_s,
                                   spinner_max_pct=args.spinner_max_pct, allow=allow)
    except transport.errors + (OSError, ValueError) as error:
        status, why, graded = "VOID", f"stopped: {error}", None
    finally:
        transport.close()
    return report(status, why, graded, out)


if __name__ == "__main__":
    sys.exit(main())
