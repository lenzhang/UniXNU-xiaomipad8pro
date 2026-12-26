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


def pixels(directory):
    engine = (ENGINE / "engine.cpp").read_text()
    geometry = section(engine, "void Engine::prepare_regions(", "Fence Engine::dispatch_threads(")
    (directory / "Geometry.inc").write_text(geometry[geometry.index("    Size full{}, tail{};"):geometry.rindex("}")])
    (directory / "Region.inc").write_text(section(engine, "struct DispatchRegion {", "struct ResourceBindings {"))
    build(directory, "pixels")


def shaders(directory):
    case = (DIRECT / "cases/101-ca-backdrop-capture.inc").read_text()
    capture = directory / "capture.metal"
    capture.write_text(section(case, '@R"msl(', ')msl"').split("(", 1)[1])
    objects = []
    exports = set()
    for source in (capture, HERE / "blur.metal"):
        output = directory / source.with_suffix(".air").name
        subprocess.run(["xcrun", "metal", "-std=metal3.1", "-c", source, "-o", output], check=True)
        objects.append(output)
        symbols = subprocess.check_output(["xcrun", "metal-nm", output], text=True)
        exports.update(row.split()[-1].lstrip("_") for row in symbols.splitlines() if " T " in row)
    subprocess.run(["xcrun", "metallib", *objects, "-o", directory / "panel.metallib"], check=True)
    kernels = {"backdrop_capture_tile", "panel_downsample", "panel_horizontal", "panel_vertical"}
    if kernels - exports:
        raise RuntimeError(f"missing fixture exports {kernels - exports}")
    print("PASS offline Metal link, four fixture exports", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        os.environ["TMPDIR"] = tmp
        os.environ["CLANG_MODULE_CACHE_PATH"] = str(Path(tmp) / "modules")
        pipeline(Path(tmp))
        shaders(Path(tmp))
        pixels(Path(tmp))
