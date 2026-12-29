#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The Direct driver's transport over Metal's own device code, without a GPU and without a compiler service.

usage: metal_host.py BUILD OUTPUT     BUILD: out/direct-a830/arm64 of a finished build; OUTPUT: a new directory
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
root = here.parents[4]
direct, engine = root / "tooling/metal/c179/direct", root / "tooling/metal/direct-a830"
build, work = Path(sys.argv[1]).resolve() / "src/piano-direct-a830", Path(sys.argv[2]).resolve()
work.mkdir(parents=True)
# As in the bundle: the driver and its compiler are neighbours.
for name in ("libpiano_a830_direct.dylib", "libpiano_a830_compiler.dylib"):
    shutil.copy2(build / name, work)
subprocess.run([sys.executable, "-B", direct / "extract-source-compiler.py",
                root / "tooling/metal/c179/adapter/NativeBridgeMetalFrontend.mm", work / "DirectSourceCompiler.inc"], check=True)
sanitize = os.environ.get("SANITIZE")
subprocess.run(["xcrun", "clang++", "-arch", "arm64", "-std=c++20", "-O1", "-g", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                *([f"-fsanitize={sanitize}"] if sanitize else []),
                "-I", work, "-I", direct, "-I", engine, here / "metal-host.mm", here / "metal-service.mm", "-o", work / "metal-host",
                work / "libpiano_a830_direct.dylib", "-Wl,-rpath,@loader_path", "-framework", "Foundation", "-framework", "Metal"],
               check=True)
kernel = work / "kernel.metal"
kernel.write_text("""#include <metal_stdlib>
using namespace metal;
kernel void k(device float4 *a [[buffer(0)]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
              constant float &scale [[buffer(1)]], uint i [[thread_position_in_grid]])
{ a[i] = sin(a[i]) * scale + t.sample(s, a[i].xy, level(0)); }
""")
subprocess.run(["xcrun", "-sdk", "macosx", "metal", "-std=metal3.1", kernel, "-o", work / "kernel.metallib"], check=True)
sys.exit(subprocess.run([work / "metal-host", work / "kernel.metallib", "k", work / "libpiano_a830_compiler.dylib", "8"],
                        timeout=120).returncode)
