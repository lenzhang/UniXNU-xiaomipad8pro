#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""compositor-cost.sh's limits: compositor-cost.py INSTALLED-LINES NEW-LINES"""
import math
import re
import sys

INSTRUCTIONS = ["main_minsn", "worker_minsn"]
PER_FRAME = ["kernel_calls", "submits", "waits", "allocs", "maps", "transient_mib", "cache_cleans", "peak_transient_mib"]
SCRATCH_MIB, IDLE_MIB, LATE = 50, 4, 1.20
COMPILED_MIB = 16    # what a process may keep for having compiled its shaders itself; with their NIR kept it is about 58
STEADY = re.compile(r"_(cold|warm)$")    # the runs of a process that never stops drawing


def numbers(line):
    row = {k: float(v) for k, v in re.findall(r"(\w+)=(-?[\d.]+)(?=\s|$)", line)}
    if "passes" in row:
        row["cache_cleans"] = row["passes"] + row["flushes"]
    return row


def read(path):
    """(scene, frames in flight) -> the least of each number over the runs."""
    rows = {}
    with open(path) as lines:
        for line in lines:
            row = numbers(line)
            key = re.search(r"scene=(\w+)", line)[1], int(row["in_flight"])
            best = rows.setdefault(key, row)
            for name, value in row.items():
                best[name] = min(best.get(name, value), value)
    return rows


def limits(scene, flight, old):
    if STEADY.search(scene):
        for name, more in [("motion", SCRATCH_MIB), ("slow", SCRATCH_MIB), ("rest", IDLE_MIB)]:
            yield f"{name}_mib", old[f"{name}_mib"] + more
            yield f"{name}_heap_mib", old[f"{name}_heap_mib"] + IDLE_MIB
        yield "refused_left", 0    # BOs the kernel would not free while a job ran, and nobody asked again
        return
    if flight != 2:    # those run side by side
        for name in INSTRUCTIONS:
            yield name, old[name] * 1.02
    for name in PER_FRAME:
        # A twentieth of an event per frame, or of a MiB, is one event of the whole run.
        yield name, old[name] * 1.05 + 0.05
    yield "end_mib", old["end_mib"] + SCRATCH_MIB
    yield "peak_mib", old["peak_mib"] + SCRATCH_MIB
    if flight == 2:
        yield "idle_mib", old["idle_mib"] + IDLE_MIB
    yield "state_blocks", 0    # register blocks built although every pipeline and state has drawn before
    if scene == "capture":
        yield "early_captures", old["early_captures"]
        yield "ring_late_ms", old["ring_late_ms"] * LATE + 0.5


def compare(old, new):
    """(row, installed, new, limit, holds) of every limit."""
    for key in sorted(old):
        if key not in new:
            yield f"{key[0]}/{key[1]}", 0, 0, 0, False
            continue
        for name, limit in limits(*key, old[key]):
            was, now = old[key].get(name, math.nan), new[key].get(name, math.nan)    # nan: this engine does not count it
            yield f"{key[0]}/{key[1]} {name}", was, now, limit, now <= limit
    # Against the installed bundle alone a defect that both have passes. The new one's cold run against its own warm run does not.
    for scene, flight in sorted(old):
        if scene.endswith("_cold"):
            cold, warm = (scene, flight), (scene.removesuffix("_cold") + "_warm", flight)
            was, now = (side[cold]["rest_heap_mib"] - side[warm]["rest_heap_mib"] if cold in side and warm in side else math.nan
                        for side in (old, new))
            yield f"{scene}/{flight} heap over warm", was, now, COMPILED_MIB, now <= COMPILED_MIB


def main(argv):
    rows = list(compare(read(argv[1]), read(argv[2])))
    failed = sum(not row[4] for row in rows)
    print(f"{'row':32} {'installed':>10} {'new':>10} {'limit':>10}")
    for name, was, now, limit, holds in rows:
        print(f"{name:32} {was:10.2f} {now:10.2f} {limit:10.2f}{'' if holds else '  FAIL'}")
    print(f"COMPOSITOR COST {'FAIL' if failed or not rows else 'PASS'}: {failed} of {len(rows)} rows over their limit")
    return bool(failed or not rows)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
