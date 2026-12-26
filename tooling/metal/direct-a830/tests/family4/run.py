#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline Direct front-end tests. Run with nice -n 19 python3 run.py."""
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]
DIRECT = ENGINE.parent / "c179/direct"


def section(source, start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


def build(directory, name):
    executable = directory / name
    subprocess.run(["xcrun", "clang++", "-std=c++20", "-fobjc-arc", "-O1",
                    "-Wno-deprecated-declarations", "-I", directory, "-I", ENGINE,
                    "-I", DIRECT, HERE / (name + ".mm"), "-framework", "Foundation",
                    "-framework", "Metal", "-o", executable], check=True)
    subprocess.run([executable], check=True)


def pipeline(directory):
    # Compile the methods themselves. Stub the native backend, never create a
    # system device or open an accelerator. Includes last only for this run.
    device = (DIRECT / "DirectDevice.inc").read_text()
    methods = section(device, "- (BOOL)supportsFamily:", "// Truthful A830 Direct")
    for name in ("supportsMTL4CommandQueue", "supportsMTL4ComputeCommandEncoder",
                 "supportsMTL4Compiler", "supportsImageBlocks", "supportsTileShaders"):
        methods += section(device, "- (BOOL)" + name + " ", "\n") + "\n"
    methods += section(device, "- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:",
                       "- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:")
    (directory / "Methods.inc").write_text(methods)
    (directory / "Creation.inc").write_text(
        section(device, "static bool wantsPipelineReflection", "static native::DirectShaderArchiveAccess") +
        section(device, "static NAMDirectComputePipeline* makeDirectComputePipeline", "static void reportAllocationFailure"))
    build(directory, "pipeline")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        os.environ["TMPDIR"] = tmp
        os.environ["CLANG_MODULE_CACHE_PATH"] = str(Path(tmp) / "modules")
        pipeline(Path(tmp))
