#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Standalone CPU tests. Add --composed in an export with the shared U9 hunks."""
import argparse
from pathlib import Path
import os
import re
import subprocess
import tempfile

direct = Path(__file__).resolve().parents[1]
kit = direct.parents[2] / "package/PianoA830/kits/AdrenoPM4"
frontend = direct.parent / "c179/direct"


def section(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def snippets():
    # Build the CPU-only planner without the three generated Mesa packet helpers.
    gmem = (direct / "tiler/GmemPass.hpp").read_text()
    yield section(gmem, "namespace piano::", "// tu_clear_blit.cc format_to_ifmt")
    yield gmem[gmem.index("inline const std::optional<Attachment>& attachment"):]
    yield (direct / "tiler/DirectGmemTiler.cpp").read_text().replace('#include "GmemPass.hpp"', '')
    engine = (direct / "render/DirectRenderEngine.cpp").read_text()
    yield section(engine, "tiler::Format native_format(", "auto surfaces(")
    sysmem = (direct / "sysmem/DirectSysmemPass.cpp").read_text()
    yield section(sysmem, "const tex::FormatInfo& resolve_format(", "std::optional<FlagSurface> resolve_flags")
    yield "bool average_samples(const tex::FormatInfo& f, bool packed) {"
    yield section(sysmem, "const bool average =", "const bool half =")
    yield "return average; }"
    c_api = (direct / "render/DirectRenderC.cpp").read_text()
    yield section(c_api, "rop::PixelFormat attachment_format(", "void set_attachment(")
    texture = (direct / "texture.cpp").read_text()
    yield "namespace piano::a830::tex {"
    yield section(texture, "namespace {\nuint64_t span_bytes", "TextureLayout xr_linear_layout(")
    yield "}"
    metal = (frontend / "DirectMetal.inc").read_text()
    yield section(metal, "static bool directDepth16BesideStencil(", "[[maybe_unused]] static piano_render_depth_stencil").replace("desc.", "desc->")
    dev = (frontend / "DirectDevice.inc").read_text()
    yield "void positions(MTLSamplePosition* positions, size_t count)"
    yield section(dev, "- (void)getDefaultSamplePositions:", "- (BOOL)supportsPrimitiveType:").split("\n", 1)[1]
    for name in ["supports32BitMSAA", "isDepth24Stencil8PixelFormatSupported"]:
        assert f"- (BOOL){name} {{ return YES; }}" in dev
    for name in ["supports32bpcMSAATextures", "isMsaa32bSupported"]:
        assert f"- (BOOL){name} {{ return self.supports32BitMSAA; }}" in dev
    # Run the production shader arithmetic on CPU samples. Strip only the
    # Metal declaration attributes and address-space / stage qualifiers.
    shader = (direct / "kernels/video_codec.metal").read_text()
    depth = section(shader, "struct ResolvedDepth", "static int4 pvrtc_colour")
    depth = depth.replace("constant ", "const ")
    yield re.sub(r"\[\[.*?\]\]|\bfragment ", "", depth)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--composed", action="store_true", help="exercise the shared resolve and frontend hunks")
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix=".depthplus-", dir=Path.cwd()) as work:
    path = Path(work)
    os.environ["TMPDIR"] = str(path)

    def run(*command):
        subprocess.run(["nice", "-n", "19", *command], check=True, cwd=path)

    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-ffp-contract=off"]
    run("clang", "-std=c11", *flags, "-c", kit / "AdrenoPM4.c", "-o", "kit.o")
    cxx = ["clang++", "-std=c++20", *flags, "-Wall", "-Wextra", "-Werror",
           "-Wno-missing-field-initializers", "-I", kit, "-I", path, "-I", direct]
    run(*cxx, "-c", direct / "rop/DirectRopStatePm4.cpp", direct / "tex/DirectTextureDescriptors.cpp")

    def test(name):
        run(*cxx, direct / f"tests/{name}.cpp", "DirectRopStatePm4.o",
            "DirectTextureDescriptors.o", "kit.o", "-o", name)
        run(path / name)

    test("depthplus")
    if args.composed:
        (path / "depthplus-inline.hpp").write_text("\n".join(snippets()))
        test("depthplus-resolve")
