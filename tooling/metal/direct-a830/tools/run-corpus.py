#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile a supplied system tree. Pass the same --manifest from corpus/inventory.py to both builds.

The driver is piano-direct-batch-compile. Each run writes the input manifest, compiler identity, row
diagnostics and timings, coverage by family, and the existing per-library TSVs. Use compare-corpus.py
to judge regressions. A compile refusal is data. Incomplete tables go under incomplete/ and fail the run.
"""
import argparse
import concurrent.futures
import itertools
import json
import os
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent / "corpus"))
from inventory import arguments, digest, encode, inventory
from score import HEADER, NON_STAGE, accounting, differences, first_failure, reconcile, stage, totals


def shard(driver, path, options, index, count, timeout):
    env = dict(os.environ, SHARD=f"{index}/{count}", PIANO_BATCH_TIMEOUT_S=timeout)
    env.pop("PIANO_BATCH_ONLY", None)
    env.pop("PIANO_BATCH_CONSTANTS", None)
    if options:
        env["PIANO_BATCH_CONSTANTS"] = str(options)
    rows, faults = [], []
    # emit() flushes after each row. Time the intervals at the pipe, not
    # a guessed fraction of the library's wall time. Includes driver work.
    start = time.monotonic_ns()
    with subprocess.Popen(["nice", "-n", "19", driver, path, "/dev/stdout"], env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as child:
        header = child.stdout.readline().decode(errors="replace").rstrip("\n")
        if not header.startswith("metallib\t" + HEADER):
            faults.append(f"shard {index} missing batch header")
        previous = time.monotonic_ns()
        for line in child.stdout:
            now = time.monotonic_ns()
            prefix, _, text = line.decode(errors="replace").rstrip("\n").partition("\t")
            if prefix != str(path):
                faults.append(f"shard {index} unexpected library column")
            else:
                rows.append((text, now - previous))
            previous = now
    status = child.returncode
    if status:
        faults.append(f"shard {index} driver status {status}")
    return rows, faults, dict(status=status, wall_ns=time.monotonic_ns() - start)


def inputs(root, lib, temporary):
    path = root / lib["path"]
    if lib["offset"] is not None:
        with path.open("rb") as file:
            file.seek(lib["offset"])
            data = file.read(lib["size"])
        if digest(data) != lib["sha256"]:
            raise ValueError("embedded library changed after inventory")
        path = temporary / (lib["table"] + ".metallib")
        path.write_bytes(data)
    yield path, None, lib["table"], len(lib["entries"])
    if lib["options"]:
        sets = temporary / (lib["table"] + ".options.tsv")
        sets.write_text("".join("\t".join(row) + "\n" for row in lib["options"]))
        yield path, sets, lib["table"] + "+options", len(lib["options"])


def measure(args, manifest, compiler):
    out = args.out
    timeout = os.environ.get("PIANO_BATCH_TIMEOUT_S", "120")  # existing loaded-host batch allowance
    started = time.monotonic_ns()
    meta = dict(compiler=compiler, manifest=digest(encode(manifest)), timeout_s=timeout, tables={})
    libs = manifest["libraries"]
    issues = list(manifest["errors"])
    all_rows = []
    with tempfile.TemporaryDirectory(dir=out) as scratch, concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        pending = []
        for lib in sorted(libs, key=lambda item: -len(item["entries"])):
            if lib["sha256"] is None:
                issues.append([lib["table"], lib["error"]])
                (out / (lib["table"] + ".tsv")).unlink(missing_ok=True)
                continue
            for path, options, name, size in inputs(args.root, lib, Path(scratch)):
                # Keep the existing granularity for large system libraries.
                count = min(4 * args.jobs, 1 + size // 8)
                parts = [pool.submit(shard, args.driver, path, options, i, count, timeout) for i in range(count)]
                pending.append((lib, name, bool(options), parts))

        for lib, name, alternate, parts in pending:
            batches, problems, shards = zip(*(part.result() for part in parts))
            # SHARD=i/n selects every nth listed entry. Concatenation would
            # assign duplicate names and repeated option labels to wrong rows.
            observations = [pair for group in itertools.zip_longest(*batches) for pair in group if pair]
            lines = [line for line, _ in observations]
            times = [ns for _, ns in observations]
            absence = "crash" if any(s["status"] < 0 for s in shards) else "missing"
            records, faults = reconcile(lib, alternate, lines, times, absence)
            all_rows.extend(records)
            faults.extend(itertools.chain.from_iterable(problems))
            if lib["state"] != "ok":
                faults.append(lib["state"])
            if not alternate and "no_stage" in lib:
                no_stage = all(stage(kind) in NON_STAGE for _, kind in lib["entries"])
                if lib["no_stage"] != no_stage:
                    faults.append('marked "no-stage" but has stages' if lib["no_stage"] else "nothing compiles")
            expected, observed = accounting(lib, alternate, lines)
            meta["tables"][name] = dict(shards=shards, faults=faults, expected=expected, observed=observed,
                                        first_failure=first_failure(lines, records, faults), intervals_ns=times)
            print(name, "expected", expected, "rows", observed, dict(totals(records)["categories"]), flush=True)
            target = out / (name + ".tsv")
            if faults:
                issues.append([name, " / ".join(faults)])
                target.unlink(missing_ok=True)
                target = out / "incomplete" / target.name
                target.parent.mkdir(exist_ok=True)
            target.write_text(HEADER + "\n" + "".join(line + "\n" for line in lines))

    meta["wall_ns"] = time.monotonic_ns() - started
    meta["issues"] = issues
    with (out / "results.jsonl").open("wb") as file:
        for row in all_rows:
            file.write(encode(dict(row, compiler=compiler)))
    summary = dict(libraries=len(libs), complete=not issues, states=Counter(lib["state"] for lib in libs),
                   unknown_counts=sum(lib["count"] is None for lib in libs),
                   unresolved_entries=sum((lib["count"] or 0) - len(lib["entries"]) for lib in libs))
    for group in ("default", "alternate"):
        selected = [r for r in all_rows if r["specialization"] == group]
        by_family = defaultdict(list)
        for row in selected:
            by_family[row["family"]].append(row)
        summary[group] = totals(selected)
        print(group, json.dumps(summary[group], sort_keys=True))
        summary[group]["families"] = {key: totals(rows) for key, rows in by_family.items()}
    (out / "summary.json").write_bytes(encode(summary))
    (out / "run.json").write_bytes(encode(meta))
    for name, reason in issues:
        print(f"CORPUS FAIL {name}: {reason}")
    if issues:
        return 1
    print(f"CORPUS PASS {len(libs)} libraries, {summary['default']['raw']} directory entries reconciled")
    return 0


def clear_previous(out):
    # An aborted rescan must not leave a comparable old run at the requested
    # destination. Only retire tables recorded by this runner.
    marker = out / "run.json"
    if marker.exists() and (out / "manifest.json").exists():
        previous = json.loads(marker.read_bytes())
        if "manifest" not in previous or "tables" not in previous:
            return
        marker.unlink()
        for name in previous["tables"]:
            if Path(name).name == name:
                for directory in (out, out / "incomplete"):
                    (directory / (name + ".tsv")).unlink(missing_ok=True)
        for result in ("summary.json", "results.jsonl", "inputs.txt"):
            (out / result).unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    arguments(parser)
    parser.add_argument("--driver", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--manifest", type=Path, help="require the same discovered inventory and options")
    args = parser.parse_args()
    args.root = args.root.resolve()
    args.driver = args.driver.resolve()
    clear_previous(args.out)
    manifest = inventory(args.root, args.options, args.libraries, args.names)
    if args.manifest:
        frozen = json.loads(args.manifest.read_bytes())
        if frozen != manifest:
            print("CORPUS FAIL: not the same corpus", *differences(frozen, manifest), sep="\n")
            return 1
    if not manifest["libraries"]:
        print("CORPUS FAIL: no library selected", manifest["errors"])
        return 1
    compiler = {"driver_sha256": digest(args.driver.read_bytes())}
    engine = args.driver.with_name("libpiano_a830_direct.dylib")
    if engine.exists():
        compiler["engine_sha256"] = digest(engine.read_bytes())
    out = args.out
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_bytes(encode(manifest))
    (out / "inputs.txt").write_text("".join(
        f"{lib['table']}\t{lib['sha256']}\t{lib['count']}\t{lib['path']}\n" for lib in manifest["libraries"]))
    return measure(args, manifest, compiler)


if __name__ == "__main__":
    sys.exit(main())
