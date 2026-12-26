#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the shader corpus with one engine build and write a table per library.

usage: run-corpus.py --driver DRIVER --out DIR [--root SYSTEM] [--jobs N] [--libraries FILE] [NAME ...]

DRIVER is a build's piano-direct-batch-compile. SYSTEM is the root the listed paths are under: "/" (default) or an
extracted system image. NAME keeps the libraries whose name contains it. A library with an option file
(corpus/NAME.options.tsv) is compiled a second time with those function constants.

The run FAILS, and names the library, when a table cannot be trusted: a missing or unreadable library, a table that is
empty or has not exactly one row per function in the container's own directory, a library in which nothing compiles and
that is not marked "no-stage", a compiled function without its statistics, or a function that ran out of time. A
function the compiler refuses is a result, not a failure of the run: compare-corpus.py judges those.
"""
import argparse
import collections
import concurrent.futures
import hashlib
import importlib.util
import os
import re
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True  # nothing written beside the scripts
HERE = Path(__file__).resolve().parent
# The second path is the build's staged copy of this directory.
READER = next(path for path in (HERE.parents[1] / "translator-rebase/sweep/corpus.py", HERE.parent / "piano/corpus.py")
              if path.exists())
spec = importlib.util.spec_from_file_location("sweep", READER)
sweep = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sweep)
HEADER = "function\tstage\tresult\tlayer\terror\tmetrics\n"


def library_name(path):
    framework = re.fullmatch(r".*/([A-Za-z0-9]+)\.framework/.*/([^/]+)\.metallib", path)
    return "-".join(framework.groups()) if framework else Path(path).name.removesuffix(".metallib")


def rows_of(text):
    return [line.split("\t") for line in text.splitlines()[1:]]


def check(name, functions, rows, statuses, no_stage, options):
    """Why this table cannot be trusted; empty when it can."""
    faults = []
    refused = [row[4] for row in rows if row[0] == "(file)"]
    if refused:
        return refused
    if any(status not in (0, 3) for status in statuses):
        faults.append(f"driver status {statuses}")
    elif any(statuses):
        faults.append("the front end does not list: " + ", ".join(r[0] for r in rows if r[3] == "AIR-list")[:300])
    if not rows:
        faults.append("empty table")
    if options is None:
        if functions is None:
            faults.append("function directory unreadable")
        elif sorted(row[0] for row in rows) != sorted(functions):
            faults.append(f"{len(rows)} rows for {len(functions)} functions in the container")
        compiled = any(row[2] == "OK" for row in rows)
        if not compiled and not no_stage:
            faults.append("nothing compiles")
        if no_stage and any(row[2] != "SKIP" for row in rows):
            faults.append('marked "no-stage" but has stages')
    elif len(rows) != options:
        faults.append(f"{len(rows)} rows for {options} option sets")
    bare = [row[0] for row in rows if row[2] == "OK" and "hash=" not in row[5]]
    if bare:
        faults.append(f"{len(bare)} compiled functions without statistics, first {bare[0]}")
    late = [row[0] for row in rows if row[3] == "timeout"]
    if late:
        faults.append(f"{len(late)} functions out of time, first {late[0]}")
    return faults


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--driver", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--root", type=Path, default=Path("/"))
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--libraries", type=Path, default=HERE / "corpus/libraries.txt")
    parser.add_argument("--options", type=Path, default=HERE / "corpus", help="directory of NAME.options.tsv files")
    parser.add_argument("names", nargs="*")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    environment = dict(os.environ)
    environment.setdefault("PIANO_BATCH_TIMEOUT_S", "120")
    environment.pop("PIANO_BATCH_ONLY", None)
    driver = args.driver.resolve()

    runs, inputs, failures = [], [], []
    for line in args.libraries.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        listed, _, mark = line.partition("\t")
        name = library_name(listed)
        if args.names and not any(part in name for part in args.names):
            continue
        path = args.root / listed.lstrip("/")
        for old in (args.out / f"{name}.tsv", args.out / f"{name}+options.tsv"):
            old.unlink(missing_ok=True)
        try:
            data = path.read_bytes()
        except OSError as error:
            failures.append(name)
            print(f"CORPUS FAIL {name}: {error.strerror}: {path}")
            continue
        directory = sweep.export_directory(data)
        functions = None if directory is None else [entry for entry, _ in directory[1]]
        inputs.append((name, hashlib.sha256(data).hexdigest(), str(len(functions or [])), str(path)))
        runs.append((name, path, functions, mark == "no-stage", None, None))
        options = args.options / f"{name}.options.tsv"
        if options.exists():
            sets = [l for l in options.read_text().splitlines() if l and not l.startswith("#")]
            runs.append((f"{name}+options", path, functions, False, options, len(sets)))
    if not inputs and not failures:
        print("CORPUS FAIL: no library selected")
        return 1

    def shard(run, index, count):
        name, path, _, _, options, _ = run
        part = args.out / f".{name}.{index}.part"
        env = dict(environment, SHARD=f"{index}/{count}")
        if options:
            env["PIANO_BATCH_CONSTANTS"] = str(options)
        done = subprocess.run(["nice", "-n", "19", driver, path, part], env=env,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        text = part.read_text(errors="replace") if part.exists() else "\n"
        part.unlink(missing_ok=True)
        return done.returncode, [row[1:] for row in rows_of(text)]

    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        pending = []
        for run in sorted(runs, key=lambda run: -len(run[2] or [])):
            count = min(4 * args.jobs, 1 + (run[5] or len(run[2] or [])) // 8)
            pending.append((run, [pool.submit(shard, run, i, count) for i in range(count)]))
        for (name, _, functions, no_stage, _, options), parts in pending:
            results = [part.result() for part in parts]
            rows = [row for _, part in results for row in part]
            faults = check(name, functions, rows, sorted({status for status, _ in results}), no_stage, options)
            count = collections.Counter(row[2] for row in rows)
            print(f"{name} functions={len(functions or [])} OK={count['OK']} FAIL={count['FAIL']} SKIP={count['SKIP']}",
                  flush=True)
            if faults:
                failures.append(name)
                print(f"CORPUS FAIL {name}: {'; '.join(faults)}", flush=True)
                continue  # No table: nobody can compare against one that is not whole.
            (args.out / f"{name}.tsv").write_text(HEADER + "".join("\t".join(row) + "\n" for row in rows))
    (args.out / "inputs.txt").write_text("".join("\t".join(row) + "\n" for row in sorted(inputs)))
    if failures:
        print(f"CORPUS FAIL {len(failures)} of {len(runs)}: {' '.join(failures)}")
        return 1
    print(f"CORPUS PASS {len(inputs)} libraries, {sum(int(row[2]) for row in inputs)} functions")
    return 0


if __name__ == "__main__":
    sys.exit(main())
