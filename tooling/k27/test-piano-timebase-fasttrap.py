#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Assemble the staged k27 fast vector and exercise its clock and trace policy."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

# The full k273 build supplies these offsets and the locore ERET macro.
ASSEMBLY_PREAMBLE = """\
#include <arm64_timebase_fasttrap_policy.h>
#define EXT(x) _##x
#define ACT_CPUDATAP 0x100
#define CPU_PENDING_AST 0x40
#define CPU_BASE_TIMEBASE 0x80
.macro ERET_NO_STRAIGHT_LINE_SPECULATION
    eret
    sb
.endmacro
.text
"""


def assemble(xnu, work):
    locore = (xnu / "osfmk/arm64/locore.s").read_text()
    start = locore.index("\nel0_synchronous_vector_64_long:")
    stop = locore.index("\n\tEL0_64_VECTOR\tsync", start)
    entry = locore[start:stop]

    label = locore.index("\nLel0_fast_timebase_trap:")
    start = locore.rindex("\n#if ", 0, label)
    stop = locore.index("\n#endif", locore.index("\nLel0_fast_timebase_fallback:")) + len("\n#endif")
    handler = locore[start:stop]
    reads = re.findall(r"^\s*mrs\s+x0,\s*(\w+)", handler, re.M)
    assert reads == ["CNTVCT_EL0", "CNTVCT_EL0"], reads
    assert re.search(r"mrs\s+x0, CNTVCT_EL0\s+isb\s+sy[^\n]*\n\s+ldr", handler)

    source = work / "fasttrap.S"
    source.write_text(ASSEMBLY_PREAMBLE + entry + "\n\tret\n" + handler + "\n")
    for name, flags, expected_returns in (
        ("development", ["-DDEVELOPMENT=1"], 2),
        ("release", [], 2),
        ("continuous_hwclock", ["-DHAS_CONTINUOUS_HWCLOCK=1"], 1),
        ("guarded_vector", ["-D__ARM_KERNEL_PROTECT__=1"], 0),
    ):
        obj = work / (name + ".o")
        args = ["clang", "-target", "arm64-apple-darwin", "-march=armv8.5a+crypto",
                "-DARM64_BOARD_CONFIG_BCM2837=1", *flags, "-I", xnu / "osfmk/arm64", source]
        subprocess.run([*args, "-c", "-o", obj], check=True)
        preprocessed = subprocess.check_output([*args, "-E", "-P"], text=True)
        assert len(re.findall(r"^\s*ERET_NO_STRAIGHT_LINE_SPECULATION\s*$",
                              preprocessed, re.M)) == expected_returns, name
        assert ("_timebase_validation@page" in preprocessed) == (name == "development"), name
    print("EL0 fast trap assembly: 4 variants passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path, help="staged k273 XNU source")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="timebase-fasttrap-") as path:
        work = Path(path)
        assemble(args.xnu, work)
        binary = work / "timebase-fasttrap-host"
        subprocess.run(["clang", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", args.xnu / "osfmk/arm64",
                        Path(__file__).with_name("timebase-fasttrap-host.c"), "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
