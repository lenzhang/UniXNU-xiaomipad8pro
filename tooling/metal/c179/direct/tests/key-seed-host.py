#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Drive the real withComputeAir -> linked_air_info path with a stored key seed."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("direct_dylib", type=Path)
parser.add_argument("output", type=Path)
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
dynamic = (direct / "DirectDynamicLibrary.inc").read_text()
commands = (direct / "DirectCommands.inc").read_text()
render = (direct / "DirectRender.inc").read_text()
parts = {
    # Owner declarations, parse helper and the function/library interfaces.
    "A": metal[metal.index("struct PianoNamAirLibrary;"):metal.index("@implementation NAMDirectFunction")],
    # The real constant snapshot helpers feeding computeConstants.
    "F": metal[metal.index("@interface MTLFunctionConstantValues (NAMDirectConstantAccess)"):
              metal.index("@interface NAMDirectLibrary :")],
    "B": dynamic[dynamic.index("static void directAppendLibraries"):
                dynamic.index("static NSData* directCompileLibrary")],
    # The key seed declaration and the owner slot trampoline.
    "C": commands[commands.index('extern "C" const unsigned char* piano_nam_air_library_key_seed'):
                  commands.index("// END direct shader key seed slot") + len("// END direct shader key seed slot")],
    "D": commands[commands.index("static native::LinkedAirFunction directAirFunction"):
                  commands.index("static bool directIsolatedKernel")],
    # The render stage descriptor with its object check.
    "G": commands[commands.index("static void verifyObject("):commands.index("static native::Size nativeSize(")] +
         render[render.index("static piano_render_shader shader("):
                render.index("// `amplificationCount` above one")],
    # The real queryInfoWithMaxThreads body, verbatim.
    "E": commands[commands.index("- (void)queryInfoWithMaxThreads:",
                                 commands.index("@implementation NAMDirectComputePipeline")):
                  commands.index("- (native::Pipeline)variant:",
                                commands.index("@implementation NAMDirectComputePipeline"))],
}
for name, text in parts.items():
    (work / f"key-seed-part{name}.inc").write_text(text)

cxx = ["xcrun", "clang++", "-target", f"{arch}-apple-macos14.0", "-std=c++20", "-O1", "-g",
       "-fobjc-arc", "-Wno-incomplete-implementation", "-Wno-protocol",
       "-Wno-objc-protocol-property-synthesis", "-Wno-deprecated-declarations"]
test = work / "key-seed-host"
subprocess.run(cxx + ["-I", work, "-I", direct.parent.parent / "direct-a830", here / "key-seed-host.mm",
                      args.direct_dylib.with_name("libpiano_a830_direct_mock.a"), dylib,
                      "-framework", "Foundation", "-framework", "Metal", "-o", test], check=True)

run = subprocess.run([test, *fixtures], capture_output=True, text=True)
print(run.stdout, end="")
print(run.stderr, end="", flush=True)
raise SystemExit(run.returncode)