# SPDX-License-Identifier: MIT
"""Reconcile Direct batch observations with the independent directory, by occurrence."""
import re
from collections import Counter, defaultdict
from pathlib import Path

from inventory import DEFAULT, ELIGIBLE, NON_STAGE, RT, digest, encode, stage

HEADER = "function\tstage\tresult\tlayer\terror\tmetrics"
COLUMNS = ("instrs", "waves", "full", "half", "cat6", "stp", "ldp")


def identity(lib):
    return lib["path"], lib["offset"]


def family(path):
    frameworks = [p[:-10] for p in Path(path).parts if p.endswith(".framework")]
    return frameworks[-1] if frameworks else Path(path).stem


def differences(old, new):
    """Show membership differences before any outcome or cost comparison."""
    for field in ("scope", "filters", "system", "default", "rt_pattern", "errors"):
        if old.get(field) != new.get(field):
            yield f"{field} {old.get(field)} -> {new.get(field)}"
    a, b = ({identity(lib): lib for lib in side["libraries"]} for side in (old, new))
    for key in sorted(a.keys() | b.keys()):
        if a.get(key) == b.get(key):
            continue
        for sign, side in (("-", a), ("+", b)):
            if key in side:
                lib = side[key]
                yield (f"{sign} {family(key[0])} {key} sha256={lib['sha256']} count={lib['count']} "
                       f"state={lib['state']} options={digest(encode(lib['options']))}")
        if key in a and key in b:
            for field in ("entries", "options"):
                left, right = a[key][field], b[key][field]
                for i in range(max(len(left), len(right))):
                    if left[i:i+1] != right[i:i+1]:
                        yield f"  {field}[{i}] {left[i:i+1]} -> {right[i:i+1]}"


def variants(text, shader):
    """Only the named counters used in comparisons are required. Ignore extra metadata."""
    result = {}
    for group in filter(None, text.split(";")):
        tag, _, values = group.partition(":")
        if tag in result:
            raise ValueError("repeated variant")
        stats = dict(item.split("=", 1) for item in values.split(",") if "=" in item)
        if not re.fullmatch("[0-9a-fA-F]+", stats.get("hash", "")):
            raise ValueError("missing or invalid hash")
        for key in COLUMNS:
            stats[key] = int(stats[key])
        result[tag] = stats
    if {"vertex": "vs", "fragment": "fs", "kernel": "cs"}[shader] not in result:
        raise ValueError("missing stage statistics")
    return result


def classify(row, shader):
    _, _, result, layer, error, metrics = row[:6]
    if layer in ("AIR-load", "AIR-list"):
        return "parse-loss", error or layer, {}
    if result == "SKIP":
        return ("non-stage" if shader in NON_STAGE else "skipped"), error or layer or "SKIP", {}
    if result == "FAIL":
        category = layer if layer in ("timeout", "crash", "driver") else "compile-failure"
        return category, error or layer or "no diagnostic", {}
    if result == "OK" and shader in ELIGIBLE and not layer and not error:
        try:
            return "pass", "", variants(metrics, shader)
        except (KeyError, ValueError) as exc:
            return "parse-loss", f"invalid statistics ({exc})", {}
    return "parse-loss", f"invalid result {result} for {shader}", {}


def expected(lib, alternate):
    if not alternate:
        for i, (symbol, kind) in enumerate(lib["entries"]):
            yield (symbol, stage(kind)), (i, symbol, kind, None, None, DEFAULT)
        return
    # read_option_sets selects the first listed occurrence of a name.
    listed = {}
    for i, (symbol, kind) in enumerate(lib["entries"]):
        if kind in (0, 1, 2, 4, 6):
            listed.setdefault(symbol, (i, kind))
    for index, (symbol, label, constants) in enumerate(lib["options"]):
        ordinal, kind = listed.get(symbol, (None, None))
        shader = stage(kind) if kind is not None else "-"
        name = symbol if ordinal is None else symbol + "#" + label
        yield (name, shader), (ordinal, symbol, kind, index, label, constants)


