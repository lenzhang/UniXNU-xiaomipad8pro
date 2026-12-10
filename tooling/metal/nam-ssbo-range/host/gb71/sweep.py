#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile extracted sources, replay traced pipeline descriptors and run isolated MPS cases."""
import argparse
import concurrent.futures
import os
from pathlib import Path
import subprocess

MPS_CASES = (
    "gaussian", "image-convolution", "tent", "box", "sobel", "matrix", "identity",
    "graph-convolution", "graph-depthwise", "graph-matmul", "graph-maxpool", "graph-avgpool",
)


def descriptors(trace):
    current = None
    for line in trace.read_text().splitlines():
        fields = line.split("\t")
        if fields[0] == "PIPELINE":
            if current is not None:
                yield current
            _, name, icb, status, _ = fields
            if status != "OK":
                raise ValueError(f"stock Metal refused {name}")
            current = (name, icb == "1", [])
        elif fields[0] == "AIR":
            _, name, group, filename = fields
            if current is None or current[0] != name:
                raise ValueError(f"AIR capture out of order for {name}")
            current[2].append((int(group), filename))
    if current is not None:
        yield current


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("census", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--sources", type=Path)
    parser.add_argument("--trace", type=Path)
    parser.add_argument("--air", type=Path)
    parser.add_argument("--mps", action="store_true")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    if bool(args.trace) != bool(args.air):
        parser.error("--trace and --air are a pair")
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    cases = []
    if args.sources:
        for path in sorted(args.sources.rglob("*")):
            if path.suffix in {".metal", ".metallib"}:
                cases.append((f"source-{path.stem}", ["direct", path.resolve()], []))
    if args.mps:
        cases.extend((f"mps-{case}", [case], []) for case in MPS_CASES)
    if args.trace:
        for count, (name, icb, modules) in enumerate(descriptors(args.trace)):
            if not modules or modules[0][0] != 0:
                raise ValueError(f"missing main AIR for {name}")
            cases.append((f"trace-{count:04d}-{name}", ["icb" if icb else "direct"], modules))

    def run(case):
        name, command, modules = case
        work = args.output / name
        work.mkdir()
        with (work / "run.log").open("w") as log:
            for group, filename in modules:
                metallib = (work / filename).with_suffix(".metallib")
                status = subprocess.run(
                    ["xcrun", "metallib", args.air / filename, "-o", metallib],
                    stdout=log, stderr=subprocess.STDOUT, timeout=60,
                ).returncode
                if status:
                    return name, status
                function = Path(filename).stem.split("-", 1)[1]
                if group:
                    command.append("public" if group == 1 else "private")
                command.extend([metallib, function])
            env = os.environ | {"GB71_AIR_OUT": str(work)}
            try:
                status = subprocess.run(
                    [args.census.resolve(), *command], env=env, stdout=log,
                    stderr=subprocess.STDOUT, timeout=120,
                ).returncode
            except subprocess.TimeoutExpired:
                status = "timeout"
        return name, status

    failures = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as executor:
        for name, status in executor.map(run, cases):
            print(name, status, flush=True)
            failures += bool(status)
    print(f"{len(cases) - failures}/{len(cases)} cases passed", flush=True)
    return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())
