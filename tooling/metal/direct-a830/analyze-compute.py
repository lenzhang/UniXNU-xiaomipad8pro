#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Summarize PIANO_DIRECT_TRACE_COMPUTE=1 logs. Byte counts are cache requests."""
import argparse
import csv
from collections import Counter, defaultdict
from pathlib import Path
import sys


COLUMNS = ("pipelines", "static_inputs", "static_isam", "ibs", "dispatches",
           "inputs", "isam", "cached_dispatches", "waits", "retired_ibs",
           "publish_bytes", "acquire_bytes", "pipelined", "dependencies", "explicit_barriers",
           "timed_waits", "wait_ns")


def analyze(lines, tag=None):
    rows = defaultdict(Counter)
    workload = "other"
    prefix = 0
    for line in lines:
        if line.startswith("  Running "):
            workload = line.strip()[len("Running "):]
        if not line.startswith(("direct-pipeline ", "direct-ib ", "direct-retire ",
                                "direct-pending ", "direct-dispatch ")):
            continue
        if line.startswith("direct-pending "):
            print(line.rstrip(), file=sys.stderr)
            continue
        if line.startswith("direct-dispatch "):
            # Count only actual fast frames. A dependency-free dispatch may
            # still start an IB or use a shader that needs serial framing.
            if " pipelined=1 " in line:
                rows[workload]["pipelined"] += 1
            if " first=0 " in line and " dependency=1 " in line:
                rows[workload]["dependencies"] += 1
                rows[workload]["explicit_barriers"] += int(" barrier=1 " in line)
            if tag is not None and line.startswith(f"direct-dispatch tag={tag} "):
                print(line.rstrip(), file=sys.stderr)
            continue
        kind, *parts = line.split()
        fields = dict(p.split("=", 1) for p in parts if "=" in p)
        row = rows[workload]
        if kind == "direct-pipeline":
            inputs = int(fields["bindings"], 16) & ~int(fields["writes"], 16)
            row.update(pipelines=1, static_inputs=inputs.bit_count(),
                       static_isam=int(fields["isam"], 16).bit_count())
        elif kind == "direct-ib":
            if int(fields["tag"]) == tag:
                print(f"{workload}, {prefix} preceding dispatches", file=sys.stderr)
                print(line.rstrip(), file=sys.stderr)
            count = int(fields["dispatches"])
            prefix += count
            row.update(ibs=1, dispatches=count, inputs=int(fields["readonly"]),
                       isam=int(fields["isam"]), cached_dispatches=int(fields["cached"]),
                       publish_bytes=int(fields["publish"]))
        else:
            if "wait_ns" in fields:
                row.update(timed_waits=1, wait_ns=int(fields["wait_ns"]))
                if tag is not None and fields.get("last_tag") == str(tag):
                    print(line.rstrip(), file=sys.stderr)
            row.update(waits=1, retired_ibs=int(fields["count"]),
                       acquire_bytes=int(fields["acquire"]))
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--tag", type=int, help="show the launches of one compute IB on stderr")
    options = parser.parse_args()
    with options.log.open(encoding="utf-8", errors="replace") as log:
        rows = analyze(log, options.tag)
    if not rows:
        parser.error("no Direct compute trace records found")
    total = sum(rows.values(), Counter())
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(("workload", *COLUMNS))
    for name, row in [*rows.items(), ("total", total)]:
        writer.writerow((name, *(row[key] for key in COLUMNS)))
    if total["retired_ibs"] != total["ibs"]:
        print("Incomplete retirement. Check failed waits, rejected submits and truncated logs.",
              file=sys.stderr)


if __name__ == "__main__":
    main()
