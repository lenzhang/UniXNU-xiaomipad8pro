#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Recount one run-corpus directory or compare two completed runs on equal inputs."""
import argparse
import collections
import json
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent / "corpus"))
from inventory import DEFAULT, RT, digest, encode
from score import COLUMNS, HEADER, accounting, differences, directory_counts, reconcile, totals


def load(directory, manifest):
    """Recount the TSVs. Neither a saved summary nor two identical omissions prove coverage."""
    meta = json.loads((directory / "run.json").read_bytes())
    faults = []
    if digest(encode(manifest)) != meta["manifest"]:
        faults.append("manifest digest mismatch")
    if manifest["default"] != DEFAULT or manifest["rt_pattern"] != RT:
        faults.append("unknown specialization or RT criterion")
    if not manifest["libraries"] or manifest["errors"] or meta["issues"]:
        faults.append("incomplete inventory or run")
    print(directory.name, meta["compiler"], "wall_ns", meta["wall_ns"], "manifest", meta["manifest"])
    print("inventory", json.dumps(directory_counts(manifest["libraries"]), sort_keys=True))
    functions = {}
    wanted = set()
    for lib in manifest["libraries"]:
        if lib["state"] != "ok" or lib["count"] != len(lib["entries"]):
            faults.append(f"{lib['path']} {lib['state']} count={lib['count']}")
        for alternate in (False, True) if lib["options"] else (False,):
            name = lib["table"] + ("+options" if alternate else "")
            if name in wanted or Path(name).name != name:
                raise ValueError(f"ambiguous table {name}")
            wanted.add(name)
            table = meta["tables"].get(name)
            path = directory / (name + ".tsv")
            absence = "missing"
            if not table or table["faults"]:
                faults.append(f"{name} incomplete")
                path = directory / "incomplete" / path.name
                if table and any(s["status"] < 0 for s in table["shards"]):
                    absence = "crash"
            lines = path.read_text().splitlines() if path.is_file() else []
            if not lines or lines[0].split("\t")[:6] != HEADER.split("\t"):
                faults.append(f"{name} missing table or bad header")
            rows, issues = reconcile(lib, alternate, lines[1:], absence=absence)
            faults.extend(f"{name} {issue}" for issue in issues)
            if table and (table["expected"], table["observed"]) != accounting(lib, alternate, lines[1:]):
                faults.append(f"{name} inconsistent row count")
            for r in rows:
                functions[name, r["ordinal"], r["option"]] = r
    for extra in (set(meta["tables"]) | {p.stem for p in directory.glob("*.tsv")}) - wanted:
        faults.append(f"unexpected table {extra}")
    for group in ("default", "alternate"):
        count = totals([r for r in functions.values() if r["specialization"] == group])
        rt = count["non_rt"]
        print(f"{group} raw={count['raw']} eligible={count['eligible']} passed={count['passed']} "
              f"non-RT={rt['passed']}/{rt['eligible']}", dict(count["categories"]))
    for fault in faults:
        print("INCOMPLETE", directory.name, fault)
    return functions, bool(faults)


def worse(column, old, new):
    return new < .98 * old if column == "waves" else new > 1.02 * old


def describe(key, row):
    label = "" if row["label"] is None else f"#{row['label']} set={row['option']}"
    return f"{key[0]} {row['symbol']}{label} {row['stage']} ordinal={row['ordinal']} {row['path']}"


def compare(old, new, show_all, incomplete):
    failing, repaired = [], []
    pairs, lost = [], []
    affected = collections.Counter()
    for key, before in old.items():
        after = new[key]
        name = describe(key, before)
        if before["category"] == "pass" != after["category"]:
            failing.append(key)
            affected[after["family"], "lost"] += 1
            print("NEWLY FAILING", name, after["category"], after["layer"], after["reason"])
        elif before["category"] != "pass" == after["category"] and not incomplete:
            repaired.append(key)
            affected[after["family"], "repaired"] += 1
            print("NEWLY COMPILING", name, before["layer"], before["reason"])
        elif before["category"] == after["category"] == "pass":
            for tag, base in before["variants"].items():
                if tag in after["variants"]:
                    pairs.append((key, tag, base, after["variants"][tag]))
                else:
                    lost.append(key)
                    print("VARIANT GONE", name, tag)
    if affected:
        print("affected families", dict(affected))
    if incomplete:
        print("COMPARE FAIL: incomplete evidence, comparison withheld")
        return 1
    changed = [pair for pair in pairs if pair[2]["hash"] != pair[3]["hash"]]
    print(f"functions {len(old)}, variants {len(pairs)}, newly failing {len(failing)}, newly compiling "
          f"{len(repaired)}, variants gone {len(lost)}, changed hash {len(changed)}",
          dict(collections.Counter(old[pair[0]]["family"] for pair in changed)))
    for column in COLUMNS:
        values = [(pair, pair[2][column], pair[3][column]) for pair in pairs]
        bad = [value for value in values if worse(column, *value[1:])]
        good = sum(worse(column, b, a) for _, a, b in values)
        before, after = (sum(value[i] for value in values) for i in (1, 2))
        print(f"{column}: {before} -> {after} ({100 * (after - before) / (before or 1):+.3f} %), "
              f"worse by more than 2 %: {len(bad)}, better: {good}")
        bad.sort(key=lambda value: -abs(value[2] - value[1]))
        for (key, tag, _, _), a, b in bad if show_all else bad[:8]:
            print("   ", describe(key, old[key]), tag, a, "->", b)
    return int(bool(failing))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("candidate", type=Path, nargs="?")
    parser.add_argument("--all", action="store_true", help="show all cost regressions")
    args = parser.parse_args()
    try:
        base = json.loads((args.base / "manifest.json").read_bytes())
        if not args.candidate:
            return int(load(args.base, base)[1])
        candidate = json.loads((args.candidate / "manifest.json").read_bytes())
        if base != candidate:
            print("COMPARE FAIL: not the same corpus", *differences(base, candidate), sep="\n")
            return 1
        old, a = load(args.base, base)
        new, b = load(args.candidate, candidate)
        return compare(old, new, args.all, a or b)
    except (OSError, ValueError, KeyError, TypeError) as exc:
        print("COMPARE FAIL: incomplete evidence", exc)
        return 1


if __name__ == "__main__":
    sys.exit(main())
