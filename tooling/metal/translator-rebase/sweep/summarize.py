#!/usr/bin/env python3
"""Summarize typed first outcomes and per-function transitions for an A830 corpus."""
import argparse
import csv
import json
from collections import Counter, defaultdict
from pathlib import Path

from run import read_jsonl


def outcome(row):
    result = row["result"]
    status = result["outcome"]
    if row.get("blocked_at_library"):
        status = f"library/{status}"
    feature = result.get("feature") or ""
    cause = result.get("cause") or ""
    symbol = result.get("symbol") or ""
    # The intrinsic spelling is the repair unit when the typed refusal is UnknownIntrinsic.
    if feature == "UnknownIntrinsic" and symbol:
        cause = symbol
    return status, feature, cause, result.get("needs", "")


def load(directory, libraries):
    functions = {}
    library_rows = {}
    excluded = Counter()
    for sha in libraries:
        file = directory / f"{sha}.jsonl"
        if not file.exists():
            continue
        rows = read_jsonl(file)
        assert rows[0]["phase"] == "library", file
        library_rows[sha] = rows[0]
        for row in rows[1:]:
            if row["phase"] == "excluded":
                excluded[row["stage"]] += 1
            elif row["phase"] == "finish":
                key = sha, row["index"]
                assert key not in functions, key
                functions[key] = row
            else:
                raise ValueError(row)
    return functions, library_rows, excluded


def tsv(path, fields, rows):
    with path.open("w", newline="") as file:
        writer = csv.writer(file, delimiter="\t")
        writer.writerow(fields)
        writer.writerows(rows)


def summarize(name, raw, libraries, output):
    functions, library_rows, excluded = raw
    populations = defaultdict(Counter)
    causes = defaultdict(Counter)
    families = defaultdict(Counter)
    for (sha, _), row in functions.items():
        key = outcome(row)
        populations["all"][key[0]] += 1
        populations[row["stage"]][key[0]] += 1
        populations[libraries[sha]["source"]][key[0]] += 1
        if key[0] != "pass":
            causes[key][sha] += 1
            if key[1].startswith("Lowering("):
                families[key[1]][sha] += 1
    for key, counter in populations.items():
        populations[key]["total"] = sum(counter.values())
    ref_counts = [(sum(counts.values()), len(counts), *key) for key, counts in causes.items()]
    header = ("functions", "libraries", "outcome", "feature", "cause", "needs")
    tsv(output / f"{name}-by-functions.tsv", header,
        sorted(ref_counts, key=lambda row: (-row[0], -row[1], row[2:])))
    tsv(output / f"{name}-by-libraries.tsv", header,
        sorted(ref_counts, key=lambda row: (-row[1], -row[0], row[2:])))
    tsv(output / f"{name}-lowering.tsv", ("family", "functions", "libraries"),
        sorted((key, sum(counts.values()), len(counts)) for key, counts in families.items()))
    tsv(output / f"{name}-library-counts.tsv",
        ("sha", "source", "library", "stage_functions", "passes", "parse_us", "library_outcome"),
        ((sha, lib["source"], lib["logical"], totals[sha], passes[sha], entry.get("parse_us"),
          entry.get("result", {}).get("outcome"))
         for totals, passes in [(Counter(sha for sha, _ in functions),
                                 Counter(sha for (sha, _), row in functions.items()
                                         if outcome(row)[0] == "pass"))]
         for sha, entry in library_rows.items() for lib in [libraries[sha]]))
    tsv(output / f"{name}-per-library-causes.tsv", (*header[2:], "functions", "sha", "library"),
        ((*key, count, sha, libraries[sha]["logical"]) for key, counts in sorted(causes.items())
         for sha, count in counts.most_common()))
    timings = sorted(((row["compile_us"], row["total_us"], sha, row["stage"], row["name"],
                       outcome(row)[0], libraries[sha]["logical"])
                      for (sha, _), row in functions.items() if "compile_us" in row),
                     reverse=True)
    tsv(output / f"{name}-timings.tsv",
        ("compile_us", "total_us", "sha", "stage", "name", "outcome", "library"), timings)
    parser_errors = Counter(outcome(row) for row in library_rows.values() if "result" in row)
    tsv(output / f"{name}-parser-errors.tsv", ("libraries", *header[2:]),
        ((count, *key) for key, count in parser_errors.most_common()))
    for mode, index in (("compile", 0), ("total", 1)):
        ordered = sorted(row[index] for row in timings)
        if ordered:
            populations[f"{mode}_us"] = {f"p{p}": ordered[(len(ordered) - 1) * p // 100]
                                         for p in (50, 90, 95, 99, 100)}
    return dict(libraries=len(library_rows), parsed_libraries=len(library_rows) - sum(parser_errors.values()),
                excluded_stages=excluded, outcomes=populations)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("before", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--after", type=Path)
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True)
    libraries = {row["sha"]: row for row in read_jsonl(args.corpus / "libraries.jsonl")}
    before = load(args.before, libraries)
    result = {"before": summarize("before", before, libraries, args.output)}
    if args.after:
        after = load(args.after, libraries)
        result["after"] = summarize("after", after, libraries, args.output)
        first, second = before[0], after[0]
        transitions = Counter()
        changed = []
        missing = ("missing", "", "", "")
        for key in sorted(first.keys() | second.keys()):
            left = outcome(first[key]) if key in first else missing
            right = outcome(second[key]) if key in second else missing
            transitions[left[0], right[0]] += 1
            if left != right:
                sha, index = key
                function = (second.get(key) or first[key])["name"]
                changed.append((sha, libraries[sha]["logical"], index, function, *left, *right))
        columns = ["outcome", "feature", "cause", "needs"]
        tsv(args.output / "changes.tsv", ("sha", "library", "index", "name",
            *(f"{phase}_{col}" for phase in ("before", "after") for col in columns)), changed)
        result["transitions"] = {f"{left} → {right}": n for (left, right), n in transitions.items()}
    summary = json.dumps(result, ensure_ascii=False, indent=2, sort_keys=True)
    (args.output / "summary.json").write_text(summary + "\n")
    print(summary)


if __name__ == "__main__":
    main()
