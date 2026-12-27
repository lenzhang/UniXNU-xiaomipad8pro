#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reads the log of one front-end replay (frontend-replay.sh: the replay host's stdout and the front end's stderr with
PIANO_METAL_DIRECT_STATS=1, plus the front end's unified-log lines of that process when they could be read) and
prints the counters as `name=value` lines and a JSON object, then checks the gate.

usage: analyze-frontend-replay.py LOG [--json OUT] [--expect 'NAME OP VALUE' ...]
  OP: > >= < <= == !=. A counter the tree does not report is `n/a` and fails any expectation on it.
Exit 0: the replay ran (no replay error, no unknown line, no missing object), no command buffer failed and every
expectation holds. Exit 1 otherwise; exit 2 on a usage error.
"""
import json
import re
import sys
from collections import Counter

FIELD = re.compile(r"([a-z_][a-z0-9_]*)=(-?\d+)")
EXPECT = re.compile(r"^\s*([a-z_][a-z0-9_]*)\s*(>=|<=|==|!=|>|<)\s*(-?\d+)\s*$")


def fields(line):
    return {k: int(v) for k, v in FIELD.findall(line)}


def analyze(text):
    out = {}
    failures = Counter()
    direct_failures = Counter()
    cb_rows = []
    tail_cb = None
    hold = None
    batch = {}
    host = {}
    result = None
    errors = []
    unknown = []
    # frontend-replay.sh appends the unified-log copy after `replay-exit`: the front end logs its per-buffer and hold
    # lines to both stderr and os_log, so those are read from the process output only; the 10 s batch line exists
    # only in the unified log.
    process_part = True
    for line in text.splitlines():
        if line.startswith("replay-exit "):
            process_part = False
            continue
        if not process_part and ("native-metal direct: render_cb=" in line or "display_hold_lifecycle " in line
                                 or "direct-failure " in line):
            continue
        if line.startswith("replay-error "):
            errors.append(line[len("replay-error "):])
        elif line.startswith("replay-unknown "):
            unknown.append(line)
        elif line.startswith("replay-result "):
            result = fields(line)
        elif line.startswith("replay-failure "):
            m = re.match(r"replay-failure count=(\d+) detail=(.*)$", line)
            if m:
                failures[m[2]] += int(m[1])
        elif line.startswith("replay-host "):
            host = fields(line)
        elif line.startswith("replay-tail "):
            tail_cb = fields(line).get("render_cb")
        elif "native-metal direct: render_cb=" in line:
            cb_rows.append(fields(line.split("native-metal direct: ", 1)[1]))
        elif "display_hold_lifecycle " in line:
            hold = fields(line.split("display_hold_lifecycle ", 1)[1].split(" hold=")[0])
        elif "batched_jobs=" in line and "peak_inflight_transient_bytes=" in line:
            batch = fields(line)   # the last 10 s batch line of the run (unified log, or stderr where a tree prints it)
        elif "transient_allocation_waits=" in line:
            batch.update({k: v for k, v in fields(line).items() if k.startswith("transient_")})
        m = re.search(r"direct-failure (?:first|milestone) reason=(\S+) count=\d+ ?(.*)$", line)
        if m:
            direct_failures[f"{m[1]} {m[2]}".strip()] += 1
    if result is None:
        errors.append("no replay-result line (the replay host did not finish)")
        result = {}
    for key in ("command_buffers", "committed", "completed", "failed", "not_completed", "uncommitted", "unknown_lines",
                "missing_refs", "render_encoders", "blit_encoders", "compute_encoders", "encoder_refused", "draws",
                "indexed_draws", "fence_updates", "sync_commits", "swaps_shown", "swaps_dropped", "swaps_timed_out", "swaps_named",
                "heap_full",
                "presents", "resources", "resource_bytes", "wall_ms"):
        out[key] = result.get(key, "n/a")
    for key in ("taken", "ended", "refused", "failed", "strays", "errors", "slow", "unshown"):
        out[f"holds_{key}"] = hold.get(key, "n/a") if hold else "n/a"
    # Whether a submit takes a hold depends on what the swaps before it showed; a recording that names none says nothing about it.
    if out["sync_commits"] and out["swaps_named"] == 0:
        for key in ("taken", "refused", "unshown"):
            out[f"holds_{key}"] = "n/a (the recording names no swaps)"
    # The extra clear that triggers the batch log is outside the recording. Its
    # worker may print before the tail marker. A recorded clear also has zero draws.
    if tail_cb is not None:
        cb_rows = [row for row in cb_rows if row["render_cb"] != tail_cb]
    out["render_cb_lines"] = len(cb_rows)
    for key in ("merged_passes", "gpu_submissions", "tile_transfer_bytes", "tile_transfer_events", "kernel_submits",
                "chunks", "ib_retries", "kernel_waits"):
        vals = [row[key] for row in cb_rows if key in row]
        out[key] = sum(vals) if vals else "n/a"
    pass_end = Counter()
    for row in cb_rows:
        for k, v in row.items():
            if k.startswith("pass_end_"):
                pass_end[k] += v
    out["pass_end"] = dict(pass_end) if pass_end else "n/a"
    # Per-buffer distribution of GPU submissions (how many buffers went out as 1, 2, 3, ... submissions).
    per = Counter(row["gpu_submissions"] for row in cb_rows if "gpu_submissions" in row)
    out["gpu_submissions_per_cb"] = {str(k): v for k, v in sorted(per.items())} if per else "n/a"
    out["host_render_passes"] = host.get("renders", "n/a")
    out["host_render_jobs"] = host.get("render_jobs", "n/a")
    out["host_blit_jobs"] = host.get("blits", "n/a")
    out["host_compute_jobs"] = host.get("compute", "n/a")
    out["host_busy"] = host.get("busy", "n/a")
    out["host_peak_in_flight"] = host.get("peak_in_flight", "n/a")
    out["transient_peak_bytes"] = batch.get("peak_inflight_transient_bytes", "n/a")
    out["credit_peak_bytes"] = batch.get("credit_peak_bytes", "n/a")
    out["credit_waits"] = batch.get("memory_waits", "n/a")
    out["credit_wait_us"] = batch.get("memory_wait_us", "n/a")
    out["slot_waits"] = batch.get("slot_waits", "n/a")
    out["kernel_busy"] = batch.get("kernel_busy", "n/a")
    out["transient_allocation_waits"] = batch.get("transient_allocation_waits", "n/a")
    out["failure_details"] = dict(failures.most_common())
    out["direct_failure_lines"] = dict(direct_failures.most_common(20))
    out["replay_errors"] = errors
    out["unknown_line_samples"] = unknown[:5]
    return out


def check(out, expects):
    problems = []
    if out["replay_errors"]:
        problems.append("replay error: " + "; ".join(out["replay_errors"]))
    for key in ("unknown_lines", "missing_refs"):
        if out[key] != 0:
            problems.append(f"{key}={out[key]} (the recording and the replay disagree: a harness problem, not a result)")
    for key in ("failed", "not_completed"):
        if out[key] != 0:
            problems.append(f"{key}={out[key]}")
    for text in expects:
        m = EXPECT.match(text)
        if not m:
            problems.append(f"bad expectation {text!r}")
            continue
        name, op, value = m[1], m[2], int(m[3])
        have = out.get(name, "n/a")
        if name.startswith("pass_end_") and isinstance(out["pass_end"], dict):
            have = out["pass_end"].get(name, 0)
        if not isinstance(have, int):
            problems.append(f"expect {name}{op}{value}: {name} is {have} on this tree")
            continue
        ok = {">": have > value, ">=": have >= value, "<": have < value, "<=": have <= value,
              "==": have == value, "!=": have != value}[op]
        if not ok:
            problems.append(f"expect {name}{op}{value}: {name}={have}")
    return problems


def main(argv):
    args = argv[1:]
    if not args:
        print(__doc__, file=sys.stderr)
        return 2
    log = args.pop(0)
    json_out = None
    expects = []
    while args:
        flag = args.pop(0)
        if flag == "--json" and args:
            json_out = args.pop(0)
        elif flag == "--expect" and args:
            expects.append(args.pop(0))
        else:
            print(f"unknown argument {flag}", file=sys.stderr)
            return 2
    with open(log, errors="replace") as f:
        out = analyze(f.read())
    for key, value in out.items():
        if isinstance(value, (dict, list)):
            value = json.dumps(value, sort_keys=False)
        print(f"{key}={value}")
    if json_out:
        with open(json_out, "w") as f:
            json.dump(out, f, indent=1)
    problems = check(out, expects)
    for p in problems:
        print(f"REPLAY GATE FAIL: {p}")
    if not problems:
        print("REPLAY GATE PASS")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
