#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the Direct NAM stitching methods with the real AIR parser and a deterministic compiler reply."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("direct_dylib", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("--sanitize", choices=["address", "thread"])
parser.add_argument("--mutation", action="store_true")
args = parser.parse_args()
here = Path(__file__).resolve().parent
direct = here.parent
work = args.output.resolve()
work.mkdir()
dylib = work / args.direct_dylib.name
shutil.copyfile(args.direct_dylib, dylib)
arch = subprocess.check_output(["xcrun", "lipo", "-archs", dylib], text=True).strip()
subprocess.run(["xcrun", "install_name_tool", "-id", "@loader_path/" + dylib.name, dylib], check=True)
subprocess.run(["codesign", "-f", "-s", "-", dylib], check=True)

fixtures = []
for value in (17, 31):
    source = work / f"fixture-{value}.metal"
    source.write_text(f"""#include <metal_stdlib>
using namespace metal;
constant uint value [[function_constant(5)]];
kernel void shared(device uint* out [[buffer(0)]]) {{ out[0] = value + {value}; }}
""")
    library = source.with_suffix(".metallib")
    subprocess.run(["xcrun", "metal", "-std=metal3.1", "-mmacosx-version-min=14.0", source, "-o", library],
                   cwd=work, check=True)
    fixtures.append(library)

metal = (direct / "DirectMetal.inc").read_text()
device = (direct / "DirectDevice.inc").read_text()
frontend = (direct.parent / "adapter" / "NativeBridgeMetalFrontend.mm").read_text()
stitch = (direct / "DirectStitch.inc").read_text()
if args.mutation:
    original = "auto parsed = function.parsedAIR;"
    assert stitch.count(original) == 1
    # Restore the old per-specialization parse via the instrumented entry point.
    stitch = stitch.replace(original, "auto parsed = parseDirectAirLibrary(library);")
parts = [
    metal[metal.index("struct PianoNamAirLibrary;"):metal.index("static std::vector<piano_render_constant> renderConstants")],
    metal[metal.index("@interface NAMDirectLibrary :"):],
    frontend[frontend.index("static NSData *metallibFunctionBitcode"):frontend.index("static NSData *functionBitcode(")],
    stitch,
    "@implementation NAMDirectDeviceMethods",
    device[device.index("- (id<MTLLibrary>)newLibraryWithDAG:"):device.index("- (void)newLibraryWithDAG:")],
    "@end",
]
(work / "NAMStitchMethods.inc").write_text("\n".join(parts))
cxx = ["xcrun", "clang++", "-target", f"{arch}-apple-macos14.0", "-std=c++20", "-O1", "-g",
       "-fobjc-arc", "-Wno-incomplete-implementation", "-Wno-protocol",
       "-Wno-objc-protocol-property-synthesis", "-Wno-deprecated-declarations"]
if args.sanitize:
    cxx += [f"-fsanitize={args.sanitize}", "-fno-omit-frame-pointer"]
test = work / "stitch-cache-host"
subprocess.run(cxx + ["-I", work, "-I", direct, here / "stitch-cache-host.mm", direct / "DirectFailureAccounting.cpp", dylib,
                      "-framework", "Foundation", "-framework", "Metal", "-o", test], check=True)

environment = dict(os.environ)
if args.sanitize == "address":
    environment["ASAN_OPTIONS"] = "quarantine_size_mb=0:thread_local_quarantine_size_kb=0:halt_on_error=1"
if args.sanitize == "thread":
    environment["TSAN_OPTIONS"] = "halt_on_error=1"
run = subprocess.run([test, *fixtures, *(["reuse"] if args.sanitize == "address" else [])],
                     env=environment, capture_output=True, text=True)
print(run.stdout, end="")
print(run.stderr, end="", flush=True)
if args.mutation:
    if run.returncode != 1 or "FAIL serial container hash counts" not in run.stderr:
        raise SystemExit("expected the cache mutation to fail on the serial hash count")
    print("PASS mutation rejected by serial hash counters")
else:
    raise SystemExit(run.returncode)
