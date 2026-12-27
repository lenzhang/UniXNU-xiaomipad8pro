#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The Dawn cases behind the browser's copy and bundle problems, run alone and after each other, and joined.

  cases.py write RUN DIR            case files for `conformance.py run --cases` and the runs to make with them; RUN is any
                                    saved dawn-end2end run and gives the listing
  cases.py join [--oracle RUN] [--json FILE] [--all] REVISION=RUN...

A case is its suite, test, first 100 parameter characters and gtest index, as in conformance.py. join takes a case for run
alone if its process ran nothing else, and after others if it did, whichever way the run was started. It never mixes two
revisions or two targets. Each case then has one outcome:

  pass            passed alone and after others
  always          failed both ways
  after-others    passed alone, failed after others: state or order
  alone           failed alone, passed after others
  unstable        passed and failed in the same way of running
  not-run-alone / not-run-after-others    the other way passed; the case is not closed
  fails-alone-only-run / fails-after-others-only-run    failed the one way it ran
  not-run, skip

With --oracle, cases that do not pass there are left out and counted. Exits with 1 unless every case passes both ways."""
import argparse
import collections
import fnmatch
import json
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent.parent))
import conformance  # noqa: E402

BAD = conformance.BAD


def manifest():
    return json.loads((HERE / "cases.json").read_text())


def suite_spec(name):
    return json.loads((HERE.parent.parent / "suites" / f"{name}.json").read_text())


def listing(run):
    """The case ids of RUN's own listing, in the order one process runs them."""
    suite = conformance.side_suite(suite_spec(manifest()["suite"]), run)
    return [suite.norm(line) for line in pathlib.Path(run, "list-actual.txt").read_text().splitlines() if line]


def select(cases):
    """({problem: its cases}, {sequence: its cases}) in the order of the listing. A name that finds nothing is an error."""
    book, problems, sequences = manifest(), {}, {}
    for name, problem in book["problems"].items():
        for pattern in problem["cases"]:
            if not fnmatch.filter(cases, pattern):
                raise SystemExit(f"{name}: no case matches {pattern}")
        problems[name] = [case for case in cases if any(fnmatch.fnmatchcase(case, pattern) for pattern in problem["cases"])]
    for name, sequence in book["sequences"].items():
        ends = [sequence["from"], sequence["to"]]
        if any(cases.count(end) != 1 for end in ends) or cases.index(ends[0]) >= cases.index(ends[1]):
            raise SystemExit(f"{name}: its ends are not in the listing, or not in this order")
        sequences[name] = cases[cases.index(ends[0]):cases.index(ends[1]) + 1]
    return problems, sequences


def write(run, folder):
    problems, sequences = select(listing(run))
    folder = pathlib.Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    runs = []
    for name, cases in problems.items():
        runs += [(name, "alone", cases, 1), (name, "after-others", cases, len(cases))]
    runs += [(name, "sequence", cases, len(cases)) for name, cases in sequences.items()]
    print(f"# {len(set().union(*problems.values(), *sequences.values()))} cases; add --target, --bin-root and --run-id")
    for name, way, cases, size in runs:
        file = folder / f"{name}.cases"
        file.write_text("\n".join(cases) + "\n")
        print(f"conformance.py run --suite dawn-end2end.json --cases {file.name} --shard-size {size} --run-dir {name}-{way}")


def observations(run):
    """(target, [(case, alone, status)]) of a saved run and of the case-alone attempts of its triage."""
    suite = conformance.side_suite(suite_spec(manifest()["suite"]), run)
    records, meta, triage = conformance.load_results(run, suite)
    population = collections.Counter(record["shard"] for record in records.values())
    seen = [(case, population[record["shard"]] == 1, record["status"]) for case, record in records.items()]
    seen += [(case, True, record["status"]) for case, attempts in triage.items() for record in attempts if record.get("mode") == "solo"]
    return meta.get("target", "?"), seen


def outcome(alone, after):
    """The one word for the statuses a case had alone and after others."""
    sides = []
    for statuses in (alone, after):
        ran = {status in BAD for status in statuses if status in (*BAD, "pass")}
        sides.append("unstable" if len(ran) == 2 else {True: "fail", False: "pass"}[ran.pop()] if ran else None)
    if "unstable" in sides:
        return "unstable"
    if sides == [None, None]:
        return "skip" if alone or after else "not-run"
    return {("pass", "pass"): "pass", ("fail", "fail"): "always", ("pass", "fail"): "after-others", ("fail", "pass"): "alone",
            (None, "pass"): "not-run-alone", ("pass", None): "not-run-after-others",
            ("fail", None): "fails-alone-only-run", (None, "fail"): "fails-after-others-only-run"}[tuple(sides)]


def join(runs, oracle=None):
    """({(revision, target): {case: (outcome, alone, after)}}, the cases the oracle leaves out)"""
    problems, sequences = select(listing(runs[0][1]))
    wanted = dict.fromkeys(case for cases in (*problems.values(), *sequences.values()) for case in cases)
    left_out = set()
    if oracle:
        passed = {case for case, _, status in observations(oracle)[1] if status == "pass"}
        left_out = wanted.keys() - passed
    seen = {}
    for revision, run in runs:
        target, found = observations(run)
        table = seen.setdefault((revision, target), {case: ([], []) for case in wanted if case not in left_out})
        for case, alone, status in found:
            if case in table:
                table[case][0 if alone else 1].append(status)
    return {key: {case: (outcome(*ways), *ways) for case, ways in table.items()} for key, table in seen.items()}, left_out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("write")
    command.add_argument("run")
    command.add_argument("folder")
    command = commands.add_parser("join")
    command.add_argument("--oracle")
    command.add_argument("--json")
    command.add_argument("--all", action="store_true", help="name the cases that were not run, too")
    command.add_argument("runs", nargs="+", metavar="REVISION=RUN")
    options = parser.parse_args()
    if options.command == "write":
        write(options.run, options.folder)
        return 0
    runs = [tuple(argument.split("=", 1)) for argument in options.runs]
    if any(len(run) != 2 for run in runs):
        parser.error("a run is REVISION=RUN")
    joined, left_out = join(runs, options.oracle)
    for (revision, target), table in joined.items():
        count = collections.Counter(word for word, _, _ in table.values())
        print(f"{revision} on {target}: " + ", ".join(f"{n} {word}" for word, n in count.most_common()) +
              f"; of {len(table)}, {len(left_out)} more do not pass on the oracle")
        for case, (word, alone, after) in table.items():
            if word not in ("pass", "skip") and (options.all or not word.startswith("not-run")):
                print(f"  {word}: {case}  alone {','.join(alone) or '-'}  after others {','.join(after) or '-'}")
    if options.json:
        pathlib.Path(options.json).write_text(json.dumps([
            {"revision": revision, "target": target, "case": case, "outcome": word, "alone": alone, "after_others": after}
            for (revision, target), table in joined.items() for case, (word, alone, after) in table.items()], indent=1))
    return 0 if all(word == "pass" for table in joined.values() for word, _, _ in table.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
