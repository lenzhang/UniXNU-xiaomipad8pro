#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline Direct front-end tests. Run with nice -n 19 python3 run.py."""
import argparse
import os
import runpy
from pathlib import Path
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]
DIRECT = ENGINE.parent / "c179/direct"


def section(source, start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


def build(directory, name, *arguments):
    executable = directory / name
    subprocess.run(["xcrun", "clang++", "-std=c++20", "-fobjc-arc", "-O1",
                    "-Wno-deprecated-declarations", "-I", directory, "-I", ENGINE,
                    "-I", DIRECT, HERE / (name + ".mm"), "-framework", "Foundation",
                    "-framework", "Metal", "-o", executable], check=True)
    subprocess.run([executable, *arguments], check=True)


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
        section((DIRECT / "DirectReflection.inc").read_text(), "static void directReadOnlySlots",
                "static NAMDirectComputeReflection* directComputePipelineReflection") +
        section(device, "static bool wantsPipelineReflection", "static native::DirectShaderArchiveAccess") +
        section(device, "static NAMDirectComputePipeline* makeDirectComputePipeline", "static void reportAllocationFailure"))
    metal = (DIRECT / "DirectMetal.inc").read_text()
    (directory / "Entries.inc").write_text(section(metal, "template <typename Visit>\nstatic bool forEachMetallibEntry",
                                                  "static NSNumber* directRawFunctionEntry"))
    build(directory, "pipeline", directory / "panel.metallib", directory / "capture.metallib")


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
    for source in (capture, HERE / "blur.metal"):
        output = directory / source.with_suffix(".air").name
        subprocess.run(["xcrun", "metal", "-std=metal3.1", "-c", source, "-o", output], check=True)
        objects.append(output)
    subprocess.run(["xcrun", "metallib", *objects, "-o", directory / "panel.metallib"], check=True)
    subprocess.run(["xcrun", "metallib", objects[0], "-o", directory / "capture.metallib"], check=True)


def login():
    # Read the four private RGBA16F passes feeding the displayed panel.
    fixture = runpy.run_path(str(DIRECT / "recordings/synth_recordings.py"))
    sizes, targets, sources = {}, {}, {}
    for line in fixture["ws_loginwindow"](frames=1).splitlines():
        row = line.split()
        if row[0] == "tex":
            sizes[int(row[1])] = tuple(map(int, row[3:6]))
        elif row[0] == "render":
            targets["e" + row[1]] = int(row[5].split("=")[1].split(",")[0])
        elif row[0] in targets and row[1] == "ft":
            sources.setdefault(targets[row[0]], []).append(int(row[3]))
        elif row[0] == "swap":
            surface = int(row[2])
    wallpaper, panel = sources[surface][:2]
    _, width, height = sizes[surface]
    steps = []
    dst = panel
    while dst != wallpaper:
        fmt, w, h = sizes[dst]
        if fmt != fixture["RGBA16F"] or len(steps) >= 4:
            raise ValueError("unexpected login blur chain")
        src = sources[dst][0]
        steps.append(f"{{{src},{dst},{w},{h}}}")
        dst = src
    if len(steps) != 4:
        raise ValueError("missing login blur pass")
    return (f"constexpr unsigned surface={surface}, wallpaper={wallpaper}, panel={panel};\n"
            f"constexpr unsigned width={width}, height={height};\n"
            "struct Pass { unsigned src, dst, w, h; };\n"
            "constexpr Pass passes[] = {" + ", ".join(reversed(steps)) + "};\n")


def history():
    def show(revision, file):
        path = (DIRECT / file).relative_to(ENGINE.parents[2])
        return subprocess.check_output(["git", "show", f"{revision}:{path}"], env=GIT_ENV, cwd=HERE, text=True)

    ladder = section(show("a4a954167", "DirectDevice.inc"), "- (BOOL)supportsFamily:", "- (BOOL)deviceSupportsFeatureSet:")
    predicate = section(show("d76722664^", "DirectMetal.inc"), "const bool storageWritable =", "auto bo =")
    return ("#define HAS_HISTORY 1\n@interface HistoricalDevice : NSObject\n@end\n@implementation HistoricalDevice\n"
            + ladder + "@end\nstatic bool oldWritable(tex::Format f, MTLTextureUsage usage) {\n"
            "const auto& info = tex::format_info(f);\n" +
            predicate.replace("format->texture", "f").replace("self.usage", "usage") + "return storageWritable; }\n")


def replay(directory, historical, composed):
    metal = (DIRECT / "DirectMetal.inc").read_text()
    write = section(metal, "constexpr MTLTextureUsage kDirectTextureUsageBlockWritesOnly", "static uint8_t directVideoMatrix")
    (directory / "Writable.inc").write_text(write + (history() if historical else ""))
    (directory / "Login.inc").write_text(login())
    build(directory, "replay", *(["--composed"] if composed else []))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--history", action="store_true", help="also compile pre-fix predicates from local git")
    parser.add_argument("--composed", action="store_true", help="require the shared output model correction")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        os.environ["TMPDIR"] = tmp
        os.environ["CLANG_MODULE_CACHE_PATH"] = str(Path(tmp) / "modules")
        shaders(Path(tmp))
        pipeline(Path(tmp))
        pixels(Path(tmp))
        replay(Path(tmp), args.history, args.composed)
