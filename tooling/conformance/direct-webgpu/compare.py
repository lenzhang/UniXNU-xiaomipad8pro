#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Judge saved results of the WebGPU workload against reference.py and join them by case.

  compare.py [--skip FEATURE]... [--json FILE] [LABEL=]RESULT.json...

A case passes when every round gave exactly the expected bytes, the sentinel around them included. Each other outcome is a
failure with a class: error, missing-api, missing-case, all-zero, swapped-stride, stale, wrong-bytes, wrong-size. A case
that needs a feature the client does not have fails as missing-api too, unless --skip names the feature; skips are counted
and named. Only Dawn's own client may leave out presentation. A run of selected cases (only=) is judged on those and says so. Exits with 1 if anything failed."""
import argparse
import json
import statistics
import sys

import reference


def classify(case, name, want, got):
    """(class, detail) for one output, or None if it is right."""
    if got is None:
        return "missing-case", f"no output {name}"
    if got == want:
        return None
    expected, actual = reference.dense(want), reference.dense(got)
    if len(expected) != len(actual):
        return "wrong-size", f"{name}: {len(actual)} bytes instead of {len(expected)}"
    bad = [i for i in range(len(expected)) if expected[i] != actual[i]]
    where = f"{name}: {len(bad)} of {len(expected)} bytes, first at {bad[0]}: {actual[bad[0]]:02x} instead of {expected[bad[0]]:02x}"
    used = [i for i in range(len(expected)) if expected[i] != reference.SENTINEL]
    if any(expected[i] for i in used) and not any(actual[i] for i in used):
        return "all-zero", where
    if any(variant.get(name) == got for variant in reference.wrong().get(case, [])):
        return "swapped-stride", where
    if parts := reference.PARTS.get(case):
        size = len(expected) // parts
        cut = lambda data: [data[i * size:(i + 1) * size] for i in range(parts)]
        wanted, given = cut(expected), cut(actual)
        for i in range(parts):
            for j in range(parts):
                if given[i] != wanted[i] and given[i] == wanted[j]:
                    return "stale", f"{where}; part {i} holds part {j}"
    return "wrong-bytes", where


def judge(result, skip=()):
    """{case: (class, detail)}; the class is pass, skip or a failure."""
    expected, verdicts = reference.expected(), {}
    allowed = set(skip) | ({"presentation"} if result.get("client") == "dawn" else set())
    missing = result.get("missing", ["the list of interfaces"])
    if missing:
        verdicts["interfaces"] = ("missing-api", ", ".join(missing))
    if result.get("lost"):
        verdicts["device"] = ("error", f"device lost: {result['lost']}")
    selected = result.get("only") or expected
    for case in set(selected) - expected.keys():
        verdicts[case] = ("missing-case", "reference.py does not know this case")
    for case, outputs in expected.items():
        if case not in selected:
            continue
        entry = result.get("cases", {}).get(case)
        if entry is None:
            verdicts[case] = ("missing-case", "no result")
        elif entry["status"] == "unsupported":
            needs = entry.get("needs", [])
            verdicts[case] = ("skip" if needs and set(needs) <= allowed else "missing-api", "needs " + ", ".join(needs))
        else:
            verdicts[case] = judge_variants(case, outputs, entry, result.get("rounds", 1))
    for case in result.get("cases", {}).keys() - expected.keys():
        verdicts[case] = ("missing-case", "reference.py does not know this case")
    return verdicts


def judge_variants(case, outputs, entry, rounds):
    ran = sum(len(variant["rounds"]) for variant in entry.get("variants", []))
    if ran != rounds:
        return "missing-case", f"{ran} of {rounds} rounds"
    for variant in entry["variants"]:
        at = f"rounds {variant['rounds']}: " if rounds > 1 else ""
        if variant.get("error"):
            return "error", at + variant["error"]
        given, wanted = variant.get("outputs", {}), outputs
        if case == "canvas.textured":  # in the canvas's format, whichever the client prefers
            wanted = {name: outputs[name] for name in given if name in outputs} or outputs
        for name in wanted:
            if verdict := classify(case, name, wanted[name], given.get(name)):
                return verdict[0], at + verdict[1]
        if extra := given.keys() - wanted.keys():
            return "missing-case", f"{at}unknown outputs {sorted(extra)}"
    return "pass", ""


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--skip", action="append", default=[], metavar="FEATURE")
    parser.add_argument("--json", metavar="FILE", help="save the joined verdicts")
    parser.add_argument("results", nargs="+", metavar="[LABEL=]RESULT.json")
    options = parser.parse_args()
    joined, labels, failed = {}, [], 0
    for argument in options.results:
        label, _, path = argument.rpartition("=")
        with open(path) as file:
            result = json.load(file)
        label = label or f"{result.get('client')}:{result.get('order')}"
        if label in labels:
            parser.error(f"two results are called {label}")
        labels.append(label)
        verdicts = judge(result, options.skip)
        for case, verdict in verdicts.items():
            joined.setdefault(case, {})[label] = verdict
        count = {}
        for kind, _ in verdicts.values():
            count[kind] = count.get(kind, 0) + 1
        failed += sum(n for kind, n in count.items() if kind not in ("pass", "skip"))
        times = sorted(ms for entry in result.get("cases", {}).values() for ms in entry.get("ms", []))
        spread = f"; case ms median {statistics.median(times):.1f}, p95 {times[int(0.95 * (len(times) - 1))]:.1f}, max {times[-1]:.1f}" if times else ""
        print(f"{label}: " + ", ".join(f"{n} {kind}" for kind, n in sorted(count.items())) + f" of {len(verdicts)}" + (" selected cases" if result.get("only") else "") + ", "
              f"{result.get('rounds')} rounds{spread}; {result.get('adapter', {})}; {result.get('userAgent', 'no user agent')}")
    for case, by in joined.items():
        if any(kind != "pass" for kind, _ in by.values()):
            print(case, *(f"  {label}: {by[label][0]} {by[label][1]}".rstrip() if label in by else f"  {label}: not run" for label in labels), sep="\n")
    if options.json:
        with open(options.json, "w") as file:
            json.dump(joined, file, indent=1)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
