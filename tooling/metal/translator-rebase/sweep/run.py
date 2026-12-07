#!/usr/bin/env python3
"""Execute the release worker for every distinct library in the supplied corpus."""
import argparse
import concurrent.futures
import hashlib
import json
import os
import selectors
import shutil
import signal
import subprocess
from pathlib import Path

from corpus import write_jsonl


def read_jsonl(path):
    with path.open() as file:
        return [json.loads(line) for line in file]


def messages(proc, timeout):
    pending = b""
    with selectors.DefaultSelector() as selector:
        selector.register(proc.stdout, selectors.EVENT_READ)
        while True:
            if not selector.select(timeout):
                raise TimeoutError
            chunk = os.read(proc.stdout.fileno(), 65536)
            if not chunk:
                return
            pending += chunk
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                yield json.loads(line)


def run_library(library, command, env, directory, output, watchdog):
    sha = library["sha"]
    result_path = output / f"{sha}.jsonl"
    if result_path.exists():
        return
    source = Path(library["path"])
    with source.open("rb") as file:
        if hashlib.file_digest(file, "sha256").hexdigest() != sha:
            raise ValueError(f"File changed since discovery: {source}")
    rows = []
    start_index = 0
    with (output / f"{sha}.stderr").open("wb") as stderr:
        while True:
            proc = subprocess.Popen([*command, str(source), str(start_index)], env=env,
                                    stdout=subprocess.PIPE, stderr=stderr, start_new_session=True)
            active = None
            timeout = False
            events = messages(proc, watchdog)
            try:
                for row in events:
                    phase = row["phase"]
                    if phase == "start":
                        active = row
                    elif phase == "library":
                        if start_index == 0:
                            rows.append(row)
                    else:
                        active = None
                        rows.append(row)
            except TimeoutError:
                timeout = True
                os.killpg(proc.pid, signal.SIGKILL)
            finally:
                events.close()
                proc.stdout.close()
            status = proc.wait(timeout=watchdog)
            if status != 0 or timeout:
                result = dict(outcome="watchdog" if timeout else "crash", returncode=status)
                if active:
                    rows.append(dict(active, phase="finish", result=result))
                    start_index = active["index"] + 1
                    continue
                rows.append(dict(phase="library", result=result))
            break
    if rows and "exports" in rows[0]:
        count = sum(row["phase"] in ("finish", "excluded") for row in rows[1:])
        if count != rows[0]["exports"]:
            raise ValueError(f"{source}: got {count} of {rows[0]['exports']} exports; see {stderr.name}")
    # Retain declared stage rows if the product's parser refused the whole library.
    if rows and rows[0]["phase"] == "library" and "result" in rows[0]:
        stages = {0: "Vertex", 1: "Fragment", 2: "Kernel"}
        for export in directory:
            stage = stages.get(export["type"])
            if stage is not None:
                rows.append(dict(export, phase="finish", stage=stage, result=rows[0]["result"],
                                 blocked_at_library=True))
            else:
                rows.append(dict(export, phase="excluded", stage=str(export["type"])))
    pending = result_path.with_suffix(".tmp")
    write_jsonl(pending, rows)
    pending.replace(result_path)
    stderr_path = output / f"{sha}.stderr"
    if stderr_path.stat().st_size == 0:
        stderr_path.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--worker", type=Path, required=True)
    parser.add_argument("--icd", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--validator", default=shutil.which("spirv-val"))
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--watchdog", type=int, default=45)
    args = parser.parse_args()
    if not args.validator:
        parser.error("spirv-val is required")
    args.output.mkdir(exist_ok=True)
    env = os.environ.copy()
    scratch = args.output.resolve() / "tmp"
    scratch.mkdir(exist_ok=True)
    env["TMPDIR"] = str(scratch)
    env.update(DYLD_INSERT_LIBRARIES=str(args.shim.resolve()), HOSTSIM_GPU="a830",
               HOSTSIM_VA="16", HOSTSIM_PAGE_SIZE="16384", TU_DARWIN_SERVICE="AGXAccelerator",
               RUST_BACKTRACE="1")
    command = [str(args.worker.resolve()), str(args.icd.resolve()), args.validator]
    profile = subprocess.check_output([*command, "--profile"], env=env)
    identity = json.loads(profile)
    if identity["vendor_id"] != 0x5143 or identity["device_id"] != 0x44050001:
        raise ValueError(f"Expected the A830 host peer, received {identity}")
    profile_path = args.output / "profile.json"
    if profile_path.exists() and profile_path.read_bytes() != profile:
        raise ValueError("A830 profile changed between runs")
    profile_path.write_bytes(profile)
    libraries = read_jsonl(args.corpus / "libraries.jsonl")
    directory = {}
    for row in read_jsonl(args.corpus / "directory.jsonl"):
        directory.setdefault(row["sha"], []).append(row)
    # Large archives start first so the last library does not serialize the end of the sweep.
    libraries.sort(key=lambda lib: -lib["size"])
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = {pool.submit(run_library, lib, command, env, directory.get(lib["sha"], []),
                               args.output, args.watchdog): lib for lib in libraries}
        for index, future in enumerate(concurrent.futures.as_completed(futures), 1):
            try:
                future.result()
            except Exception as exc:
                raise RuntimeError(futures[future]["logical"]) from exc
            if index % 25 == 0 or index == len(libraries):
                print(f"{index}/{len(libraries)} libraries", flush=True)


if __name__ == "__main__":
    main()
