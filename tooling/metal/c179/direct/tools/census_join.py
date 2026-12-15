#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Rank Metal calls by count and join them with their Direct implementation status."""

import argparse
import csv
import re
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path


PROTOCOLS = {
    "cmdbuf": "MTLCommandBuffer",
    "render": "MTLRenderCommandEncoder",
    "compute": "MTLComputeCommandEncoder",
    "blit": "MTLBlitCommandEncoder",
    "device": "MTLDevice",
    "queue": "MTLCommandQueue",
    "texture": "MTLTexture",
    "buffer": "MTLBuffer",
    "library": "MTLLibrary",
    "function": "MTLFunction",
    "event": "MTLSharedEvent",
    "heap": "MTLHeap",
    "pipeline": "MTLRenderPipelineState",
}
MATRIX_COLUMNS = (
    "protocol", "selector", "translator", "translator_ref", "direct", "direct_ref", "gap",
)
CALL_LINE = re.compile(r"census\s+([+-]?[0-9]+)\s+call\s+(\S+)\s+(\S+)\s+(<[^<>\t]+>)")


@dataclass
class CallTotal:
    calls: int = 0
    callers: set = field(default_factory=set)


def read_matrix(path):
    with path.open(encoding="utf-8", newline="") as matrix:
        rows = csv.DictReader(matrix, delimiter="\t", quoting=csv.QUOTE_NONE)
        fields = rows.fieldnames or ()
        missing = [column for column in MATRIX_COLUMNS if column not in fields]
        if missing:
            raise ValueError(f"{path}: matrix header missing columns: {', '.join(missing)}")
        return {
            (row["protocol"], row["selector"]): "GAP" if row["gap"] == "GAP" else "ok"
            for row in rows
        }


def read_censuses(paths):
    totals = defaultdict(CallTotal)
    for path in paths:
        with path.open(encoding="utf-8") as census:
            for line in census:
                match = CALL_LINE.fullmatch(line.rstrip())
                if match is None:
                    continue
                count, kind, selector, caller = match.groups()
                total = totals[PROTOCOLS.get(kind, "?"), selector]
                total.calls += int(count)
                total.callers.add(caller)
    return totals


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--matrix", required=True, type=Path, help="selector matrix TSV")
    parser.add_argument("census", nargs="+", type=Path, help="census file(s)")
    parser.add_argument("--all", action="store_true", help="include calls with status ok")
    args = parser.parse_args()

    try:
        matrix = read_matrix(args.matrix)
        totals = read_censuses(args.census)
    except (OSError, ValueError) as error:
        parser.error(str(error))

    print("protocol\tselector\tcalls\tstatus\tcallers")
    ranking = sorted(totals.items(), key=lambda item: (-item[1].calls, item[0]))
    for (protocol, selector), total in ranking:
        status = "unmapped" if protocol == "?" else matrix.get((protocol, selector), "unmapped")
        if args.all or status != "ok":
            callers = sorted(total.callers, key=lambda caller: caller[1:-1])
            print(protocol, selector, total.calls, status, ",".join(callers), sep="\t")


if __name__ == "__main__":
    main()
