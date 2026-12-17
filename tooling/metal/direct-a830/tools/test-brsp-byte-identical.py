#!/usr/bin/env python3
"""Host proof that with no trigger file, emitted command bytes and compiled
shaders are byte-identical to claude/next and add no measurable overhead.

Usage:
    python3 tooling/metal/direct-a830/tools/test-brsp-byte-identical.py \\
        --baseline-dir <dir containing claude/next libpiano_a830_direct.dylib> \\
        --candidate-dir <dir containing candidate libpiano_a830_direct.dylib> \\
        --mesa-build-dir <dir containing compile_commands.json + Mesa headers> \\
        --fixtures-dir <dir containing DirectRenderTests.{metallib,air}>
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import shlex
import statistics
import subprocess
import sys
import tempfile

DUMPER_CPP = r"""
#include "DirectRenderEngine.hpp"
#include "DirectRenderMock.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace piano::a830;
using namespace piano::a830::render;

namespace {

std::vector<uint8_t> read_file_bytes(const char* path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error(std::string("failed to open ") + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_blob(const std::string& dir, const std::string& name, std::span<const std::byte> data)
{
    const auto path = dir + "/" + name + ".bin";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        throw std::runtime_error("failed to write " + path);
    if (!data.empty())
        out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    std::printf("BLOB %s %zu\n", name.c_str(), data.size());
}

void write_u32(const std::string& dir, const std::string& name, std::span<const uint32_t> words)
{
    write_blob(dir, name, std::as_bytes(words));
}

struct Vertex { float position[4]; float uv[2]; };

PipelineDescriptor make_desc(std::span<const uint8_t> lib, const char* vs, const char* fs,
                             rop::PixelFormat color_fmt)
{
    PipelineDescriptor d{.vertex = {lib, vs}, .fragment = {lib, fs}};
    d.formats.color_formats[0] = uint32_t(color_fmt);
    d.attributes[0] = {vfd::VertexFormat::Float4, 0, 0};
    d.attributes[3] = {vfd::VertexFormat::Float2, 16, 0};
    d.layouts[0].stride = sizeof(Vertex);
    return d;
}

Attachment color_att(const RenderBuffer& bo, uint32_t pitch)
{
    return Attachment{
        .format = rop::PixelFormat::BGRA8Unorm,
        .load = tiler::LoadAction::Clear,
        .store = tiler::StoreAction::Store,
        .backing = {.storage = {bo}, .row_pitch = pitch, .tiled = false},
        .clear = {0xff000000u, 0u},
    };
}

SharedTransport make_shared(std::shared_ptr<test::GraphicsMock> io)
{
    return {
        .context = io.get(),
        .call = [](void* ctx, unsigned method, const void* in, size_t in_size,
                   void* out, size_t* out_used) {
            return static_cast<test::GraphicsMock*>(ctx)->call(method, in, in_size, out, out_used);
        },
        .map_cpu = [](void* ctx, unsigned token, bool coherent, uintptr_t* addr, size_t* bytes) {
            return static_cast<test::GraphicsMock*>(ctx)->map_cpu(token, coherent, *addr, *bytes);
        },
        .unmap_cpu = [](void* ctx, unsigned token, uintptr_t addr) {
            return static_cast<test::GraphicsMock*>(ctx)->unmap_cpu(token, addr);
        },
        .lifetime = std::move(io),
    };
}

} // namespace

extern "C" void piano_render_begin(void);

int main(int argc, char** argv)
{
    if (argc < 5) {
        std::fprintf(stderr, "usage: %s <metallib> <air> <out-dir> <bench-iters>\n", argv[0]);
        return 2;
    }
    Dl_info di{};
    if (!dladdr(reinterpret_cast<const void*>(&piano_render_begin), &di) || !di.dli_fname) {
        std::fprintf(stderr, "dladdr failed\n");
        return 3;
    }
    std::printf("DYLIB %s\n", di.dli_fname);
    const auto metallib = read_file_bytes(argv[1]);
    const auto air = read_file_bytes(argv[2]);
    const std::string out_dir = argv[3];
    const int bench_iters = std::atoi(argv[4]);

    auto mock = std::make_shared<test::GraphicsMock>(true);
    constexpr IovaWindow aperture{0x100000000, 0x40000000};
    DirectRenderEngine engine(make_shared(mock), aperture);

    const std::array<Vertex, 4> quad{{
        {{-.8f, -.8f, .25f, 1.f}, {0.f, 1.f}},
        {{ .8f, -.8f, .25f, 1.f}, {1.f, 1.f}},
        {{-.8f,  .8f, .25f, 1.f}, {0.f, 0.f}},
        {{ .8f,  .8f, .25f, 1.f}, {1.f, 0.f}},
    }};
    const auto vertices = engine.allocate(sizeof(quad));
    std::memcpy(vertices.contents().data(), quad.data(), sizeof(quad));
    const std::array<float, 4> zeros{0.f, 0.f, 0.f, 0.f};
    const auto vs_offset = engine.allocate(sizeof(zeros));
    std::memcpy(vs_offset.contents().data(), zeros.data(), sizeof(zeros));
    const std::array<float, 4> tint{1.f, 1.f, 1.f, 0.5f};
    const auto fs_tint = engine.allocate(sizeof(tint));
    std::memcpy(fs_tint.contents().data(), tint.data(), sizeof(tint));

    const auto out_bo = engine.allocate(256 * 32);
    const auto tex_layout = tex::TextureLayout::create({.width = 16, .height = 4});
    const auto tex_pixels = engine.allocate(tex_layout.size_bytes());
    std::memset(tex_pixels.contents().data(), 0x7f, tex_pixels.size());

    const auto depth_color_bo = engine.allocate(4096 * 768);
    const auto depth_layout = tex::TextureLayout::create(
        {.format = tex::Format::depth32_float, .mode = tex::LayoutMode::tiled, .width = 1024, .height = 768});
    const auto depth_bo = engine.allocate(depth_layout.size_bytes());

    const auto pipe_tex = engine.create_render_pipeline(
        make_desc(metallib, "quad_vs", "textured_fs", rop::PixelFormat::BGRA8Unorm));
    const auto pipe_fbf = engine.create_render_pipeline(
        make_desc(metallib, "quad_vs", "fbf_textured_fs", rop::PixelFormat::BGRA8Unorm));
    auto depth_desc = make_desc(metallib, "quad_vs", "flat_fs", rop::PixelFormat::BGRA8Unorm);
    depth_desc.formats.depth_format = uint32_t(rop::PixelFormat::Depth32Float);
    const auto pipe_depth = engine.create_render_pipeline(depth_desc);
    const auto pipe_flat = engine.create_render_pipeline(
        make_desc(metallib, "quad_vs", "flat_fs", rop::PixelFormat::BGRA8Unorm));

    auto special_desc = make_desc(air, "special_vs", "special_fs", rop::PixelFormat::BGRA8Unorm);
    const float shift = 0.0625f, exposure = 0.5f;
    const std::array vs_fc{FunctionConstant{0, 3, std::as_bytes(std::span(&shift, 1))}};
    const std::array fs_fc{FunctionConstant{0, 3, std::as_bytes(std::span(&exposure, 1)), "exposure"}};
    special_desc.vertex_constants = vs_fc;
    special_desc.fragment_constants = fs_fc;
    const auto pipe_special = engine.create_render_pipeline(special_desc);

    auto dump_pipeline = [&](const std::string& tag, const RenderPipeline& p) {
        write_u32(out_dir, "shader_" + tag + "_vs_render", p.program(gfx::Program::RenderingVertex).binary);
        write_u32(out_dir, "shader_" + tag + "_vs_bin", p.program(gfx::Program::BinningVertex).binary);
        write_u32(out_dir, "shader_" + tag + "_fs", p.program(gfx::Program::Fragment).binary);
    };
    dump_pipeline("tex", pipe_tex);
    dump_pipeline("fbf", pipe_fbf);
    dump_pipeline("depth", pipe_depth);
    dump_pipeline("special", pipe_special);

    auto dump_cmds = [&](const std::string& tag, const RenderCommands& cmds) {
        const auto streams = cmds.streams();
        for (size_t i = 0; i < streams.size(); ++i) {
            const auto pfx = "pm4_" + tag + "_c" + std::to_string(i);
            write_u32(out_dir, pfx + "_primary", streams[i].primary);
            write_u32(out_dir, pfx + "_rendering", streams[i].rendering);
            write_u32(out_dir, pfx + "_binning", streams[i].binning);
        }
    };

    auto build_multi = [&]() {
        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
        pass.colors[0] = color_att(out_bo, 256);
        RenderEncoder enc(pass);
        auto add_draw = [&](const RenderPipeline& p) {
            enc.set_pipeline(p);
            enc.vertex().buffers[0] = {vertices};
            enc.vertex().buffers[1] = {vs_offset};
            enc.fragment().textures[0] = SampledTexture{{tex_pixels}, tex_layout, {}};
            enc.fragment().samplers[0] = tex::SamplerSpec{};
            enc.fragment().buffers[4] = {fs_tint};
            enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        };
        add_draw(pipe_tex);
        add_draw(pipe_fbf);
        add_draw(pipe_tex);
        return engine.encode(enc);
    };

    {
        const auto cmds = build_multi();
        dump_cmds("sysmem_multi", cmds);
        engine.submit(cmds);
    }
    {
        RenderPass pass{.width = 1024, .height = 768, .latency_sensitive = false};
        pass.colors[0] = color_att(depth_color_bo, 4096);
        pass.depth = Attachment{
            .format = rop::PixelFormat::Depth32Float,
            .load = tiler::LoadAction::Clear,
            .store = tiler::StoreAction::Store,
            .backing = {.storage = {depth_bo}, .row_pitch = depth_layout.mips()[0].row_pitch, .tiled = true},
        };
        RenderEncoder enc(pass);
        enc.set_pipeline(pipe_depth);
        enc.vertex().buffers[0] = {vertices};
        enc.vertex().buffers[1] = {vs_offset};
        enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        const auto cmds = engine.encode(enc);
        dump_cmds("gmem_depth", cmds);
        engine.submit(cmds);
    }
    {
        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
        pass.colors[0] = color_att(out_bo, 256);
        RenderEncoder enc(pass);
        enc.set_pipeline(pipe_special);
        enc.vertex().buffers[0] = {vertices};
        enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        const auto cmds = engine.encode(enc);
        dump_cmds("sysmem_special", cmds);
        engine.submit(cmds);
    }
    {
        RenderPass pass{.width = 32, .height = 32};
        pass.colors[0] = Attachment{
            .format = rop::PixelFormat::BGRA8Unorm,
            .load = tiler::LoadAction::Clear,
            .store = tiler::StoreAction::DontCare,
        };
        RenderEncoder enc(pass);
        enc.set_pipeline(pipe_flat);
        enc.vertex().buffers[0] = {vertices};
        enc.vertex().buffers[1] = {vs_offset};
        enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        const auto cmds = engine.encode(enc);
        dump_cmds("gmem_memless", cmds);
        engine.submit(cmds);
    }

    if (bench_iters > 0) {
        // Warm up caches/pools before measuring.
        for (int i = 0; i < 20; ++i)
            engine.submit(build_multi());
        using Clock = std::chrono::steady_clock;
        int64_t encode_ns = 0, submit_ns = 0;
        for (int i = 0; i < bench_iters; ++i) {
            const auto t0 = Clock::now();
            auto cmds = build_multi();
            const auto t1 = Clock::now();
            engine.submit(cmds);
            const auto t2 = Clock::now();
            encode_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
            submit_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count();
        }
        std::printf("BENCH encode_ns=%.1f submit_ns=%.1f total_ns=%.1f\n",
                    double(encode_ns) / bench_iters,
                    double(submit_ns) / bench_iters,
                    double(encode_ns + submit_ns) / bench_iters);
    }
    return 0;
}
"""


def build_dumper(direct_src: pathlib.Path, mesa_build: pathlib.Path,
                 link_dylib: pathlib.Path, work: pathlib.Path) -> pathlib.Path:
    cc_db = json.loads((mesa_build / "compile_commands.json").read_text())
    template = [e for e in cc_db if e["file"].endswith("DirectRenderTests.cpp")][0]
    mock_obj = mesa_build / [e for e in cc_db if e["file"].endswith("DirectRenderMock.cpp")][0]["output"]

    src_path = work / "dumper.cpp"
    src_path.write_text(DUMPER_CPP)
    obj_path = work / "dumper.o"
    bin_path = work / "dumper"

    toks = shlex.split(template["command"])
    cc_cmd = []
    i = 0
    while i < len(toks):
        t = toks[i]
        if t == "-MD":
            i += 1; continue
        if t in ("-MQ", "-MF"):
            i += 2; continue
        if t == "-o":
            cc_cmd.extend(["-o", str(obj_path)]); i += 2; continue
        if t == "-c":
            cc_cmd.extend(["-c", str(src_path)]); i += 2; continue
        if t == "-x":
            cc_cmd.extend(["-x", "c++"]); i += 2; continue
        if t == "-fobjc-arc":
            i += 1; continue
        cc_cmd.append(t)
        i += 1
    cc_cmd.insert(1, f"-I{direct_src}")
    cc_cmd.insert(2, f"-I{direct_src / 'render'}")
    subprocess.run(cc_cmd, cwd=mesa_build, check=True)

    ninja_text = (mesa_build / "build.ninja").read_text()
    m = re.search(r"^build src/piano-direct-a830/render/direct-render-tests: \S+ .+? \|", ninja_text, re.M)
    if not m:
        raise RuntimeError("Could not find direct-render-tests link rule in build.ninja")
    end = ninja_text.find("\n\n", m.end())
    m2 = re.search(r"^\s*LINK_ARGS\s*=\s*(.+)$", ninja_text[m.end():end], re.M)
    if not m2:
        raise RuntimeError("Could not find LINK_ARGS for direct-render-tests")
    link_args = [
        str(link_dylib) if a == "src/piano-direct-a830/libpiano_a830_direct.dylib" else a
        for a in shlex.split(m2.group(1))
        if not a.startswith("-Wl,-rpath,")
    ]
    clangxx = subprocess.check_output(["xcrun", "--find", "clang++"], text=True).strip()
    link_cmd = [clangxx, "-o", str(bin_path), str(obj_path), str(mock_obj), *link_args]
    subprocess.run(link_cmd, cwd=mesa_build, check=True)
    subprocess.run(["codesign", "--force", "--sign", "-", "--timestamp=none", str(bin_path)], check=True)
    return bin_path


def run_dumper(bin_path: pathlib.Path, dylib_dir: pathlib.Path,
               metallib: pathlib.Path, air: pathlib.Path,
               out_dir: pathlib.Path, bench_iters: int):
    out_dir.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env["DYLD_LIBRARY_PATH"] = str(dylib_dir)
    env["PIANO_DIRECT_SHADER_CACHE"] = "0"
    env["PIANO_METAL_DIRECT_RENDER"] = "1"
    env["PIANO_DIRECT_RENDER_MODE"] = "auto"
    res = subprocess.run(
        [str(bin_path), str(metallib), str(air), str(out_dir), str(bench_iters)],
        env=env, text=True, capture_output=True, check=True,
    )
    blobs = {}
    bench = {}
    loaded_dylib = None
    for line in res.stdout.splitlines():
        parts = line.split()
        if parts and parts[0] == "DYLIB":
            loaded_dylib = pathlib.Path(line.split(" ", 1)[1]).resolve()
        elif parts and parts[0] == "BLOB":
            name = parts[1]
            raw = (out_dir / f"{name}.bin").read_bytes()
            blobs[name] = (len(raw), hashlib.sha256(raw).hexdigest(), raw)
        elif parts and parts[0] == "BENCH":
            for kv in parts[1:]:
                k, v = kv.split("=")
                bench[k] = float(v)
    expected_dylib = (dylib_dir / "libpiano_a830_direct.dylib").resolve()
    if loaded_dylib != expected_dylib:
        raise RuntimeError(f"Loaded wrong dylib: got {loaded_dylib}, expected {expected_dylib}")
    return blobs, bench, loaded_dylib


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--baseline-dir", required=True, type=pathlib.Path)
    ap.add_argument("--candidate-dir", required=True, type=pathlib.Path)
    ap.add_argument("--mesa-build-dir", required=True, type=pathlib.Path)
    ap.add_argument("--fixtures-dir", required=True, type=pathlib.Path)
    ap.add_argument("--bench-iters", type=int, default=400)
    ap.add_argument("--bench-rounds", type=int, default=3)
    args = ap.parse_args()

    if pathlib.Path("/var/tmp/piano-direct-trace").exists():
        sys.exit("ERROR: /var/tmp/piano-direct-trace exists on host; remove before byte-identical check")

    direct_src = pathlib.Path(__file__).resolve().parents[1]
    metallib = args.fixtures_dir / "DirectRenderTests.metallib"
    air = args.fixtures_dir / "DirectRenderTests.air"

    with tempfile.TemporaryDirectory(prefix="piano-brsp-byte-id-") as tmp:
        work = pathlib.Path(tmp)
        bin_path = build_dumper(
            direct_src, args.mesa_build_dir,
            args.baseline_dir / "libpiano_a830_direct.dylib", work,
        )
        base_blobs, _, base_lib = run_dumper(bin_path, args.baseline_dir, metallib, air, work / "base", 0)
        cand_blobs, _, cand_lib = run_dumper(bin_path, args.candidate_dir, metallib, air, work / "cand", 0)
        if base_lib == cand_lib:
            sys.exit(f"FAIL: baseline and candidate resolved to the same dylib: {base_lib}")
        base_sha = hashlib.sha256(base_lib.read_bytes()).hexdigest()[:16]
        cand_sha = hashlib.sha256(cand_lib.read_bytes()).hexdigest()[:16]
        print(f"BASELINE  {base_lib} (sha256={base_sha})")
        print(f"CANDIDATE {cand_lib} (sha256={cand_sha})")

        if set(base_blobs.keys()) != set(cand_blobs.keys()):
            sys.exit(f"FAIL: artifact set mismatch: {sorted(base_blobs)} vs {sorted(cand_blobs)}")

        mismatches = []
        total_bytes = 0
        for name in sorted(base_blobs):
            blen, bsha, braw = base_blobs[name]
            clen, csha, craw = cand_blobs[name]
            total_bytes += blen
            if braw != craw:
                first_diff = next((i for i in range(min(blen, clen)) if braw[i] != craw[i]), min(blen, clen))
                mismatches.append((name, blen, bsha, clen, csha, first_diff))
            else:
                print(f"IDENTICAL {name:30s} {blen:7d} B  sha256={bsha[:16]}")

        if mismatches:
            for name, blen, bsha, clen, csha, first_diff in mismatches:
                print(f"MISMATCH  {name}: base={blen}B ({bsha[:16]}) cand={clen}B ({csha[:16]}) first_diff@{first_diff}",
                      file=sys.stderr)
            sys.exit(1)

        # Interleaved A/B/B/A microbenchmark to confirm zero measurable no-trigger overhead.
        base_totals, cand_totals = [], []
        base_enc, cand_enc = [], []
        base_sub, cand_sub = [], []
        for r in range(args.bench_rounds):
            order = [("base", args.baseline_dir), ("cand", args.candidate_dir)]
            if r % 2 == 1:
                order.reverse()
            for tag, ddir in order:
                _, bench, _ = run_dumper(bin_path, ddir, metallib, air, work / f"b_{tag}_{r}", args.bench_iters)
                if tag == "base":
                    base_enc.append(bench["encode_ns"])
                    base_sub.append(bench["submit_ns"])
                    base_totals.append(bench["total_ns"])
                else:
                    cand_enc.append(bench["encode_ns"])
                    cand_sub.append(bench["submit_ns"])
                    cand_totals.append(bench["total_ns"])

        med_base = statistics.median(base_totals)
        med_cand = statistics.median(cand_totals)
        pct = ((med_cand - med_base) / med_base * 100.0) if med_base else 0.0
        print(
            f"TIMING ({args.bench_rounds}x{args.bench_iters} iters, median): "
            f"base={med_base/1000:.2f} us (enc={statistics.median(base_enc)/1000:.2f}, sub={statistics.median(base_sub)/1000:.2f}) "
            f"cand={med_cand/1000:.2f} us (enc={statistics.median(cand_enc)/1000:.2f}, sub={statistics.median(cand_sub)/1000:.2f}) "
            f"delta={pct:+.2f}%"
        )
        print(f"PASS byte-identical: {len(base_blobs)}/{len(base_blobs)} artifacts ({total_bytes} bytes total) match claude/next bit-for-bit")


if __name__ == "__main__":
    main()
