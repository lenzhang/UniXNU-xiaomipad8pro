#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Admit a failed install-verify regress1 when every failing row is one of the unit's adjudicated known rows.

    python3 tooling/regress/verify-waivers.py UNIT REGRESS1_OUT [--table known-verify-waivers.tsv]

The kit launcher's verify() calls this only after run-regress.py returned non-zero. Exit 0 (VERIFY-WAIVED) when the output
has a RESULT line, no STOP line, at least one failing row, its FAIL/TIMEOUT/ERROR counts match the failing rows read, and
every failing row is listed for UNIT in the table. Anything else exits 1 (VERIFY-NOT-WAIVED) and the verify fails as before.
"""
import argparse
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROW = re.compile(r"^(PASS|FAIL|SKIP|TIMEOUT|ERROR)\s+(\S+)\s+row .*?: (.*)$")
RESULT = re.compile(r"^RESULT (PASS|FAIL)(?:\s|$)")
FAILURE_COUNT = re.compile(r"\b(FAIL|TIMEOUT|ERROR)=(\d+)\b")
FAILING = ("FAIL", "TIMEOUT", "ERROR")


def load_table(path):
    table = {}
    for line in Path(path).read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        unit, row, cls, evidence = (line.split("\t") + ["", "", "", ""])[:4]
        table.setdefault(unit, {})[row] = (cls, evidence)
    return table


def judge(unit, text, table):
    """(waived, message)."""
    failing, result, counts, stops = {}, None, None, []
    for line in text.splitlines():
        if (match := ROW.match(line)):
            if match[1] in FAILING:
                failing[match[2]] = match[1]
        elif line.startswith("STOP: "):
            stops.append(line[6:])
        elif (summary := RESULT.match(line)):
            result = summary[1]
            counts = sum(int(n) for _, n in FAILURE_COUNT.findall(line.split(";", 1)[0]))
    if stops:
        return False, f"STOP in regress1 ({stops[0][:120]})"
    if result is None:
        return False, "no RESULT line in regress1"
    if not failing:
        return False, f"RESULT {result} with no failing row read (the run failed for another reason)"
    if counts != len(failing):
        return False, f"RESULT counts {counts} failing rows, {len(failing)} read"
    known = table.get(unit, {})
    other = sorted(row for row in failing if row not in known)
    if other:
        return False, f"{unit}: failing rows not waived: {', '.join(other)}"
    return True, f"{unit}: only known rows failed: " + "; ".join(f"{row} ({known[row][0]}; {known[row][1]})" for row in sorted(failing))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("unit")
    parser.add_argument("regress_out", type=Path)
    parser.add_argument("--table", type=Path, default=HERE / "known-verify-waivers.tsv")
    args = parser.parse_args()
    try:
        text = args.regress_out.read_text(errors="replace")
    except OSError as error:
        print(f"VERIFY-NOT-WAIVED {args.unit}: cannot read {args.regress_out}: {error}")
        return 1
    waived, message = judge(args.unit, text, load_table(args.table))
    print(f"VERIFY-{'WAIVED' if waived else 'NOT-WAIVED'} {message}")
    return 0 if waived else 1


if __name__ == "__main__":
    sys.exit(main())
