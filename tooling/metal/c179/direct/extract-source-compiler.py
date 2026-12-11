#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reuse the pinned c179 Metal source compiler without linking its Vulkan frontend."""
from pathlib import Path
import sys


def main():
    source, output = map(Path, sys.argv[1:])
    text = source.read_text()
    begin = text.index("typedef void (^NBCodeGenReply)")
    end = text.index("static NSError *nbError(", begin)
    compiler = text[begin:end]
    # These counters are reported by the legacy runtime, which is not linked here.
    telemetry = (
        "static std::atomic<uint32_t> gStitchMade,gStitchFailed;",
        "  gCompileCached++;",
        "  const uint64_t compileBegan=nowUs();",
        "  gTimeCompile.add(compileBegan);",
    )
    for line in telemetry:
        compiler = compiler.replace(line + "\n", "")
    compiler = "\n".join(line for line in compiler.split("\n") if "GLOG(" not in line)
    begin = text.index("static NSData *metallibFunctionBitcode(")
    end = text.index("static NSData *functionBitcode(", begin)
    output.write_text(compiler + "\n" + text[begin:end])


if __name__ == "__main__":
    main()
