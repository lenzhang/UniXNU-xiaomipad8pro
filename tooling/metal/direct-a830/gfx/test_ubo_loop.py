#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the real Metal constant-buffer loop and check its ir3 lowering."""
import re
import subprocess
import sys


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} piano-direct-gfx-isa-dump fixture.air", file=sys.stderr)
        return 2
    result = subprocess.run(
        [sys.argv[1], sys.argv[2], "fragment", "ubo_loop_fs"],
        text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
    print(result.stdout, end="")
    if result.returncode:
        return result.returncode

    def count(opcode: str) -> int:
        return len(re.findall(rf"(?m)^(?:\([^)]*\))*{opcode}(?:\.|\s)", result.stdout))

    ldg = count("ldg")
    ldc = count("ldc")
    branches = count("br")
    stats = re.search(r"; stats ss=(\d+) sy=(\d+).*?loops=(\d+)", result.stdout)
    cats = re.search(r"; stats preamble_instrs=.*? cat=(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+)", result.stdout)
    if not stats or not cats:
        print("FAIL: missing ir3 variant statistics", file=sys.stderr)
        return 1
    sy = int(stats.group(2))
    loops = int(stats.group(3))
    cat6 = int(cats.group(7))
    print(f"ubo-loop: ldg={ldg} branches={branches} ldc={ldc} cat6={cat6} (sy)={sy} loops={loops}")

    # The only remaining branch is the particle loop's backedge. In particular,
    # there must be no per-read bounds branch around a UCHE global load.
    if ldg or branches != 1 or not ldc or loops != 1:
        print("FAIL: constant reads still use checked global loads or lost the loop/UBO path", file=sys.stderr)
        return 1
    print("PASS: constant-buffer loop reads use ir3 UBO loads without load guards")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
