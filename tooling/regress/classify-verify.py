#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Classify an installed-boot verify (the kit launcher's verify(): judge-boot1, regress1, the cold reboot, judge-boot2,
regress2) from its log folder.

    python3 tooling/regress/classify-verify.py LOGD            one line: VERIFY-CLASS pass|test/env|review|incomplete: why
    python3 tooling/regress/classify-verify.py LOGD --rerun    the row ids a later read-back still has to answer

12-15: both pads ended VERIFY-FAIL only because regress1's ssh timed out in the banner exchange right after the first
disk boot (exit 255, or the installer's 69 "No SSH destination ready"), and the same rows passed minutes later. Such a
run is test/env, not a finding: every row regress1 failed or errored failed in ssh transport (no answer at all), each of
them PASSed in a later run of the same verify (regress2, or a rerun the post check makes: any LOGD/regressN.out with N
> 1), every later run reports RESULT PASS, and the boot reads and the cold reboot passed. Anything else (a row that
answered and failed, a timeout, a row never read again, a failed boot read) requires review. Missing judgments and
an initial transport STOP with no row results leave the verify incomplete.

Exit 0 for pass and test/env, 1 for review, 2 for incomplete or unreadable logs.
"""
import importlib.util
import re
import sys
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("run_regress", HERE / "run-regress.py")
_runner = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_runner)
TRANSPORT = _runner.TRANSPORT   # one definition of "no answer at all", shared with the runner's retry
ROW = re.compile(r"^(PASS|FAIL|SKIP|TIMEOUT|ERROR)\s+(\S+)\s+row .*?: (.*)$")
RESULT = re.compile(r"^RESULT (PASS|FAIL)(?:\s|$)")
FAILURE_COUNT = re.compile(r"\b(FAIL|TIMEOUT|ERROR)=(\d+)\b")


def transport(detail):
    return bool(re.match(r"(ssh exit (69|255)\b|the tablet did not answer the need read \(exit (69|255)\))", detail)
                and TRANSPORT.search(detail))


def read_run(path):
    """Read the rows, STOP lines, aggregate result and failure counts of one run-regress.py output."""
    rows, stops, result, counts = {}, [], None, {}
    for line in path.read_text(errors="replace").splitlines():
        match = ROW.match(line)
        if match:
            rows[match[2]] = (match[1], match[3])
        elif line.startswith("STOP: "):
            stops.append(line[6:])
        elif (summary := RESULT.match(line)) and result != "FAIL":
            result = summary[1]
            counts = {status: int(count) for status, count in FAILURE_COUNT.findall(line.split(";", 1)[0])}
    return rows, stops, result, counts


def classify(logd):
    """(class, why, rerun ids)."""
    logd = Path(logd)
    first = logd / "regress1.out"
    if not first.exists():
        return None, f"no regress1.out in {logd}", []
    rows, stops, result, counts = read_run(first)
    bad = {row: detail for row, (status, detail) in rows.items() if status in ("FAIL", "TIMEOUT", "ERROR")}
    later = sorted((p for p in logd.glob("regress*.out") if re.fullmatch(r"regress([2-9]|[1-9]\d+)\.out", p.name) and p.is_file()),
                   key=lambda p: int(re.sub(r"\D", "", p.name)))
    passed, later_bad = set(), []
    second = logd / "regress2.out"
    incomplete = [] if second in later else ["missing regress2.out"]
    for path in later:
        later_rows, later_stops, later_result, _ = read_run(path)
        passed |= {row for row, (status, _) in later_rows.items() if status == "PASS"}
        if path == second and later_result is None:
            incomplete.append("regress2.out ended without a RESULT")
        elif later_result != "PASS":
            later_bad.append(f"{path.stem} {later_result or 'no RESULT'}" + (f" ({later_stops[0][:80]})" if later_stops else ""))
    gates = []
    for name in ("judge-boot1.txt", "judge-boot2.txt"):
        path = logd / name
        judgment = path.read_text(errors="replace").split("\n", 1)[0] if path.is_file() else ""
        if re.search(r"\bFAIL\b", judgment):
            gates.append(f"{name} FAIL")
        elif not re.search(r"\bPASS\b", judgment):
            incomplete.append(f"no boot judgment in {name}")
    cold = logd / "cold-reboot.txt"
    cold_result = cold.read_text(errors="replace") if cold.is_file() else ""
    if re.match(r"cold-reboot-ssh FAIL\b", cold_result):
        gates.append("cold reboot FAIL")
    elif not re.match(r"cold-reboot-ssh PASS\b", cold_result):
        incomplete.append("no cold reboot judgment in cold-reboot.txt")
    lost = {row for row, detail in bad.items() if rows[row][0] == "ERROR" and transport(detail)}
    answered = sorted(bad.keys() - lost)
    other_stops = [text for text in stops if not transport(text)]
    rerun = sorted(lost - passed)
    if not rows and result is None and stops and not other_stops:
        incomplete.append("regress1 stopped on an unanswered need read before any rows ran")
    if incomplete:
        return "incomplete", "; ".join(incomplete + gates), rerun
    if result is None and not stops:
        return "review", "regress1 ended without a RESULT or a STOP line", rerun
    if result == "PASS" and not bad and not stops and not gates and not later_bad:
        return "pass", "regress1 and the boot reads passed", []
    why = []
    printed = Counter(status for status, _ in rows.values())
    if result == "FAIL" and (not bad or any(count > printed[status] for status, count in counts.items())):
        why.append("regress1 RESULT FAIL includes a failure absent from the row output")
    if answered:
        why.append("rows that answered and failed: " + ", ".join(f"{row} ({rows[row][0]})" for row in answered))
    if other_stops:
        why.append("STOP: " + other_stops[0][:120])
    if rerun:
        why.append("ssh-lost rows not passed in a later run: " + ", ".join(rerun))
    why += gates + [f"later run {text}" for text in later_bad]
    if why:
        return "review", "; ".join(why), rerun
    parts = []
    if lost:
        parts.append(f"{len(lost)} regress1 row(s) lost in ssh transport ({', '.join(sorted(lost))}), each PASSed in a later run")
    if stops:
        parts.append("regress1 stopped on an unanswered need read")
    return "test/env", "; ".join(parts) + "; the boot reads and the cold reboot passed", []


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    rerun = "--rerun" in args
    args = [a for a in args if a != "--rerun"]
    if len(args) != 1:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    kind, why, ids = classify(args[0])
    if kind is None:
        print(f"VERIFY-CLASS unreadable: {why}")
        return 2
    if kind == "incomplete":
        print(f"VERIFY-CLASS incomplete: {why}")
        return 2
    if rerun:
        print(" ".join(ids))
        return 0
    print(f"VERIFY-CLASS {kind}: {why}")
    return 1 if kind == "review" else 0


if __name__ == "__main__":
    sys.exit(main())
