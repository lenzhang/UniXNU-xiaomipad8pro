#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarize completed marker intervals from gb71-observe without running the benchmark."""
import argparse
import csv
import re


def histogram(row, cluster):
    for part in row["cpufreq"].split("|"):
        if part.strip().startswith(cluster + " "):
            bins = re.search(r"\bres_ms=([\d:,]+)", part)
            cap = re.search(r"\bmax_limited_ms=(\d+)", part)
            if bins and cap:
                return dict(tuple(map(int, pair.split(":"))) for pair in
                            bins[1].strip(",").split(",")), int(cap[1])
    raise ValueError(f"missing {cluster} residency or lease data at {row['marker']}")


def residency(start, stop, cluster):
    a, ca = histogram(start, cluster)
    b, cb = histogram(stop, cluster)
    delta = {f: b.get(f, 0) - a.get(f, 0) for f in a.keys() | b.keys()}
    total = sum(delta.values())
    if min(delta.values()) < 0 or cb < ca or not total:
        raise ValueError(f"reset or empty residency at {start['marker']}")
    return sum(f * t for f, t in delta.items()) / total, cb - ca


def window(a, b, scale, name):
    def diff(key):
        return int(b[key]) - int(a[key])

    wall = diff("uptime_ns") / 1e9
    system = diff("system_mach") * scale
    task = system + diff("user_mach") * scale
    perf, _ = residency(a, b, "c0")
    prime, limited = residency(a, b, "c1")
    # Use the same child and interval for both terms. An upload's runtime
    # describes an iteration, while markers span the entire workload.
    fraction = f"{100 * system / task:.2f}" if task > 0 else "NA"
    return (a["phase"], name, f"{wall:.2f}", f"{task:.2f}", f"{task/wall:.2f}",
            f"{system:.3f}", diff("faults"), diff("pageins"), diff("csw"),
            f"{perf:.1f}", f"{prime:.1f}", f"{limited/1000:.3f}", fraction)


def summarize(stream):
    scale = None
    for line in stream:
        if not line.startswith("#"):
            break
        m = re.search(r"mach_timebase=(\d+)/(\d+)", line)
        if m:
            scale = int(m[1]) / int(m[2]) / 1e9
    if scale is None:
        raise ValueError("missing observer timebase")
    rows = list(csv.DictReader((s for s in stream if not s.startswith("#")),
                               fieldnames=line.rstrip().split("\t"), delimiter="\t"))
    first = None
    for a, b in zip(rows, rows[1:]):
        if a["phase"] not in ("SC", "MC") or a["marker"] == "end":
            continue
        if first is None:
            first = a
        yield window(a, b, scale, a["marker"])
        if b["phase"] != a["phase"] or b["marker"] == "end":
            yield window(first, b, scale, "Total")
            first = None


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tsv", type=argparse.FileType("r"))
    print("Phase|Start|Wall s|CPU s|CPU/wall|Sys s|Faults|Pageins|Switches|Perf MHz|Prime MHz|Prime limited s|Sys % of task CPU")
    for row in summarize(parser.parse_args().tsv):
        print("|".join(map(str, row)))