def reconcile(lib, alternate, lines, times=(), absence="missing"):
    """Never pair by symbol alone. A short duplicate group has no trustworthy ordinal."""
    faults, records = [], []
    groups = defaultdict(list)
    for i, line in enumerate(lines):
        fields = line.split("\t")
        if fields[0] == "(file)" and len(fields) >= 5:
            faults.append(fields[4] or fields[3])
            absence = "parse-loss"
        elif len(fields) < 2:
            faults.append(f"malformed row {i + 1}")
        else:
            groups[tuple(fields[:2])].append((i, fields))
    plan = list(expected(lib, alternate))
    counts = Counter(key for key, _ in plan)
    seen = Counter()
    for key, (ordinal, symbol, kind, index, label, constants) in plan:
        rows = groups.get(key, [])
        elapsed, layer, stats = None, "", {}
        if not rows:
            category, reason = absence, "no matching batch row"
        elif len(rows) != counts[key]:
            category, reason = "parse-loss", f"{len(rows)} rows for {counts[key]} occurrences"
        else:
            i, fields = rows[seen[key]]
            seen[key] += 1
            elapsed = times[i] if i < len(times) else None
            if len(fields) < 6:
                category, reason = "parse-loss", "short batch row"
            else:
                layer = fields[3]
                category, reason, stats = classify(fields, key[1])
        if category in ("timeout", "crash", "driver", "parse-loss", "missing"):
            faults.append(f"{key} {category} {reason}")
        records.append(dict(path=lib["path"], offset=lib["offset"], sha256=lib["sha256"],
                            family=family(lib["path"]), ordinal=ordinal, symbol=symbol, type=kind, stage=key[1],
                            specialization="alternate" if alternate else "default", option=index, label=label,
                            constants=constants, rt=bool(re.search(RT, lib["path"] + "/" + symbol)),
                            category=category, layer=layer, reason=reason, variants=stats, interval_ns=elapsed))
    for key in groups.keys() - counts.keys():
        faults.append(f"unexpected {key} ({len(groups[key])} rows)")
    return records, faults


def totals(records):
    eligible = [r for r in records if r["stage"] in ELIGIBLE]
    non_rt = [r for r in eligible if not r["rt"]]
    return dict(raw=len(records), eligible=len(eligible), passed=sum(r["category"] == "pass" for r in eligible),
                non_rt=dict(eligible=len(non_rt), passed=sum(r["category"] == "pass" for r in non_rt)),
                categories=Counter(r["category"] for r in records),
                layers=Counter(r["layer"] for r in records if r["layer"]),
                stages=Counter(r["stage"] for r in records))


def accounting(lib, alternate, lines):
    # The batch driver emits a (file) diagnostic instead of functions if it
    # cannot enumerate. Keep the independent count even if the tags broke.
    want = len(lib["options"]) if alternate else lib["count"]
    return want, sum(not line.startswith("(file)\t") for line in lines)


def directory_counts(libs):
    return dict(libraries=len(libs), states=Counter(lib["state"] for lib in libs),
                declared_entries=sum(lib["count"] or 0 for lib in libs),
                unknown_counts=sum(lib["count"] is None for lib in libs),
                unresolved_entries=sum((lib["count"] or 0) - len(lib["entries"]) for lib in libs))


def first_failure(lines, records, faults):
    for line in lines:
        if line.startswith("(file)\t"):
            fields = line.split("\t")
            if len(fields) >= 5:
                return dict(category="parse-loss", layer=fields[3], reason=fields[4])
    for record in records:
        if record["category"] not in ("pass", "non-stage", "skipped"):
            return {k: record[k] for k in ("ordinal", "symbol", "stage", "option", "category", "layer", "reason")}
    return dict(category="incomplete", reason=faults[0]) if faults else None
