#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Parse the Direct 10 s batch statistics line (com.unixnu.piano.direct:submit).

directLogBatchStats in ../DirectCommands.inc logs, every 10 s,
    native-metal direct: batched_jobs=N ... kernel_busy_own_over=N
as name=value pairs. Fields are only ever appended, so parsers of the older
fields keep working. Reads `log show` text on stdin (or files) and prints one
JSON object per batch line.
"""

import json
import re
import sys
from pathlib import Path

PREFIX = "native-metal direct: "

# Before W-002 v6 statistics (order as logged).
OLD_FIELDS = (
    "batched_jobs", "batched_passes", "unbatched_passes", "split_cap", "split_fence", "split_buffers",
    "split_accesses", "split_other", "slot_waits", "slot_wait_us", "memory_waits", "memory_wait_us",
    "kernel_busy", "kernel_busy_wait_us", "peak_inflight_jobs", "peak_inflight_transient_bytes",
    "split_memory", "split_isolated", "incomplete_manifests", "split_staging", "staging_waits",
    "batched_blits",
)
# W-002 v6: what replaced the fixed 16 MiB transient credit. Peaks and maxima since process start.
NEW_FIELDS = (
    "credit_bytes",           # TransientCredit::current() used by the last admission
    "credit_peak_bytes",      # largest credit_bytes since process start
    "overlap_bytes",          # last GetTransientInfo: ring-wide budget at the kernel's pressure
    "kernel_inflight_bytes",  # last GetTransientInfo: ring-wide charge of unretired jobs
    "pressure",               # max(kernel pressure, local memory pressure): 0 normal, 1 warning, 2 critical
    "submit_calls",           # SubmitJob ioctls, Busy answers included
    "submit_call_us",         # total time inside SubmitJob (the kernel's transient sleep is spent there)
    "submit_call_max_us",     # longest single SubmitJob since process start
    "kernel_busy_own_over",   # Busy while own unretired transient bytes + the job exceeded overlap_bytes
    "batched_computes",       # compute IBs that ran inside a job of the render queue
    "split_dispatches",       # jobs ended because their dispatches reached the limit of one job
)
FIELDS = OLD_FIELDS + NEW_FIELDS

_PAIR = re.compile(r"([a-z_][a-z0-9_]*)=(\d+)")


def is_batch_line(text: str) -> bool:
    at = text.find(PREFIX)
    return at >= 0 and text.startswith("batched_jobs=", at + len(PREFIX))


def parse_line(text: str) -> dict:
    """Every name=value pair after the prefix, in order, as integers."""
    at = text.find(PREFIX)
    if at < 0:
        raise ValueError("not a native-metal direct line")
    return {name: int(value) for name, value in _PAIR.findall(text[at + len(PREFIX):])}


def extract_format(source: str, function: str = "directLogBatchStats") -> tuple:
    """The first os_log format string in `function` and the BatchStats member behind each argument."""
    body = source[source.index(f"static void {function}("):]
    call = body.index("os_log(log, ")
    rest = body[call + len("os_log(log, "):]
    literals = []
    pos = 0
    while True:
        match = re.compile(r'\s*"((?:[^"\\]|\\.)*)"').match(rest, pos)
        if not match:
            break
        literals.append(match.group(1))
        pos = match.end()
    fmt = "".join(literals)
    depth, end = 1, pos
    while depth:
        depth += {"(": 1, ")": -1}.get(rest[end], 0)
        end += 1
    args = re.findall(r"\(unsigned long long\)\s*s\.([a-z_][a-z0-9_]*)", rest[pos:end])
    return fmt, args


def extract_call(source: str, function: str = "directLogBatchStats") -> str:
    """The first os_log(...) statement of `function`, verbatim."""
    body = source[source.index(f"static void {function}("):]
    start = body.index("os_log(log, ")
    return body[start:body.index(");", start) + 2]


def format_line(fmt: str, values: list) -> str:
    """What os_log renders for fmt: every %{public}llu becomes the decimal value."""
    parts = fmt.split("%{public}llu")
    if len(parts) != len(values) + 1:
        raise ValueError(f"{len(parts) - 1} specifiers for {len(values)} values")
    out = [parts[0]]
    for value, part in zip(values, parts[1:]):
        out += [str(int(value)), part]
    return "".join(out)


def main(argv: list) -> int:
    paths = [Path(p) for p in argv[1:]]
    streams = [p.open(errors="replace") for p in paths] if paths else [sys.stdin]
    for stream in streams:
        for line in stream:
            if is_batch_line(line):
                print(json.dumps(parse_line(line)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
