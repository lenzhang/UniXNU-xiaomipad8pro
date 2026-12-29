#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""dag_host.py BUNDLE HOST: stitched functions with their own export names and constants, compiled by the plugin bundle.

HOST is an output directory of c179/direct/test-bundle-host.sh (its fake kernel and stand-in compiler service). The native code
of a kernel linked to a graph of specialized functions equals that of the same graph with the values written in the source,
and other values give other code. Each function is one request 15 and the graph one request 14."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("bundle", type=Path)
parser.add_argument("host", type=Path)
args = parser.parse_args()
here = Path(__file__).resolve().parent
bundle, host = args.bundle.resolve(), args.host.resolve()

with tempfile.TemporaryDirectory(prefix="direct-dag-") as temporary:
    work = Path(temporary)
    tool = work / "dag-host"
    arch = subprocess.check_output(["xcrun", "lipo", "-archs", host / "metal-service.dylib"], text=True).strip()
    subprocess.run(["xcrun", "clang++", "-target", f"{arch}-apple-macos27.0", "-std=c++20", "-O1", "-fobjc-arc", "-Wall", "-Wextra",
                    "-Werror", "-I", here.parents[2] / "c179/direct", here / "dag-host.mm", "-framework", "Foundation",
                    "-framework", "Metal", "-o", tool], check=True)

    def run(name, *arguments):
        code, log = work / f"{name}.isa", work / f"{name}.log"
        code.mkdir()
        (work / name).mkdir()
        done = subprocess.run([tool, bundle, *arguments], text=True, capture_output=True, timeout=120, env={
            "PATH": "/usr/bin:/bin", "HOME": str(work / name), "CFFIXED_USER_HOME": str(work / name), "TMPDIR": f"{work / name}/",
            "PIANO_PHASE3_HOST_TMP": f"{work / name}/", "DYLD_INSERT_LIBRARIES": f"{host}/phase3-iokit.dylib:{host}/metal-service.dylib",
            "PIANO_DIRECT_DUMP_ISA": str(code), "DIRECT_SERVICE_LOG": str(log)})
        if done.returncode:
            raise SystemExit(f"FAIL {name}: rc={done.returncode}\n{done.stdout}{done.stderr[-2000:]}")
        kinds = [line.split()[0] for line in log.read_text().splitlines()]
        return sorted(path.read_text() for path in code.glob("*.isa")), {kind: kinds.count(kind) for kind in sorted(set(kinds))}

    checks = failures = 0

    def check(ok, what):
        global checks, failures
        checks += 1
        failures += not ok
        print("ok  " if ok else "FAIL", what)

    stitched, requests = run("stitched", "stitched", "3", "11")
    literal, _ = run("literal", "literal", "3", "11")
    other, _ = run("other", "stitched", "3", "13")
    swapped, _ = run("swapped", "stitched", "11", "3")
    print("requests of the specialized graph:", requests)
    check(requests.get("15") == 2 and requests.get("14") == 1, "each function is specialized once and the graph stitched once")
    check(requests.get("build", 0) > 0, "the kernel is compiled behind the service, not in the client")
    check(len(stitched) == 1, "one native program")
    check(stitched == literal, "the native code is that of the values written in the source")
    check(stitched != other, "another value of one function gives other code")
    check(stitched != swapped, "each value reaches its own function")
    print(f"{'FAIL' if failures else 'PASS'} dag_host: {checks - failures} of {checks} checks")
    raise SystemExit(bool(failures))
