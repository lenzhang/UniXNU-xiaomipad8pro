#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Judge a Maps smoke capture offline. Usage: maps_pass_merge.py rpass-maps-open.txt PAN_COUNT"""

import re
import sys
from pathlib import Path

from direct_stats_line import PREFIX, parse_line


# DirectPassEnd in DirectMetal.inc. A merge consumes an encoder boundary. Every
# other boundary within the command buffer leaves a non-final pass end.
# store_union_bytes is a window, so exclude it from the cumulative counters.
SPLITS = ("end_task", "end_fence", "end_reads", "end_targets", "end_refused", "end_closed", "end_actions")


def judge(text, pans):
    if not re.search(r"^Timestamp +(Ty|Thread) ", text, re.M):
        return "VOID", "missing log header"
    lines = [line for line in text.splitlines() if PREFIX + "render_passes " in line]
    if not lines:
        return ("VOID" if pans else "INFO"), f"no Maps render_passes samples after {pans} pans"

    if len(lines) == 1:
        # A single process total can show a merge but cannot isolate startup splits.
        merged = parse_line(lines[0]).get("merged")
        if not merged:
            return "VOID", "one Maps sample without evidence of merging"
        return "PASS", f"one Maps sample, merged={merged}"

    keys = ("merged", "end_last", *SPLITS)
    first = last = None
    pid = None
    for line in lines:
        process = re.search(r"\bMaps\[(\d+):", line)
        if not process or (pid is not None and pid != process[1]):
            return "VOID", "no common Maps process across samples"
        pid = process[1]
        row = parse_line(line)
        if any(key not in row for key in keys):
            return "VOID", "incomplete render_passes sample"
        if last is not None and any(row[key] < last[key] for key in keys):
            return "VOID", "Maps pass counters reset"
        if first is None:
            first = row
        last = row

    merged = last["merged"] - first["merged"]
    ends = last["end_last"] - first["end_last"]
    splits = sum(last[key] - first[key] for key in SPLITS)
    detail = f"Maps merged={last['merged']} (delta {merged}), {ends} final passes, {splits} other pass ends"
    if merged:
        return "PASS", detail
    if splits:
        return "FAIL", detail
    if ends:
        return "INFO", detail + ", no encoder boundary observed within a command buffer"
    return ("VOID" if pans else "INFO"), detail + ", no activity between samples"


if __name__ == "__main__":
    log, count = sys.argv[1:]
    print(*judge(Path(log).read_text(), int(count)))
