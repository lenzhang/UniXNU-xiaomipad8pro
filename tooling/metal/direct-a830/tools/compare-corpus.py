#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare two run-corpus.py results: compare-corpus.py BASE CANDIDATE [--all]

Prints newly failing functions, changed code hashes, and every variant more than 2 % worse in instructions, waves,
registers, memory instructions (cat6) or spills, by name (--all: without a limit per column). Exits 1 if a function newly
fails or if the two runs did not compile the same libraries, so an empty or missing table is never "no change".
"""
import collections
import sys
from pathlib import Path

COLUMNS = ("instrs", "waves", "full", "half", "cat6", "stp", "ldp")


def load(directory):
    functions = {}
    for path in sorted(Path(directory).glob("*.tsv")):
        for line in path.read_text(errors="replace").splitlines()[1:]:
            name, stage, result, layer, error, metrics = (line.split("\t") + [""] * 6)[:6]
            variants = {}
            for group in filter(None, metrics.split(";")):
                tag, _, values = group.partition(":")
                variants[tag] = dict(value.split("=") for value in values.split(","))
            functions[path.stem, name, stage] = (result, error or layer, variants)
    return functions


def worse(column, old, new):
    return new < .98 * old if column == "waves" else new > 1.02 * old


def main():
    show_all = "--all" in sys.argv
    base, candidate = [argument for argument in sys.argv[1:] if argument != "--all"]
    inputs = [{line.split("\t")[0]: line.split("\t")[1] for line in
               (Path(d) / "inputs.txt").read_text().splitlines()} for d in (base, candidate)]
    old, new = load(base), load(candidate)
    status = 0
    unequal = sorted(name for name in inputs[0].keys() | inputs[1].keys() if inputs[0].get(name) != inputs[1].get(name))
    tables = [{key[0] for key in side} for side in (old, new)]
    unequal += sorted(name for name in inputs[0].keys() | inputs[1].keys() | tables[0] | tables[1]
                      if (name in tables[0]) + (name in tables[1]) != 2 and name not in unequal)
    if unequal or old.keys() != new.keys():
        print("COMPARE FAIL: not the same corpus:", *(unequal or ["function lists differ"]))
        status = 1
    keys = [key for key in old if key in new]
    failing = [key for key in keys if old[key][0] == "OK" != new[key][0]]
    for key in failing:
        print("NEWLY FAILING", *key, new[key][1][:200])
    status |= bool(failing)
    pairs = [(key, tag, old[key][2][tag], new[key][2].get(tag)) for key in keys
             if old[key][0] == "OK" == new[key][0] for tag in old[key][2]]
    lost = [pair for pair in pairs if pair[3] is None]
    pairs = [pair for pair in pairs if pair[3] is not None]
    changed = [pair for pair in pairs if pair[2]["hash"] != pair[3]["hash"]]
    print(f"functions {len(keys)}, variants {len(pairs)}, newly failing {len(failing)}, newly compiling "
          f"{sum(old[k][0] != 'OK' == new[k][0] for k in keys)}, variants gone {len(lost)}, changed hash {len(changed)}",
          dict(collections.Counter(pair[0][0] for pair in changed)))
    for column in COLUMNS:
        values = [(pair, int(pair[2][column]), int(pair[3][column])) for pair in pairs]
        bad = [value for value in values if worse(column, *value[1:])]
        good = sum(worse(column, b, a) for _, a, b in values)
        before, after = (sum(value[i] for value in values) for i in (1, 2))
        print(f"{column}: {before} -> {after} ({100 * (after - before) / (before or 1):+.3f} %), "
              f"worse by more than 2 %: {len(bad)}, better: {good}")
        bad.sort(key=lambda value: -abs(value[2] - value[1]))
        for (key, tag, _, _), a, b in bad if show_all else bad[:8]:
            print("   ", *key, tag, a, "->", b)
    return status


if __name__ == "__main__":
    sys.exit(main())
