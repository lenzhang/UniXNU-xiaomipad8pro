/* SPDX-License-Identifier: MIT */
// Host tests for the runtime trace trigger: absent file is silent; frames=N
// bounds the capture to N submits; match= dumps only the named draw; re-arm
// happens only on an mtime change; an unwritable output takes the os_log
// fallback. The trigger and output paths and the clock are injected through
// the engine's RuntimeTrace.
#include "DirectRenderEngine.hpp"
#include "DirectRenderTransport.hpp"
#include "DirectRenderMock.hpp"
#include "../pm4.hpp"
#include "../RegisterPack.hpp"
#include "../tex/DirectTextureIO.hpp"
#include "adreno_pm4.xml.h"
#include "fd6_hw.h"
#include "a8xx_descriptors.xml.h"

#include <IOSurface/IOSurface.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

using namespace piano::a830;
using namespace piano::a830::render;
namespace render_detail = piano::a830::render::detail;

namespace {

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

struct Vertex {
    float position[4], uv[2];
};
const std::array quad{
    Vertex{{-.8f, -.8f, .25f, 1}, {0, 1}},
    Vertex{{ .8f, -.8f, .25f, 1}, {1, 1}},
    Vertex{{-.8f,  .8f, .25f, 1}, {0, 0}},
    Vertex{{ .8f,  .8f, .25f, 1}, {1, 0}},
};
const std::array<uint16_t, 6> indices{0, 1, 2, 2, 1, 3};

template<class T>
RenderBuffer buffer(DirectRenderEngine& engine, const T& value)
{
    auto result = engine.allocate(sizeof(value));
    std::memcpy(result.contents().data(), &value, sizeof(value));
    return result;
}

PipelineDescriptor pipeline(std::span<const uint8_t> bytes, std::string_view vs,
                            std::string_view fs, rop::PixelFormat format)
{
    PipelineDescriptor descriptor{.vertex = {bytes, vs}, .fragment = {bytes, fs}};
    descriptor.formats.color_formats[0] = uint32_t(format);
    descriptor.attributes[0] = {vfd::VertexFormat::Float4, 0, 0};
    descriptor.attributes[3] = {vfd::VertexFormat::Float2, 16, 0};
    descriptor.layouts[0].stride = sizeof(Vertex);
    return descriptor;
}

Attachment color(RenderBuffer bo, uint32_t pitch)
{
    return {.format = rop::PixelFormat::BGRA8Unorm, .load = tiler::LoadAction::Clear,
            .store = tiler::StoreAction::Store, .backing = {.storage = {bo}, .row_pitch = pitch},
            .clear = {0xff000000u, 0u}};
}

struct Imported {
    RenderBuffer buffer;
    uint32_t pitch;
    uint64_t id;
};

Imported iosurface(DirectRenderEngine& engine, uint32_t w, uint32_t h, uint32_t format,
                   uint32_t pixel_bytes)
{
    const uint32_t stride = (w * pixel_bytes + 63) & ~63u;
    NSDictionary* properties = @{
        (__bridge NSString*)kIOSurfaceWidth: @(w), (__bridge NSString*)kIOSurfaceHeight: @(h),
        (__bridge NSString*)kIOSurfacePixelFormat: @(format),
        (__bridge NSString*)kIOSurfaceBytesPerElement: @(pixel_bytes),
        (__bridge NSString*)kIOSurfaceBytesPerRow: @(stride),
    };
    auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface != nullptr, "create host IOSurface");
    const bool locked = IOSurfaceLock(surface, 0, nullptr) == kIOReturnSuccess;
    auto owner = std::shared_ptr<const void>(surface, [locked](const void* value) {
        auto surface = (IOSurfaceRef)value;
        if (locked)
            IOSurfaceUnlock(surface, 0, nullptr);
        CFRelease(surface);
    });
    require(locked, "lock host IOSurface");
    auto bytes = std::span(static_cast<std::byte*>(IOSurfaceGetBaseAddress(surface)),
                           IOSurfaceGetAllocSize(surface));
    return {engine.import(bytes, std::move(owner), false, IOSurfaceGetID(surface)),
            uint32_t(IOSurfaceGetBytesPerRow(surface)), IOSurfaceGetID(surface)};
}

constexpr IovaWindow render_aperture{0x100000000, 0x40000000};

SharedTransport shared(std::shared_ptr<test::GraphicsMock> io)
{
    return {.context = io.get(),
        .call = [](void* context, unsigned method, const void* in, size_t in_size, void* out,
                   size_t* out_used) {
            return static_cast<test::GraphicsMock*>(context)->call(method, in, in_size, out, out_used);
        },
        .map_cpu = [](void* context, unsigned token, bool coherent, uintptr_t* address,
                      size_t* bytes) {
            return static_cast<test::GraphicsMock*>(context)->map_cpu(token, coherent, *address, *bytes);
        },
        .unmap_cpu = [](void* context, unsigned token, uintptr_t address) {
            return static_cast<test::GraphicsMock*>(context)->unmap_cpu(token, address);
        },
        .lifetime = std::move(io)};
}

// Advances 2 s per read so every submit-path check() clears the 1 Hz rate
// limit; the rate limit itself is exercised by the real clock elsewhere.
struct FakeClock {
    uint64_t now = 0;
    uint64_t operator()() { return now += 2'000'000'000ull; }
};

std::vector<std::string> read_lines(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    require(bool(file), "open trace output");
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(file, line))
        lines.push_back(line);
    return lines;
}

size_t count_starting(const std::vector<std::string>& lines, std::string_view prefix)
{
    return std::ranges::count_if(lines, [&](const auto& line) {
        return line.rfind(prefix, 0) == 0;
    });
}

bool any_starting(const std::vector<std::string>& lines, std::string_view prefix)
{
    return std::ranges::any_of(lines, [&](const auto& line) {
        return line.rfind(prefix, 0) == 0;
    });
}

void touch_trigger(const std::filesystem::path& path, std::string_view contents)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << contents;
}

struct TraceFixture {
    TraceFixture(std::span<const uint8_t> library, bool import_target = true)
        : transport(std::make_shared<test::GraphicsMock>()), engine(transport, render_aperture),
          output(import_target ? iosurface(engine, 64, 32, present::kFourccBgra8, 4) :
                                Imported{engine.allocate(64 * 32 * 4), 64 * 4, 0}), library(library) {}

    std::shared_ptr<test::GraphicsMock> transport;
    DirectRenderEngine engine;
    RenderBuffer vertices = buffer(engine, quad);
    RenderBuffer index = buffer(engine, indices);
    Imported output;
    std::span<const uint8_t> library;

    RenderPipeline program(std::string_view vs, std::string_view fs)
    {
        return engine.create_render_pipeline(pipeline(library, vs, fs, rop::PixelFormat::BGRA8Unorm));
    }

    // The engine's own submit bookkeeping, mirrored from the render tests.
    void submit(const RenderCommands& commands)
    {
        const auto old = transport->stats();
        const auto fence = engine.submit(commands);
        const auto now = transport->stats();
        require(fence != 0 && now.submitted - old.submitted == commands.streams().size() &&
                now.retired == now.submitted, "ABI v3 manifest submitted and retired");
    }

    // One frame's pass: clear-store BGRA output, one draw with an offset
    // viewport and scissor and a render_area smaller than the draw's union.
    RenderCommands offset_pass()
    {
        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true,
                        .render_area = tiler::Rect{2, 2, 16, 16}};
        pass.colors[0] = color(output.buffer, output.pitch);
        RenderEncoder encoder(pass);
        encoder.set_pipeline(program("quad_vs", "flat_fs"));
        encoder.vertex().buffers[0] = {vertices};
        encoder.state().viewport = rop::Viewport{10, 8, 32, 16};
        encoder.state().scissor = rop::ScissorRect{10, 8, 32, 16};
        encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4,
                      .instance_count = 1});
        return engine.encode(encoder);
    }

    // Two draws: quad_vs+flat_fs then quad_vs+textured_fs; the textured one
    // binds a sampled texture and its sampler.
    RenderCommands pair_pass()
    {
        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
        pass.colors[0] = color(output.buffer, output.pitch);
        RenderEncoder encoder(pass);
        encoder.set_pipeline(program("quad_vs", "flat_fs"));
        encoder.vertex().buffers[0] = {vertices};
        encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4,
                      .instance_count = 1});

        encoder.set_pipeline(program("quad_vs", "textured_fs"));
        encoder.vertex().buffers[0] = {vertices};
        const auto layout = tex::TextureLayout::create({.width = 16, .height = 4});
        const auto pixels = engine.allocate(layout.size_bytes());
        const std::array<uint8_t, 4> texel{128, 64, 192, 255};
        for (size_t i = 0; i < pixels.size(); i += sizeof(texel))
            std::memcpy(pixels.contents().data() + i, texel.data(), sizeof(texel));
        encoder.fragment().textures[0] = SampledTexture{{pixels}, layout, {}};
        encoder.fragment().samplers[0] = tex::SamplerSpec{};
        encoder.fragment().buffers[4] = {buffer(engine, std::array{1.f, 1.f, 1.f, .5f})};
        encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4,
                      .instance_count = 1});
        return engine.encode(encoder);
    }
};

} // namespace

void runtime_trace(std::span<const uint8_t> library)
{
    const auto dir = std::filesystem::temp_directory_path() / ("piano-runtime-trace-test-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    const auto trigger = dir / "trigger";
    const auto out = dir / "out.txt";
    std::filesystem::remove(out);

    TraceFixture f(library);
    auto clock = std::make_shared<FakeClock>();
    f.engine.trace().set_trigger_path(trigger);
    f.engine.trace().set_output_path(out);
    f.engine.trace().set_clock([clock] { return (*clock)(); });

    // (a) Absent trigger file: the submit path does the rate-limited stat and
    // nothing else - no capture, no file lines, no os_log.
    {
        std::filesystem::remove(trigger);
        f.submit(f.offset_pass());
        require(f.engine.trace().captures() == 0 && f.engine.trace().file_lines() == 0 &&
                f.engine.trace().os_log_lines() == 0 && !f.engine.trace().capturing(),
                "absent trigger does zero work beyond the stat");
    }

    // (b) frames=2: the detecting submit is not counted, the next two frames
    // carry a full pass dump with the caller's original load/store/mode/area
    // and the draw viewport union, then the capture closes on capture-end.
    {
        touch_trigger(trigger, "frames=2\n");
        f.submit(f.offset_pass()); // detects and arms; not itself traced
        require(f.engine.trace().captures() == 1 && f.engine.trace().capturing(),
                "trigger file arms a capture");
        f.submit(f.offset_pass()); // frame 1
        f.submit(f.offset_pass()); // frame 2, closes the capture
        f.submit(f.offset_pass()); // one more: no re-arm on unchanged mtime
        require(!f.engine.trace().capturing() && f.engine.trace().captures() == 1,
                "frames=2 traces exactly two frames");

        const auto lines = read_lines(out);
        require(lines.front().rfind("capture pid=", 0) == 0 &&
                lines.front().find("build=render:") != std::string::npos &&
                lines.front().find("frames=2") != std::string::npos,
                "capture header carries pid, build tag and the quota");
        require(count_starting(lines, "pass=1 size=64x32 mode=sysmem draws=1 samples=1 layers=1") == 1,
                "first frame pass line with sysmem mode");
        require(count_starting(lines, "pass=2 size=64x32 mode=sysmem draws=1 samples=1 layers=1") == 1,
                "second frame pass line");
        require(!any_starting(lines, "pass=3 "), "quota stops after two frames");
        const std::string backing = "backing=iosurface=" + std::to_string(f.output.id);
        require(count_starting(lines, "pass=1 att=0 format=") == 1 &&
                std::ranges::any_of(lines, [&](const auto& line) {
                    return line.find("load=clear store=store") != std::string::npos &&
                           line.find(backing) != std::string::npos;
                }),
                "attachment load/store and the IOSurface backing identity");
        require(count_starting(lines, "pass=1 render_area=2,2 16x16") == 1,
                "render_area reported verbatim");
        require(count_starting(lines, "pass=1 vp-union=10,8 32x16") == 1,
                "draw viewport union differs from the render_area");
        require(count_starting(lines, "pass=1 draw=0 vp=10.00,8.00 32.00x16.00 sc=10,8 32x16") == 1,
                "per-draw viewport and scissor origins listed");
        require(lines.back() == "capture-end captures=1", "capture closes with its count");
        require(f.engine.trace().file_lines() == lines.size(), "every line went to the file");
    }

    // (c) match=: only the draw whose fragment name contains the pattern gets
    // its upload dump; the other draw is silent.
    {
        const auto base = f.engine.trace().captures();
        touch_trigger(trigger, "frames=2\nmatch=textured_fs\n");
        f.submit(f.pair_pass()); // detects and arms
        f.submit(f.pair_pass()); // frame 1 dumps
        f.submit(f.pair_pass()); // frame 2 dumps, closes
        f.submit(f.pair_pass()); // no re-arm
        require(f.engine.trace().captures() == base + 1, "match capture is one capture");

        const auto lines = read_lines(out);
        require(count_starting(lines, "draw=1 vs=quad_vs fs=textured_fs") == 2,
                "the matching draw is announced once per traced frame");
        require(count_starting(lines, "upload draw=1 stage=vs data +0x0 ") == 2 &&
                count_starting(lines, "upload draw=1 stage=fs data +0x0 ") == 2,
                "both stages of the matching draw dump their uploaded uniform data");
        require(std::ranges::any_of(lines, [&](const auto& line) {
            return line.rfind("upload draw=1 stage=vs data", 0) == 0 &&
                   line.find(" 00") != std::string::npos;
        }), "the upload dump is hex byte pairs");
        require(count_starting(lines, "draw=1 blend att=0") == 2,
                "blend state dumped for the matching draw");
        require(!any_starting(lines, "draw=0") &&
                !std::ranges::any_of(lines, [&](const auto& line) {
                    return line.find("upload draw=0") != std::string::npos || line.starts_with("descriptor-");
                }),
                "the non-matching draw gets no dump");
    }

    // (d) Re-arm only on an mtime change; a trigger deleted mid-capture keeps
    // its quota.
    {
        const auto base = f.engine.trace().captures();
        require(!f.engine.trace().check(), "done capture does not re-arm on the same mtime");
        require(f.engine.trace().captures() == base, "no capture without an mtime change");
        const timeval times[2] = {{2000, 0}, {2000, 0}};
        require(utimes(trigger.c_str(), times) == 0, "bump trigger mtime");
        require(f.engine.trace().check(), "mtime change re-arms a capture");
        require(f.engine.trace().captures() == base + 1, "one touch is one capture");
        for (int i = 0; i < 3; ++i)
            f.engine.trace().frame(); // consume the default frames=3 quota
        require(!f.engine.trace().capturing() && !f.engine.trace().check(),
                "capture-end does not re-arm the same mtime");

        touch_trigger(trigger, "frames=1\n"); // fresh mtime re-arms again
        require(f.engine.trace().check() && f.engine.trace().captures() == base + 2,
                "fresh mtime re-arms");
        std::filesystem::remove(trigger); // deleted while the capture is active
        f.submit(f.offset_pass());         // frame consumes the quota anyway
        require(f.engine.trace().captures() == base + 2, "a deleted trigger never cancels a quota");
        const auto lines = read_lines(out);
        require(std::ranges::any_of(lines, [&](const auto& line) {
            return line.find("frames=1") != std::string::npos;
        }), "the re-armed capture is logged");
    }

    // (e) Pipeline metadata: a matched creation prints both stages' actual
    // specialized values and user-varying maps. A pipeline made before arming
    // prints the same metadata once at its first matched draw, with the real
    // vertex-buffer slots. An unmatched creation remains silent.
    {
        const float early_shift = .25f, early_exposure = 1.25f;
        FunctionConstant early_vc{0, 3, std::as_bytes(std::span(&early_shift, 1))};
        FunctionConstant early_fc{2, 3, std::as_bytes(std::span(&early_exposure, 1))};
        auto early_desc = pipeline(library, "special_vs", "special_fs", rop::PixelFormat::BGRA8Unorm);
        early_desc.vertex_constants = {&early_vc, 1};
        early_desc.fragment_constants = {&early_fc, 1};
        auto early = f.engine.create_render_pipeline(early_desc);

        touch_trigger(trigger, "frames=1\nmatch=special_fs\n");
        require(f.engine.trace().check(), "arm pipeline metadata capture");
        const float creation_shift = .75f, creation_exposure = 1.5f;
        FunctionConstant creation_vc{0, 3, std::as_bytes(std::span(&creation_shift, 1))};
        FunctionConstant creation_fc{2, 3, std::as_bytes(std::span(&creation_exposure, 1))};
        auto creation_desc = pipeline(library, "special_vs", "special_fs", rop::PixelFormat::BGRA8Unorm);
        creation_desc.vertex_constants = {&creation_vc, 1};
        creation_desc.fragment_constants = {&creation_fc, 1};
        auto creation = f.engine.create_render_pipeline(creation_desc);
        require(creation && count_starting(read_lines(out), "pipeline origin=creation") == 2,
                "matched creation logs one line per stage");

        const float unmatched_shift = 1.75f;
        FunctionConstant unmatched_vc{0, 3, std::as_bytes(std::span(&unmatched_shift, 1))};
        auto unmatched_desc = pipeline(library, "special_vs", "flat_fs", rop::PixelFormat::BGRA8Unorm);
        unmatched_desc.vertex_constants = {&unmatched_vc, 1};
        auto unmatched = f.engine.create_render_pipeline(unmatched_desc);
        require(unmatched && count_starting(read_lines(out), "pipeline origin=creation") == 2,
                "unmatched pipeline creation prints nothing");

        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
        pass.colors[0] = color(f.output.buffer, f.output.pitch);
        RenderEncoder encoder(pass);
        encoder.set_pipeline(early);
        encoder.vertex().buffers[0] = {f.vertices};
        encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4,
                      .instance_count = 1});
        f.submit(f.engine.encode(encoder));

        const auto lines = read_lines(out);
        require(std::ranges::count_if(lines, [](const auto& line) {
            return line.starts_with("pipeline origin=first-draw") &&
                   line.find("vs=special_vs fs=special_fs") != std::string::npos;
        }) == 2, "pre-armed pipeline logs once at its first matched draw");
        require(std::ranges::any_of(lines, [](const auto& line) {
            return line.starts_with("pipeline origin=creation") && line.find(" stage=vs ") != std::string::npos &&
                   line.find("fc=0:f0.75") != std::string::npos &&
                   line.find("varyings=out(user0@") != std::string::npos &&
                   line.find(":perspective)") != std::string::npos;
        }), "creation logs the VS float constant and perspective output map");
        require(std::ranges::any_of(lines, [](const auto& line) {
            return line.starts_with("pipeline origin=creation") && line.find(" stage=fs ") != std::string::npos &&
                   line.find("fc=2:f1.5") != std::string::npos &&
                   line.find("varyings=in(user0@") != std::string::npos;
        }), "creation logs the FS float constant and input map");
        require(std::ranges::any_of(lines, [](const auto& line) {
            return line.starts_with("pipeline origin=first-draw") && line.find(" stage=vs ") != std::string::npos &&
                   line.find("fc=0:f0.25") != std::string::npos && line.find("vertex-buffers=0") != std::string::npos;
        }), "first-draw fallback includes the early constant and bound vertex buffer");
        require(std::ranges::none_of(lines, [](const auto& line) {
            return line.starts_with("pipeline ") && line.find("vs=special_vs fs=flat_fs") != std::string::npos;
        }), "no metadata line for the unmatched shader pair");
    }

    // (f) Single-line whitespace-separated trigger tokens (as in the header
    // line) must parse frames=, match=, and descriptors=1 instead of letting
    // std::stoi silently consume frames= and drop the rest of the line.
    // Trailing junk on frames= must fall back to the default quota (3).
    {
        const auto start = read_lines(out).size();
        const auto base = f.engine.trace().captures();
        touch_trigger(trigger, "frames=2 match=textured_fs descriptors=1\n");
        const timeval t1[2] = {{3000, 0}, {3000, 0}};
        require(utimes(trigger.c_str(), t1) == 0, "set single-line trigger mtime");
        f.submit(f.pair_pass()); // detects and arms
        f.submit(f.pair_pass()); // frame 1
        f.submit(f.pair_pass()); // frame 2, closes
        require(!f.engine.trace().capturing() && f.engine.trace().captures() == base + 1,
                "single-line trigger bounds capture to 2 frames");

        const auto all = read_lines(out);
        const std::vector<std::string> added(all.begin() + std::ptrdiff_t(start), all.end());
        require(!added.empty() &&
                added.front().find("frames=2 match=textured_fs descriptors=1") != std::string::npos,
                "single-line trigger arms frames, match, and descriptors=1");
        require(count_starting(added, "draw=1 vs=quad_vs fs=textured_fs") == 2,
                "single-line trigger dumps matched draws");
        require(any_starting(added, "descriptor-encode pass=1 draw=1 stage=fs ") &&
                any_starting(added, "descriptor-submit pass=1 chunk=0 ") &&
                any_starting(added, "descriptor-read pass=1 chunk=0 draw=1 stage=fs heap slot=0"),
                "single-line trigger emits descriptor encode/submit/read rows");
        require(!any_starting(added, "draw=0"), "single-line trigger keeps unmatched draws silent");

        const auto start2 = all.size();
        touch_trigger(trigger, "  frames=2bogus\tmatch=textured_fs   descriptors=1  ");
        const timeval t2[2] = {{4000, 0}, {4000, 0}};
        require(utimes(trigger.c_str(), t2) == 0, "set malformed-frames trigger mtime");
        f.submit(f.pair_pass()); // detects and arms
        f.submit(f.pair_pass()); // frame 1
        f.submit(f.pair_pass()); // frame 2
        f.submit(f.pair_pass()); // frame 3, closes
        require(!f.engine.trace().capturing() && f.engine.trace().captures() == base + 2,
                "malformed frames= falls back to default 3-frame quota");

        const auto all2 = read_lines(out);
        const std::vector<std::string> added2(all2.begin() + std::ptrdiff_t(start2), all2.end());
        require(!added2.empty() &&
                added2.front().find("frames=3 match=textured_fs descriptors=1") != std::string::npos,
                "malformed frames= rejects trailing junk while keeping match and descriptors");
    }

    // (g) Unwritable output path: every line goes to os_log and the first
    // os_log line says so.
    {
        const auto file_before = f.engine.trace().file_lines();
        const auto log_before = f.engine.trace().os_log_lines();
        f.engine.trace().set_output_path("/dev/zero/x"); // ENOTDIR
        touch_trigger(trigger, "frames=1\n");
        f.submit(f.offset_pass()); // detects, arms, header through os_log
        require(f.engine.trace().output_open_failed(), "unwritable output takes the fallback");
        require(f.engine.trace().last_log_line().find("os-log-fallback") != std::string::npos &&
                f.engine.trace().last_log_line().find("open-failed=errno=") != std::string::npos,
                "the first fallback line announces the open failure");
        f.submit(f.offset_pass()); // frame 1: pass dump through os_log, capture ends
        require(f.engine.trace().file_lines() == file_before, "fallback writes no file lines");
        require(f.engine.trace().os_log_lines() == log_before + 7,
                "header plus one full pass dump plus capture-end through os_log");
        require(f.engine.trace().last_log_line() ==
                    "capture-end captures=" + std::to_string(f.engine.trace().captures()),
                "the fallback stream ends the capture like the file stream");
        f.engine.trace().set_output_path(out);
    }

    // (g) heap=1 trigger parse, check_heap() arming, frames bound, and byte cap.
    {
        const auto heap_out = dir / "heap-out.txt";
        std::filesystem::remove(heap_out);
        f.engine.trace().set_output_path(heap_out);

        // Default off & non-1 values: check_heap() does not arm, emit_heap() is inert.
        touch_trigger(trigger, "frames=1\nheap=0\n");
        const timeval t0[2] = {{3000, 0}, {3000, 0}};
        require(utimes(trigger.c_str(), t0) == 0, "set trigger mtime for heap=0 check");
        require(!f.engine.trace().check_heap() && !f.engine.trace().heap() && !RuntimeTrace::any_heap_capturing(),
                "heap=0 leaves heap trace unarmed and check_heap() does not steal submit arming");
        require(f.engine.trace().check() && !f.engine.trace().heap() && !RuntimeTrace::any_heap_capturing(),
                "submit check() still arms non-heap capture after check_heap() declined");
        RuntimeTrace::emit_heap("heap-place should-not-appear");
        require(f.engine.trace().heap_bytes() == 0, "unarmed heap emit writes zero bytes");
        f.engine.trace().frame(); // close capture

        // Explicit heap=1: check_heap() arms immediately before any submit; frames=2 bounds it.
        touch_trigger(trigger, "frames=2\nmatch=\nheap=1\n");
        const timeval t1[2] = {{3500, 0}, {3500, 0}};
        require(utimes(trigger.c_str(), t1) == 0, "set trigger mtime for heap=1 check");
        require(f.engine.trace().check_heap() && f.engine.trace().heap() && RuntimeTrace::any_heap_capturing(),
                "heap=1 arms immediately through check_heap()");
        RuntimeTrace::emit_heap("heap-new heap_id=1 size=28311552");
        const std::array<std::string, 2> block = {
            "heap-refusal-begin heap_id=1",
            "heap-refusal-end heap_id=1",
        };
        RuntimeTrace::emit_heap_lines(block);
        require(f.engine.trace().heap_bytes() > 0 && !f.engine.trace().heap_truncated(),
                "armed heap=1 records heap lines within the byte cap");
        f.engine.trace().frame(); // frame 1
        require(f.engine.trace().heap() && RuntimeTrace::any_heap_capturing(),
                "heap=1 remains active until frames quota drains");
        f.engine.trace().frame(); // frame 2 closes capture
        require(!f.engine.trace().capturing() && !f.engine.trace().heap() && !RuntimeTrace::any_heap_capturing(),
                "frames quota stops heap=1 capture cleanly");
        const auto bytes_after_close = f.engine.trace().heap_bytes();
        RuntimeTrace::emit_heap("heap-place after-frames-close");
        require(f.engine.trace().heap_bytes() == bytes_after_close,
                "post-close heap emit is ignored");

        // Byte cap: stops heap output once the limit is reached, emits one sentinel,
        // and drops any_heap_capturing() even while frames remain.
        f.engine.trace().set_heap_byte_limit(96);
        const timeval bump[2] = {{4000, 0}, {4000, 0}};
        require(utimes(trigger.c_str(), bump) == 0, "bump trigger mtime for byte-cap check");
        require(f.engine.trace().check_heap() && f.engine.trace().heap() && !f.engine.trace().heap_truncated(),
                "re-armed heap=1 resets truncation state");
        RuntimeTrace::emit_heap("heap-line-1 012345678901234567890123456789"); // 43 B
        RuntimeTrace::emit_heap("heap-line-2 012345678901234567890123456789"); // 43 B (total 86 B)
        RuntimeTrace::emit_heap("heap-line-3 012345678901234567890123456789"); // exceeds 96 B -> truncates
        RuntimeTrace::emit_heap("heap-line-4 012345678901234567890123456789"); // dropped
        require(f.engine.trace().heap_truncated() && !f.engine.trace().heap() && !RuntimeTrace::any_heap_capturing(),
                "byte cap truncates heap output and disarms fast-path flag");
        require(f.engine.trace().heap_bytes() <= 96, "recorded heap bytes stay within byte cap");
        f.engine.trace().frame();
        f.engine.trace().frame();

        const auto lines = read_lines(heap_out);
        require(std::ranges::any_of(lines, [](const auto& line) {
            return line.starts_with("capture pid=") && line.find(" heap=1") != std::string::npos;
        }), "capture header announces heap=1");
        require(count_starting(lines, "heap-new heap_id=1") == 1 &&
                count_starting(lines, "heap-refusal-begin heap_id=1") == 1 &&
                count_starting(lines, "heap-refusal-end heap_id=1") == 1,
                "armed heap lines and refusal block appear in trace output");
        require(std::ranges::none_of(lines, [](const auto& line) {
            return line.find("should-not-appear") != std::string::npos ||
                   line.find("after-frames-close") != std::string::npos ||
                   line.find("heap-line-3") != std::string::npos ||
                   line.find("heap-line-4") != std::string::npos;
        }), "unarmed, post-close, and over-cap heap lines are excluded");
        require(count_starting(lines, "heap-line-1") == 1 &&
                count_starting(lines, "heap-line-2") == 1 &&
                count_starting(lines, "heap-truncated bytes=") == 1,
                "byte cap emits lines up to limit plus exactly one heap-truncated sentinel");

        f.engine.trace().set_heap_byte_limit(4 * 1024 * 1024);
        f.engine.trace().set_output_path(out);
        f.engine.trace().set_clock(nullptr);
        std::filesystem::remove(heap_out);
    }

    std::filesystem::remove(trigger);
    std::filesystem::remove(out);
}

void descriptor_checker_mutation()
{
    auto transport = std::make_shared<test::GraphicsMock>();
    render_detail::Device device(transport, render_aperture);
    const auto layout = tex::TextureLayout::create({.width = 16, .height = 4});
    auto pixels = device.allocate(layout.size_bytes());
    auto heap = device.allocate(sizeof(tex::TextureDescriptor));
    const auto valid = tex::pack_texture(layout, {}, {pixels->address, pixels->length}).sampled;
    std::memcpy(heap->cpu, valid.data(), sizeof(valid));

    render_detail::Chunk chunk;
    chunk.accesses = {{heap, NativeAdrenoAccessFlagRead}, {pixels, NativeAdrenoAccessFlagRead}};
    render_detail::DescriptorTrace row{.draw = 0, .stage = "fs",
        .heap = {heap->address, heap->length}, .kinds = {1}, .emitted_heap = heap->address};
    chunk.descriptor_trace.push_back(row);
    render_detail::validate_descriptors(chunk);

    // The pad FAR 0x000101003f3f8000 is a float in the low dword and flag-like
    // bits above it. It must never survive as a sampled texture's base.
    auto fault = valid;
    fault[0] = (fault[0] & ~A8XX_TEX_MEMOBJ_0_BASE_LO__MASK) | 0x3f3f8000u;
    fault[1] = (fault[1] & ~A8XX_TEX_MEMOBJ_1_BASE_HI__MASK) | 0x00010100u;
    std::memcpy(heap->cpu, fault.data(), sizeof(fault));
    bool refused = false;
    try {
        render_detail::validate_descriptors(chunk);
    } catch (const std::runtime_error& error) {
        refused = std::string_view(error.what()).find("outside the live mappings") != std::string_view::npos;
    }
    require(refused, "checker rejects the pad's float-shaped texture base");

    std::memcpy(heap->cpu, valid.data(), sizeof(valid));
    render_detail::validate_descriptors(chunk);
    chunk.descriptor_trace.front().emitted_heap += 64;
    refused = false;
    try {
        render_detail::validate_descriptors(chunk);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    require(refused, "checker compares the emitted PM4 base with the uploaded heap");
}

void descriptor_trace(std::span<const uint8_t> library)
{
    const auto dir = std::filesystem::temp_directory_path() / ("piano-descriptor-trace-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    const auto trigger = dir / "trigger";
    const auto out = dir / "out.txt";
    std::filesystem::remove(out);

    TraceFixture fixture(library, false);
    auto clock = std::make_shared<FakeClock>();
    fixture.engine.trace().set_trigger_path(trigger);
    fixture.engine.trace().set_output_path(out);
    fixture.engine.trace().set_clock([clock] { return (*clock)(); });
    touch_trigger(trigger, "frames=1\nmatch=textured_fs\ndescriptors=1\n");
    fixture.submit(fixture.pair_pass());
    fixture.submit(fixture.pair_pass());
    const auto lines = read_lines(out);
    require(count_starting(lines, "descriptor-submit pass=1 chunk=0 ") == 1 &&
            any_starting(lines, "descriptor-map pass=1 chunk=0 "),
            "submit mappings include the last captured frame");
    require(any_starting(lines, "descriptor-pm4 pass=1 draw=1 "), "trace contains the emitted bindless base");
    const auto row = [&](std::string_view prefix) {
        auto it = std::ranges::find_if(lines, [&](const auto& line) { return line.starts_with(prefix); });
        require(it != lines.end() && it->size() == prefix.size() + 64 * 3, "complete 64-byte descriptor");
        return it->substr(prefix.size());
    };
    require(row("descriptor-encode pass=1 draw=1 stage=fs slot=0") ==
            row("descriptor-read pass=1 chunk=0 draw=1 stage=fs heap slot=0"),
            "submit reads the same descriptor bytes from the live mapping");
    require(std::ranges::none_of(lines, [](const auto& line) {
        return line.starts_with("descriptor-") && line.find(" draw=0 ") != std::string::npos;
    }), "descriptor trace follows the shader filter");

    descriptor_checker_mutation();

    // Mixed non-FBF + FBF + non-FBF pass (like WindowServer's fixed_frag_lph_cpf passes
    // once isFramebufferReadSupported=YES): only FBF draws emit SP_PS_TEXMEMOBJ_BASE, so
    // non-FBF draws in the same pass must not be checked against the pass-wide input heap.
    {
        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
        pass.colors[0] = color(fixture.output.buffer, fixture.output.pitch);
        auto mixed_pass = [&] {
            RenderEncoder encoder(pass);
            encoder.set_pipeline(fixture.program("quad_vs", "flat_fs"));
            encoder.vertex().buffers[0] = {fixture.vertices};
            encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});

            encoder.set_pipeline(fixture.program("quad_vs", "fbf_accum_fs"));
            encoder.vertex().buffers[0] = {fixture.vertices};
            encoder.vertex().buffers[1] = {buffer(fixture.engine, std::array{0.f, 0.f, 0.f, 0.f})};
            encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});

            encoder.set_pipeline(fixture.program("quad_vs", "flat_fs"));
            encoder.vertex().buffers[0] = {fixture.vertices};
            encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
            return fixture.engine.encode(encoder);
        };
        std::filesystem::remove(out);
        touch_trigger(trigger, "frames=1\nmatch=_fs\ndescriptors=1\n");
        // Advance mtime by 1 s so re-arm fires immediately.
        const timeval tv[2] = {{1700000100, 0}, {1700000100, 0}};
        utimes(trigger.c_str(), tv);
        fixture.submit(mixed_pass());
        fixture.submit(mixed_pass());
        const auto mixed_lines = read_lines(out);
        require(any_starting(mixed_lines, "fbf-desc draw=1 "), "mixed pass traces FBF descriptor on draw 1");
        require(any_starting(mixed_lines, "descriptor-read pass=1 chunk=0 draw=1 stage=fs input slot=0"),
                "mixed pass validates and reads input attachment on FBF draw 1");
        require(std::ranges::none_of(mixed_lines, [](const auto& line) {
            return line.starts_with("descriptor-read ") && line.find(" input ") != std::string::npos &&
                   (line.find(" draw=0 ") != std::string::npos || line.find(" draw=2 ") != std::string::npos);
        }), "non-FBF draws in a mixed pass carry no input-attachment trace");
    }

    std::filesystem::remove(trigger);
    std::filesystem::remove(out);
    std::filesystem::remove(dir);
}

void async_retire_verifier(std::span<const uint8_t> library)
{
    auto has_violation = [](const std::vector<test::RetireViolation>& list,
                            std::string_view kind, std::string_view reason) {
        return std::ranges::any_of(list, [&](const test::RetireViolation& v) {
            return (kind.empty() || v.kind == kind) && (reason.empty() || v.reason == reason);
        });
    };

    piano::a830::detail::MockLayout tex_layout;
    tex_layout.key = {0, 0, 0, piano::a830::detail::MockStage::fragment, 1, 1};
    tex_layout.sentinel = false;
    tex_layout.kinds = {1, 3}; // sampled texture + sampler

    piano::a830::detail::MockOptions opts;
    opts.poison_on_reuse = true;
    opts.layouts = {tex_layout};
    auto transport = std::make_shared<test::GraphicsMock>(true, std::move(opts));
    transport->set_deferred_retire(4);
    DirectRenderEngine engine(transport, render_aperture);
    const auto pipe = engine.create_render_pipeline(pipeline(library, "quad_vs", "textured_fs",
                                                             rop::PixelFormat::BGRA8Unorm));
    const auto target = engine.allocate(64 * 32 * 4);
    const auto verts = buffer(engine, quad);
    const auto tex_layout_spec = tex::TextureLayout::create({.width = 16, .height = 4});

    auto encode_textured = [&](const RenderBuffer& pixels, const RenderBuffer& tint) {
        RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem, .latency_sensitive = true};
        pass.colors[0] = color(target, 64 * 4);
        RenderEncoder encoder(pass);
        encoder.set_pipeline(pipe);
        encoder.vertex().buffers[0] = {verts};
        encoder.fragment().textures[0] = SampledTexture{{pixels}, tex_layout_spec, {}};
        encoder.fragment().samplers[0] = tex::SamplerSpec{};
        encoder.fragment().buffers[4] = {tint};
        encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        return engine.encode(encoder);
    };

    // 1. Clean 4-deep deferred pipeline: 4 submissions in flight simultaneously while CPU encodes.
    {
        std::deque<RenderCommands> held;
        std::vector<RenderBuffer> textures, tints;
        for (unsigned i = 0; i < 4; ++i) {
            auto pixels = engine.allocate(tex_layout_spec.size_bytes());
            std::memset(pixels.contents().data(), int(0x20 + i), pixels.size());
            auto tint = buffer(engine, std::array{1.f, float(i) * 0.25f, 0.5f, 1.f});
            auto cmds = encode_textured(pixels, tint);
            require(engine.submit(cmds) != 0, "deferred submit accepted");
            held.push_back(std::move(cmds));
            textures.push_back(std::move(pixels));
            tints.push_back(std::move(tint));
        }
        require(transport->in_flight_count() == 4 && transport->stats().retired == 0,
                "all four submissions remain in flight before deferred retirement");
        std::vector<test::RetireViolation> violations;
        require(transport->retire_all(&violations) == 4 && violations.empty(),
                "clean four-deep deferred pipeline retires with zero violations");
        held.clear();
    }

    // 2. Mutation: post-submit descriptor heap overwrite with pad FAR 0x000101003f3f8000.
    {
        auto pixels = engine.allocate(tex_layout_spec.size_bytes());
        std::memset(pixels.contents().data(), 0x33, pixels.size());
        auto tint = buffer(engine, std::array{1.f, 0.5f, 0.25f, 1.f});
        auto cmds = encode_textured(pixels, tint);
        const uint32_t fence = uint32_t(engine.submit(cmds));
        const auto heap_iova = transport->in_flight_range_iova(fence, "descriptor-heap");
        require(heap_iova.has_value(), "in-flight submission captured fragment descriptor heap");
        std::array<uint32_t, 2> bad_base{0x3f3f8000u, 0x00010100u};
        require(transport->write_live_iova_for_test(*heap_iova, std::as_bytes(std::span(bad_base))),
                "mutate live descriptor heap after submit");
        std::vector<test::RetireViolation> violations;
        require(transport->retire_fence(fence, &violations), "retire mutated descriptor submission");
        require(has_violation(violations, "descriptor-heap", "bytes-modified") &&
                has_violation(violations, "descriptor-slot", "descriptor-words-modified") &&
                has_violation(violations, "descriptor-slot", "invalid-at-retire"),
                "retire-time verifier catches post-submit descriptor overwrite");
    }

    // 3. Mutation: post-submit UBO overwrite.
    {
        auto pixels = engine.allocate(tex_layout_spec.size_bytes());
        auto tint = buffer(engine, std::array{1.f, 1.f, 1.f, 1.f});
        auto cmds = encode_textured(pixels, tint);
        const uint32_t fence = uint32_t(engine.submit(cmds));
        const auto ubo_iova = transport->in_flight_range_iova(fence, "ubo");
        require(ubo_iova.has_value(), "in-flight submission captured UBO upload");
        const uint32_t poison = 0xdeadbeefu;
        require(transport->write_live_iova_for_test(*ubo_iova, std::as_bytes(std::span(&poison, 1))),
                "mutate live UBO after submit");
        std::vector<test::RetireViolation> violations;
        require(transport->retire_fence(fence, &violations), "retire mutated UBO submission");
        require(has_violation(violations, "ubo", "bytes-modified"),
                "retire-time verifier catches post-submit UBO overwrite");
    }

    // 4. Mutation: post-submit read-only argument buffer (ubo-buffer) and sampled texture overwrite.
    {
        auto pixels = engine.allocate(tex_layout_spec.size_bytes());
        std::memset(pixels.contents().data(), 0x44, pixels.size());
        auto tint = buffer(engine, std::array{1.f, 0.25f, 0.5f, 1.f});
        auto cmds = encode_textured(pixels, tint);
        const uint32_t fence = uint32_t(engine.submit(cmds));
        const std::array<float, 4> next_tint{0.f, 0.f, 0.f, 0.f};
        std::memcpy(tint.contents().data(), next_tint.data(), sizeof(next_tint));
        pixels.contents()[0] = std::byte{0x99};
        std::vector<test::RetireViolation> violations;
        require(transport->retire_fence(fence, &violations), "retire mutated buffer/texture submission");
        require(has_violation(violations, "ubo-buffer", "bytes-modified") &&
                has_violation(violations, "descriptor-texture-data", "bytes-modified"),
                "retire-time verifier catches post-submit argument buffer and texture overwrites");
    }

    // 5. Mutation: premature BO free + IOVA reuse while submission is in flight (no UAF).
    {
        uint32_t fence = 0;
        {
            auto pixels = engine.allocate(tex_layout_spec.size_bytes());
            auto tint = buffer(engine, std::array{0.5f, 0.5f, 0.5f, 1.f});
            auto cmds = encode_textured(pixels, tint);
            fence = uint32_t(engine.submit(cmds));
        } // Drop commands, pixels and tint while mock submission is still in flight.
        auto reuse_pixels = engine.allocate(tex_layout_spec.size_bytes());
        auto reuse_tint = buffer(engine, std::array{0.1f, 0.2f, 0.3f, 1.f});
        auto reuse_cmds = encode_textured(reuse_pixels, reuse_tint);
        std::vector<test::RetireViolation> violations;
        require(transport->retire_fence(fence, &violations), "retire prematurely freed submission");
        require(has_violation(violations, "bo", "unmapped-or-freed") &&
                has_violation(violations, "bo", "iova-reused"),
                "retire-time verifier catches premature BO free and IOVA reuse without crashing");
    }

    // 6. Mutation: post-submit heap-range release and aliasing reuse.
    {
        auto heap_bo = engine.allocate(65536);
        auto lease = std::make_shared<int>(1);
        auto sub_a = heap_bo.suballocate(0, tex_layout_spec.size_bytes(), lease);
        std::memset(sub_a.contents().data(), 0x55, sub_a.size());
        const uint64_t res_a = transport->track_heap_reservation(sub_a.gpu_address(), sub_a.size(), "tex_a");
        auto tint = buffer(engine, std::array{1.f, 1.f, 1.f, 1.f});
        auto cmds = encode_textured(sub_a, tint);
        const uint32_t fence = uint32_t(engine.submit(cmds));
        transport->release_heap_reservation(res_a, "test:makeAliasable");
        const uint64_t res_b = transport->track_heap_reservation(sub_a.gpu_address(), sub_a.size(), "tex_b");
        std::vector<test::RetireViolation> violations;
        require(transport->retire_fence(fence, &violations), "retire aliased heap submission");
        require(has_violation(violations, "descriptor-texture-data", "heap-range-released") &&
                has_violation(violations, "descriptor-texture-data", "heap-range-reused"),
                "retire-time verifier catches heap-range release and aliasing reuse while in flight");
        transport->release_heap_reservation(res_b, "test:cleanup");
        transport->untrack_heap_reservations();
    }

    // 7. True concurrent held-fence test: Worker Thread A blocks inside
    // DirectRenderEngine::submit -> WaitFence (Device::pending live), while
    // Thread B encodes subsequent frames on the same engine.
    {
        transport->set_deferred_retire(0);
        transport->clear_violations();
        transport->set_hold_fences(true);
        auto pixels = engine.allocate(tex_layout_spec.size_bytes());
        std::memset(pixels.contents().data(), 0x66, pixels.size());
        auto tint = buffer(engine, std::array{1.f, 1.f, 1.f, 1.f});
        auto first = encode_textured(pixels, tint);
        uint64_t submitted_fence = 0;
        std::string worker_error;
        std::thread worker([&] {
            try {
                submitted_fence = engine.submit(first);
            } catch (const std::exception& e) {
                worker_error = e.what();
            }
        });
        require(transport->wait_for_held_fence(5000), "worker reached held WaitFence");
        // While Thread A is blocked in WaitFence, Thread B encodes three more frames.
        std::vector<RenderCommands> encoded;
        for (unsigned i = 0; i < 3; ++i) {
            auto next_pixels = engine.allocate(tex_layout_spec.size_bytes());
            std::memset(next_pixels.contents().data(), int(0x70 + i), next_pixels.size());
            auto next_tint = buffer(engine, std::array{0.5f, float(i), 0.25f, 1.f});
            encoded.push_back(encode_textured(next_pixels, next_tint));
        }
        transport->release_next_fence();
        worker.join();
        transport->set_hold_fences(false);
        require(worker_error.empty() && submitted_fence != 0, "held-fence worker retired cleanly");
        require(transport->violations().empty(),
                "concurrent encode during held DirectRenderEngine::submit has zero retire violations");
        for (const auto& cmd : encoded)
            require(engine.submit(cmd) != 0, "follow-up encoded passes submit cleanly");
        require(transport->violations().empty(), "follow-up passes retire with zero violations");
    }

    std::cout << "Async retire verifier: clean 4-deep pipeline, 5 post-submit mutation classes, "
                 "and concurrent held-fence encode all verified\n";
}

namespace {

struct DrawIbMetrics {
    size_t words = 0;
    size_t draws = 0;
    size_t wfi = 0;
    size_t wfi_after_draw = 0;
    size_t load_state6 = 0;
    size_t wfi_before_load_state6 = 0;
    size_t const_config_writes = 0;
    size_t vs_const_config_writes = 0;
    size_t ps_const_config_writes = 0;
    size_t wfi_before_const_config = 0;
    uint32_t vs_constlen_sum = 0;
    uint32_t ps_constlen_sum = 0;
    size_t gras_sc_cntl_writes = 0;
    size_t vs_early_on = 0, vs_early_off = 0;
    size_t ps_early_on = 0, ps_early_off = 0;
    size_t vs_merged_on = 0, vs_merged_off = 0;
    size_t ps_merged_on = 0, ps_merged_off = 0;
};

DrawIbMetrics inspect_draw_ib(std::span<const uint32_t> words)
{
    DrawIbMetrics m{};
    m.words = words.size();
    const uint32_t vs_cc = SP_VS_CONST_CONFIG(A8XX).reg;
    const uint32_t hs_cc = SP_HS_CONST_CONFIG(A8XX).reg;
    const uint32_t ds_cc = SP_DS_CONST_CONFIG(A8XX).reg;
    const uint32_t gs_cc = SP_GS_CONST_CONFIG(A8XX).reg;
    const uint32_t ps_cc = SP_PS_CONST_CONFIG(A8XX).reg;
    const uint32_t gras_sc = GRAS_SC_CNTL(A8XX).reg;
    auto is_const_cfg = [&](uint32_t r) {
        return r == vs_cc || r == hs_cc || r == ds_cc || r == gs_cc || r == ps_cc;
    };

    bool prev_was_wfi = false;
    bool prev_was_draw = false;
    auto rest = words;
    piano::a830::detail::Packet pkt{};
    while (!rest.empty()) {
        require(piano::a830::detail::read_packet(rest, pkt), "valid PM4 packet in draw IB");
        const bool is_wfi = !pkt.register_write && pkt.id == CP_WAIT_FOR_IDLE;
        const bool is_draw = !pkt.register_write &&
            (pkt.id == CP_DRAW_INDX_OFFSET || pkt.id == CP_DRAW_INDIRECT ||
             pkt.id == CP_DRAW_INDX_INDIRECT);
        const bool is_load6 = !pkt.register_write &&
            (pkt.id == CP_LOAD_STATE6_GEOM || pkt.id == CP_LOAD_STATE6_FRAG);

        if (is_wfi) {
            ++m.wfi;
            if (prev_was_draw)
                ++m.wfi_after_draw;
        }
        if (is_draw)
            ++m.draws;
        if (is_load6) {
            ++m.load_state6;
            if (prev_was_wfi)
                ++m.wfi_before_load_state6;
        }
        if (pkt.register_write) {
            bool block_has_cc = false;
            for (size_t i = 0; i < pkt.payload.size(); ++i) {
                const uint32_t reg = pkt.id + uint32_t(i);
                const uint32_t val = pkt.payload[i];
                if (is_const_cfg(reg)) {
                    ++m.const_config_writes;
                    block_has_cc = true;
                }
                if (reg == vs_cc) {
                    ++m.vs_const_config_writes;
                    m.vs_constlen_sum += (val & 0xffu) << 2;
                }
                if (reg == ps_cc) {
                    ++m.ps_const_config_writes;
                    m.ps_constlen_sum += (val & 0xffu) << 2;
                }
                if (reg == gras_sc)
                    ++m.gras_sc_cntl_writes;
                if (reg == REG_A6XX_SP_VS_CNTL_0) {
                    if (val & A6XX_SP_VS_CNTL_0_EARLYPREAMBLE) ++m.vs_early_on;
                    else ++m.vs_early_off;
                    if (val & A6XX_SP_VS_CNTL_0_MERGEDREGS) ++m.vs_merged_on;
                    else ++m.vs_merged_off;
                }
                if (reg == REG_A6XX_SP_PS_CNTL_0) {
                    if (val & A6XX_SP_PS_CNTL_0_EARLYPREAMBLE) ++m.ps_early_on;
                    else ++m.ps_early_off;
                    if (val & A6XX_SP_PS_CNTL_0_MERGEDREGS) ++m.ps_merged_on;
                    else ++m.ps_merged_off;
                }
            }
            if (block_has_cc && prev_was_wfi)
                ++m.wfi_before_const_config;
        }
        prev_was_wfi = is_wfi;
        prev_was_draw = is_draw;
    }
    return m;
}

std::vector<std::byte> reconstruct_hex_rows(const std::vector<std::string>& lines, std::string_view key_prefix)
{
    std::vector<std::byte> out;
    size_t expected_offset = 0;
    for (const auto& line : lines) {
        if (!line.starts_with(key_prefix))
            continue;
        const auto off_pos = line.find(" offset=");
        const auto hex_pos = line.find(" hex=");
        if (off_pos == std::string::npos || hex_pos == std::string::npos)
            continue;
        const size_t offset = std::stoull(line.substr(off_pos + 8, hex_pos - (off_pos + 8)));
        require(offset == expected_offset, "contiguous trace_bytes offsets");
        const std::string_view hex = std::string_view(line).substr(hex_pos + 5);
        require(hex.size() % 2 == 0, "even hex row length");
        auto nibble = [](char c) -> unsigned {
            if (c >= '0' && c <= '9') return unsigned(c - '0');
            if (c >= 'a' && c <= 'f') return unsigned(c - 'a' + 10);
            if (c >= 'A' && c <= 'F') return unsigned(c - 'A' + 10);
            throw std::runtime_error("invalid hex character in trace_bytes row");
        };
        for (size_t i = 0; i < hex.size(); i += 2)
            out.push_back(std::byte((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
        expected_offset = out.size();
    }
    return out;
}

} // namespace

void brsp_live_ablation(std::span<const uint8_t> library)
{
    const auto dir = std::filesystem::temp_directory_path() /
                     ("piano-brsp-live-ablation-" + std::to_string(getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto cache_dir = dir / "shader-cache";
    require(::mkdir(cache_dir.c_str(), 0700) == 0, "create private shader cache dir");
    struct EnvGuard {
        std::optional<std::string> prev;
        explicit EnvGuard(const char* val)
        {
            if (const char* cur = std::getenv("PIANO_DIRECT_RENDER_CACHE_DIR"))
                prev = cur;
            setenv("PIANO_DIRECT_RENDER_CACHE_DIR", val, 1);
        }
        ~EnvGuard()
        {
            if (prev) setenv("PIANO_DIRECT_RENDER_CACHE_DIR", prev->c_str(), 1);
            else unsetenv("PIANO_DIRECT_RENDER_CACHE_DIR");
        }
    } cache_env(cache_dir.c_str());
    const auto trigger = dir / "trigger";
    const auto out = dir / "out.txt";

    auto set_trigger = [&](std::string_view contents, long bump_sec) {
        touch_trigger(trigger, contents);
        const timeval tv[2] = {{bump_sec, 0}, {bump_sec, 0}};
        require(utimes(trigger.c_str(), tv) == 0, "set trigger mtime");
    };

    // 1. Pre-create all pipelines BEFORE any trigger exists (WindowServer boot state).
    TraceFixture f(library, false);
    auto clock = std::make_shared<FakeClock>();
    f.engine.trace().set_trigger_path(trigger);
    f.engine.trace().set_output_path(out);
    f.engine.trace().set_clock([clock] { return (*clock)(); });

    const auto pipe_tex = f.program("quad_vs", "textured_fs");
    const auto pipe_fbf = f.program("quad_vs", "fbf_textured_fs");
    const auto pipe_flat = f.program("quad_vs", "flat_fs");
    auto depth_desc = pipeline(library, "quad_vs", "flat_fs", rop::PixelFormat::BGRA8Unorm);
    depth_desc.formats.depth_format = uint32_t(rop::PixelFormat::Depth32Float);
    const auto pipe_depth = f.engine.create_render_pipeline(depth_desc);
    const auto vs_offset = buffer(f.engine, std::array{0.f, 0.f, 0.f, 0.f});
    const auto fs_tint = buffer(f.engine, std::array{1.f, 1.f, 1.f, 0.5f});
    const auto tex_layout = tex::TextureLayout::create({.width = 16, .height = 4});
    const auto tex_pixels = f.engine.allocate(tex_layout.size_bytes());
    std::memset(tex_pixels.contents().data(), 0x7f, tex_pixels.size());
    const auto depth_color_bo = f.engine.allocate(4096 * 768);
    const auto depth_layout = tex::TextureLayout::create(
        {.format = tex::Format::depth32_float, .mode = tex::LayoutMode::tiled, .width = 1024, .height = 768});
    const auto depth_bo = f.engine.allocate(depth_layout.size_bytes());

    auto encode_multi = [&]() {
        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
        pass.colors[0] = color(f.output.buffer, f.output.pitch);
        RenderEncoder enc(pass);
        const auto add_draw = [&](const RenderPipeline& p) {
            enc.set_pipeline(p);
            enc.vertex().buffers[0] = {f.vertices};
            enc.vertex().buffers[1] = {vs_offset};
            enc.fragment().textures[0] = SampledTexture{{tex_pixels}, tex_layout, {}};
            enc.fragment().samplers[0] = tex::SamplerSpec{};
            enc.fragment().buffers[4] = {fs_tint};
            enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        };
        add_draw(pipe_tex);
        add_draw(pipe_fbf);
        add_draw(pipe_tex);
        return f.engine.encode(enc);
    };

    auto encode_depth = [&]() {
        RenderPass pass{.width = 1024, .height = 768, .latency_sensitive = false};
        pass.colors[0] = color(depth_color_bo, 4096);
        pass.depth = Attachment{
            .format = rop::PixelFormat::Depth32Float,
            .load = tiler::LoadAction::Clear,
            .store = tiler::StoreAction::Store,
            .backing = {.storage = {depth_bo}, .row_pitch = depth_layout.mips()[0].row_pitch, .tiled = true},
        };
        RenderEncoder enc(pass);
        enc.set_pipeline(pipe_depth);
        enc.vertex().buffers[0] = {f.vertices};
        enc.vertex().buffers[1] = {vs_offset};
        enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        return f.engine.encode(enc);
    };

    // Baseline with no trigger file.
    std::filesystem::remove(trigger);
    const auto base_multi = encode_multi();
    f.submit(base_multi);
    const auto base_depth = encode_depth();
    f.submit(base_depth);
    require(f.engine.trace().ablate_mask() == PIANO_BRSP_ABLATE_NONE &&
            !f.engine.trace().split() && f.engine.trace().captures() == 0,
            "absent trigger leaves ablation, split, and captures inactive");
    const auto base_m = inspect_draw_ib(base_multi.streams().front().rendering);
    require(base_m.draws == 3, "multi-draw baseline has 3 draws");
    require(base_m.vs_early_on > 0 && base_m.ps_early_on > 0,
            "baseline VS and PS enable EARLYPREAMBLE");
    require(base_m.vs_merged_on > 0 && base_m.vs_merged_off == 0 &&
            base_m.ps_merged_on > 0 && base_m.ps_merged_off == 0,
            "baseline VS and PS enable MERGEDREGS");
    require(base_depth.streams().front().mode == Mode::Gmem &&
            !base_depth.streams().front().binning.empty(),
            "depth pass runs in GMEM with binning at baseline");

    long mtime = 1700001000;
    auto activate = [&](std::string_view spec, uint32_t expected_mask) {
        set_trigger(spec, ++mtime);
        f.submit(encode_multi()); // detecting submit arms the live switch
        require(f.engine.trace().ablate_mask() == expected_mask,
                std::string("live ablate mask armed for ") + std::string(spec));
    };

    // Letter A: early preamble disabled for all graphics variants, on-demand cache entry.
    {
        const auto comps_before = f.engine.cache_stats().compilations;
        activate("ablate=A\n", PIANO_BRSP_ABLATE_A);
        const auto cmd_a1 = encode_multi();
        const auto comps_after_first = f.engine.cache_stats().compilations;
        require(comps_after_first > comps_before, "ablate=A compiles separate shader variants on demand");
        const auto cmd_a2 = encode_multi();
        require(f.engine.cache_stats().compilations == comps_after_first,
                "ablate=A hits its cached variant on second encode");
        f.submit(cmd_a1);
        f.submit(cmd_a2);
        const auto m = inspect_draw_ib(cmd_a1.streams().front().rendering);
        require(m.vs_early_on == 0 && m.vs_early_off > 0 && m.ps_early_on == 0 && m.ps_early_off > 0,
                "ablate=A clears EARLYPREAMBLE on all VS and PS draws");
        require(m.vs_merged_on > 0 && m.vs_merged_off == 0 && m.ps_merged_on > 0 && m.ps_merged_off == 0,
                "ablate=A preserves MERGEDREGS");
        require(m.wfi == base_m.wfi, "ablate=A does not add extra WFIs");
        require(encode_depth().streams().front().mode == Mode::Gmem, "ablate=A preserves GMEM mode");
    }

    // Letter B: ir3 preamble opt & UBO promotion off, on-demand cache entry, no global debug leak.
    {
        const auto comps_before = f.engine.cache_stats().compilations;
        activate("ablate=B\n", PIANO_BRSP_ABLATE_B);
        const auto cmd_b1 = encode_multi();
        const auto comps_after_first = f.engine.cache_stats().compilations;
        require(comps_after_first > comps_before, "ablate=B compiles separate shader variants on demand");
        const auto cmd_b2 = encode_multi();
        require(f.engine.cache_stats().compilations == comps_after_first,
                "ablate=B hits its cached variant on second encode");
        f.submit(cmd_b1);
        const auto m = inspect_draw_ib(cmd_b1.streams().front().rendering);
        require(m.vs_constlen_sum < base_m.vs_constlen_sum || m.ps_constlen_sum < base_m.ps_constlen_sum,
                "ablate=B shrinks promoted constant footprint");
        require(m.vs_merged_on > 0 && m.vs_merged_off == 0 && m.ps_merged_on > 0 && m.ps_merged_off == 0,
                "ablate=B preserves MERGEDREGS");
        require(m.wfi == base_m.wfi, "ablate=B does not add extra WFIs");
    }

    // Letter C: register shadow/dedup off (no shader recompilation).
    {
        const auto comps_before = f.engine.cache_stats().compilations;
        activate("ablate=C\n", PIANO_BRSP_ABLATE_C);
        const auto cmd_c = encode_multi();
        f.submit(cmd_c);
        require(f.engine.cache_stats().compilations == comps_before,
                "ablate=C reuses baseline compiled shaders without recompiling");
        const auto m = inspect_draw_ib(cmd_c.streams().front().rendering);
        require(m.words > base_m.words, "ablate=C grows draw IB by re-emitting shadowed state");
        require(m.vs_const_config_writes == 3 && m.ps_const_config_writes == 3,
                "ablate=C emits SP_VS/PS_CONST_CONFIG on every draw");
        require(m.gras_sc_cntl_writes >= 3, "ablate=C emits GRAS_SC_CNTL on every draw");
        require(m.wfi == base_m.wfi, "ablate=C does not add extra WFIs");
        require(m.vs_early_on == 3 && m.vs_early_off == 0 &&
                m.ps_early_on >= base_m.ps_early_on &&
                (base_m.ps_early_off == 0 ? m.ps_early_off == 0 : m.ps_early_off >= base_m.ps_early_off),
                "ablate=C preserves EARLYPREAMBLE while re-emitting SP_*_CNTL_0 on every draw");
    }

    // Letter D: SP_*_CONST_CONFIG volatile + WFI before every CONST_CONFIG and LOAD_STATE6.
    {
        const auto comps_before = f.engine.cache_stats().compilations;
        activate("ablate=D\n", PIANO_BRSP_ABLATE_D);
        const auto cmd_d = encode_multi();
        f.submit(cmd_d);
        require(f.engine.cache_stats().compilations == comps_before,
                "ablate=D reuses baseline compiled shaders without recompiling");
        const auto m = inspect_draw_ib(cmd_d.streams().front().rendering);
        require(m.vs_const_config_writes == 3 && m.ps_const_config_writes == 3,
                "ablate=D re-emits VS/PS CONST_CONFIG on every draw");
        require(m.const_config_writes > 0 && m.wfi_before_const_config == m.const_config_writes,
                "ablate=D emits CP_WAIT_FOR_IDLE before every SP_*_CONST_CONFIG write");
        require(m.load_state6 > 0 && m.wfi_before_load_state6 == m.load_state6,
                "ablate=D emits CP_WAIT_FOR_IDLE before every CP_LOAD_STATE6 packet");
        require(m.wfi > base_m.wfi, "ablate=D increases WFI count");
    }

    // Letter E: CP_WAIT_FOR_IDLE after every draw in lower_draws.
    {
        const auto comps_before = f.engine.cache_stats().compilations;
        activate("ablate=E\n", PIANO_BRSP_ABLATE_E);
        const auto cmd_e = encode_multi();
        f.submit(cmd_e);
        require(f.engine.cache_stats().compilations == comps_before,
                "ablate=E reuses baseline compiled shaders without recompiling");
        const auto m = inspect_draw_ib(cmd_e.streams().front().rendering);
        require(m.wfi_after_draw == 3, "ablate=E emits CP_WAIT_FOR_IDLE immediately after every draw");
        require(m.wfi == base_m.wfi + 3 && m.words == base_m.words + 3,
                "ablate=E adds exact +N_draws WFIs and +N_draws dwords");
    }

    // Letter F: mergedregs off for graphics variants, on-demand cache entry.
    {
        const auto comps_before = f.engine.cache_stats().compilations;
        activate("ablate=F\n", PIANO_BRSP_ABLATE_F);
        const auto cmd_f1 = encode_multi();
        const auto comps_after_first = f.engine.cache_stats().compilations;
        require(comps_after_first > comps_before, "ablate=F compiles separate shader variants on demand");
        const auto cmd_f2 = encode_multi();
        require(f.engine.cache_stats().compilations == comps_after_first,
                "ablate=F hits its cached variant on second encode");
        f.submit(cmd_f1);
        const auto m = inspect_draw_ib(cmd_f1.streams().front().rendering);
        require(m.vs_merged_on == 0 && m.vs_merged_off > 0 && m.ps_merged_on == 0 && m.ps_merged_off > 0,
                "ablate=F clears MERGEDREGS on all VS and PS draws");
        require(m.wfi == base_m.wfi, "ablate=F does not add extra WFIs");
    }

    // Letter G: sysmem forced for non-mandatory GMEM passes; mandatory GMEM still allowed.
    {
        const auto comps_before = f.engine.cache_stats().compilations;
        activate("ablate=G\n", PIANO_BRSP_ABLATE_G);
        const auto cmd_g = encode_depth();
        f.submit(cmd_g);
        require(f.engine.cache_stats().compilations == comps_before,
                "ablate=G does not recompile shaders");
        require(cmd_g.streams().front().mode == Mode::Sysmem &&
                cmd_g.streams().front().binning.empty(),
                "ablate=G forces non-mandatory depth pass to SYSMEM");

        // Mandatory GMEM (memoryless color attachment) must still use GMEM and succeed.
        RenderPass memless{.width = 32, .height = 32};
        memless.colors[0] = Attachment{
            .format = rop::PixelFormat::BGRA8Unorm,
            .load = tiler::LoadAction::Clear,
            .store = tiler::StoreAction::DontCare,
        };
        RenderEncoder enc_ml(memless);
        enc_ml.set_pipeline(pipe_flat);
        enc_ml.vertex().buffers[0] = {f.vertices};
        enc_ml.vertex().buffers[1] = {vs_offset};
        enc_ml.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        const auto cmd_ml = f.engine.encode(enc_ml);
        require(cmd_ml.streams().front().mode == Mode::Gmem,
                "ablate=G preserves mandatory GMEM passes");
        f.submit(cmd_ml);
    }

    // Combined switches (AF + CDE).
    {
        activate("ablate=AF\n", PIANO_BRSP_ABLATE_A | PIANO_BRSP_ABLATE_F);
        const auto cmd_af = encode_multi();
        f.submit(cmd_af);
        const auto m = inspect_draw_ib(cmd_af.streams().front().rendering);
        require(m.vs_early_on == 0 && m.ps_early_on == 0 &&
                m.vs_merged_on == 0 && m.ps_merged_on == 0,
                "ablate=AF disables both EARLYPREAMBLE and MERGEDREGS");
    }

    // Removing the trigger restores normal behaviour at the VERY NEXT encode+submit
    // (even using the real monotonic clock — no FakeClock advance needed!).
    {
        f.engine.trace().set_clock(nullptr);
        std::filesystem::remove(trigger);
        const auto restored_multi = encode_multi();
        f.submit(restored_multi);
        const auto restored_depth = encode_depth();
        f.submit(restored_depth);
        require(f.engine.trace().ablate_mask() == PIANO_BRSP_ABLATE_NONE,
                "removing trigger immediately clears ablate mask on next encode/submit");
        const auto rm = inspect_draw_ib(restored_multi.streams().front().rendering);
        require(rm.words == base_m.words && rm.wfi == base_m.wfi &&
                rm.vs_early_on == base_m.vs_early_on && rm.ps_early_on == base_m.ps_early_on &&
                rm.vs_merged_on == base_m.vs_merged_on && rm.ps_merged_on == base_m.ps_merged_on &&
                rm.vs_constlen_sum == base_m.vs_constlen_sum && rm.ps_constlen_sum == base_m.ps_constlen_sum,
                "removing trigger restores baseline PM4 metrics exactly");
        require(restored_depth.streams().front().mode == Mode::Gmem &&
                !restored_depth.streams().front().binning.empty(),
                "removing trigger restores GMEM mode on depth pass");

        // Also confirm ir3_shader_debug was restored after ablate=B by compiling a fresh shader.
        const auto fresh_pipe = f.program("quad_vs", "ca_solid_fs");
        require(fresh_pipe.program(gfx::Program::Fragment).const_vec4s > 0,
                "fresh baseline compile after ablate=B still runs normal preamble promotion");
        f.engine.trace().set_clock([clock] { return (*clock)(); });
    }

    // 2. Runtime switching safety between submits with deferred retirement + poison_on_reuse.
    {
        piano::a830::detail::MockOptions opts;
        opts.poison_on_reuse = true;
        auto mock = std::make_shared<test::GraphicsMock>(true, std::move(opts));
        mock->set_deferred_retire(8);
        DirectRenderEngine eng(mock, render_aperture);
        const auto s_trig = dir / "switch-trigger";
        const auto s_out = dir / "switch-out.txt";
        eng.trace().set_trigger_path(s_trig);
        eng.trace().set_output_path(s_out);
        eng.trace().set_clock([clock] { return (*clock)(); });

        const auto p_tex = eng.create_render_pipeline(pipeline(library, "quad_vs", "textured_fs",
                                                               rop::PixelFormat::BGRA8Unorm));
        const auto p_fbf = eng.create_render_pipeline(pipeline(library, "quad_vs", "fbf_textured_fs",
                                                               rop::PixelFormat::BGRA8Unorm));
        const auto verts = buffer(eng, quad);
        const auto off = buffer(eng, std::array{0.f, 0.f, 0.f, 0.f});
        const auto tint = buffer(eng, std::array{1.f, 1.f, 1.f, 1.f});
        const auto target = eng.allocate(64 * 32 * 4);
        const auto pix = eng.allocate(tex_layout.size_bytes());
        std::memset(pix.contents().data(), 0x55, pix.size());

        auto enc_one = [&]() {
            RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
            pass.colors[0] = color(target, 64 * 4);
            RenderEncoder enc(pass);
            for (const auto& p : {p_tex, p_fbf}) {
                enc.set_pipeline(p);
                enc.vertex().buffers[0] = {verts};
                enc.vertex().buffers[1] = {off};
                enc.fragment().textures[0] = SampledTexture{{pix}, tex_layout, {}};
                enc.fragment().samplers[0] = tex::SamplerSpec{};
                enc.fragment().buffers[4] = {tint};
                enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
            }
            return eng.encode(enc);
        };

        std::deque<RenderCommands> inflight;
        const std::array<const char*, 7> seq = {
            nullptr, "ablate=A\n", "ablate=B\n", "ablate=F\n", "ablate=CDE\n", "ablate=AF\n", nullptr
        };
        long sw_mtime = 1700002000;
        for (const char* spec : seq) {
            if (spec) {
                touch_trigger(s_trig, spec);
                const timeval tv[2] = {{++sw_mtime, 0}, {sw_mtime, 0}};
                require(utimes(s_trig.c_str(), tv) == 0, "bump switch trigger");
            } else {
                std::filesystem::remove(s_trig);
            }
            auto cmds = enc_one();
            require(eng.submit(cmds) != 0, "deferred submit across runtime switch accepted");
            inflight.push_back(std::move(cmds));
        }
        require(mock->in_flight_count() == seq.size(), "all switched submits remain in flight");
        std::vector<test::RetireViolation> violations;
        require(mock->retire_all(&violations) == seq.size() && violations.empty(),
                "retiring all live-switched submits has zero stale-pipeline or freed-buffer violations");
        inflight.clear();
        std::filesystem::remove(s_trig);
        std::filesystem::remove(s_out);
    }

    // 3. Concurrent compile safety: ablate=B on Thread 1 must never contaminate baseline on Thread 2.
    {
        auto m1 = std::make_shared<test::GraphicsMock>();
        auto m2 = std::make_shared<test::GraphicsMock>();
        DirectRenderEngine e1(m1, render_aperture);
        DirectRenderEngine e2(m2, render_aperture);
        const auto c_trig = dir / "conc-trigger";
        const auto c_out = dir / "conc-out.txt";
        e1.trace().set_trigger_path(c_trig);
        e1.trace().set_output_path(c_out);
        e1.trace().set_clock([clock] { return (*clock)(); });
        touch_trigger(c_trig, "ablate=B\n");
        require(e1.trace().check() && e1.trace().ablate_mask() == PIANO_BRSP_ABLATE_B,
                "arm concurrent ablate=B engine");

        const auto base_ref = e2.create_render_pipeline(
            pipeline(library, "quad_vs", "ca_solid_fs", rop::PixelFormat::BGRA8Unorm));
        const uint32_t expected_fs_consts = base_ref.program(gfx::Program::Fragment).const_vec4s;
        require(expected_fs_consts > 0, "baseline ca_solid_fs has nonzero constlen");

        std::string t1_err, t2_err;
        std::thread t1([&] {
            try {
                for (int i = 0; i < 6; ++i) {
                    const float v = float(i + 1) * 0.1f;
                    FunctionConstant fc{0, 3, std::as_bytes(std::span(&v, 1))};
                    auto desc = pipeline(library, "special_vs", "ca_solid_fs", rop::PixelFormat::BGRA8Unorm);
                    desc.vertex_constants = {&fc, 1};
                    auto p = e1.create_render_pipeline(desc);
                    RenderPass pass{.width = 16, .height = 16, .latency_sensitive = true};
                    auto tgt = e1.allocate(16 * 16 * 4);
                    pass.colors[0] = color(tgt, 16 * 4);
                    RenderEncoder enc(pass);
                    enc.set_pipeline(p);
                    enc.vertex().buffers[0] = {buffer(e1, quad)};
                    enc.fragment().buffers[4] = {buffer(e1, std::array{1.f, 0.f, 0.f, 1.f})};
                    enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
                    (void)e1.encode(enc);
                }
            } catch (const std::exception& e) {
                t1_err = e.what();
            }
        });
        std::thread t2([&] {
            try {
                for (int i = 0; i < 6; ++i) {
                    const float v = float(i + 10) * 0.1f;
                    FunctionConstant fc{0, 3, std::as_bytes(std::span(&v, 1))};
                    auto desc = pipeline(library, "special_vs", "ca_solid_fs", rop::PixelFormat::BGRA8Unorm);
                    desc.vertex_constants = {&fc, 1};
                    auto p = e2.create_render_pipeline(desc);
                    require(p.program(gfx::Program::Fragment).const_vec4s == expected_fs_consts,
                            "concurrent baseline compile must not inherit ablate=B");
                }
            } catch (const std::exception& e) {
                t2_err = e.what();
            }
        });
        t1.join();
        t2.join();
        require(t1_err.empty() && t2_err.empty(),
                "concurrent ablate=B vs baseline compile succeeded: " + t1_err + " / " + t2_err);
        std::filesystem::remove(c_trig);
        std::filesystem::remove(c_out);
    }

    // 4. submits=1 + split=1 compact wall-clock lines.
    {
        const auto sub_out = dir / "submits-out.txt";
        std::filesystem::remove(sub_out);
        f.engine.trace().set_output_path(sub_out);
        // Deterministic wall-clock ticks: 1797528979.615100 s, +350 us per submit.
        auto wall_tick = std::make_shared<int64_t>(1797528979615100ll);
        f.engine.trace().set_wall_clock([wall_tick] {
            const int64_t v = *wall_tick;
            *wall_tick += 350;
            return v;
        });
        set_trigger("frames=2 submits=1 split=1 ablate=E\n", ++mtime);
        f.submit(encode_multi()); // detects and arms; not traced
        require(f.engine.trace().split() && f.engine.trace().submits() &&
                f.engine.trace().ablate_mask() == PIANO_BRSP_ABLATE_E,
                "submits=1 split=1 ablate=E armed together");
        f.submit(encode_multi()); // frame 1
        f.submit(encode_multi()); // frame 2, closes capture
        require(!f.engine.trace().submits() && f.engine.trace().split(),
                "split=1 stays active after frames quota drains until trigger removal");
        std::filesystem::remove(trigger);
        f.submit(encode_multi());
        require(!f.engine.trace().split() && f.engine.trace().ablate_mask() == PIANO_BRSP_ABLATE_NONE,
                "removing trigger clears both split=1 and ablate=");

        const auto lines = read_lines(sub_out);
        require(!lines.empty() &&
                lines.front().find("submits=1 wall_tz=") != std::string::npos &&
                lines.front().find(" split=1") != std::string::npos &&
                lines.front().find(" ablate=E") != std::string::npos,
                "submits=1 capture header announces submits, wall_tz, split, and ablate");
        require(count_starting(lines, "submit id=") == 2,
                "exactly one compact submit line per traced submit");
        require(!any_starting(lines, "pass="),
                "compact submits=1-only mode suppresses verbose pass= dump lines");
        require(std::ranges::any_of(lines, [](const std::string& l) {
            return l.starts_with("submit id=1 ") &&
                   l.find(" dur_us=350 ") != std::string::npos &&
                   l.find(" pass=1 chunk=0 mode=sysmem size=64x32 draws=3 ") != std::string::npos &&
                   l.find(" pipelines=quad_vs/textured_fs,quad_vs/fbf_textured_fs,quad_vs/textured_fs") != std::string::npos &&
                   l.find(" ablate=E") != std::string::npos;
        }), "submit line carries id, wall duration, pass/mode/size/draws, pipelines, and ablate");
        f.engine.trace().set_wall_clock(nullptr);
        f.engine.trace().set_output_path(out);
        std::filesystem::remove(sub_out);
    }

    // 5. programs=1 lossless binary + draw-IB round trip AND hard output byte caps.
    {
        const auto prog_out = dir / "programs-out.txt";
        std::filesystem::remove(prog_out);
        f.engine.trace().set_output_path(prog_out);
        set_trigger("frames=1 match=textured_fs programs=1\n", ++mtime);
        f.submit(encode_multi()); // arms
        const auto traced_cmd = encode_multi();
        f.submit(traced_cmd); // frame 1 dumps programs + draw-ib

        const auto lines = read_lines(prog_out);
        require(lines.front().find(" programs=1") != std::string::npos,
                "programs=1 announced in capture header");
        require(any_starting(lines, "draw-range pass=1 draw=0 begin_word=") &&
                any_starting(lines, "draw-range pass=1 draw=2 begin_word="),
                "programs=1 emits draw-range lines for matched draws");

        // Find the FS program key for draw 0 and reconstruct its lossless binary.
        std::string fs_key;
        for (const auto& l : lines) {
            if (l.starts_with("program pass=1 draw=0 stage=fs bin=") && l.find(" bytes=") != std::string::npos) {
                fs_key = l.substr(0, l.find(" bytes="));
                break;
            }
        }
        require(!fs_key.empty(), "program metadata line emitted for matched FS draw");
        const auto got_fs = reconstruct_hex_rows(lines, fs_key);
        const auto exp_fs = std::as_bytes(pipe_tex.program(gfx::Program::Fragment).binary);
        require(got_fs.size() == exp_fs.size() &&
                std::memcmp(got_fs.data(), exp_fs.data(), exp_fs.size()) == 0,
                "programs=1 reconstructs exact lossless FS shader binary");

        // Reconstruct draw-ib and verify byte-for-byte match against rendering PM4 stream.
        std::string ib_key;
        for (const auto& l : lines) {
            if (l.starts_with("draw-ib pass=1 iova=")) {
                ib_key = l.substr(0, l.find(" offset="));
                break;
            }
        }
        require(!ib_key.empty(), "draw-ib rows emitted for matched pass");
        const auto got_ib = reconstruct_hex_rows(lines, ib_key);
        const auto exp_ib = std::as_bytes(std::span(traced_cmd.streams().front().rendering));
        require(got_ib.size() == exp_ib.size() &&
                std::memcmp(got_ib.data(), exp_ib.data(), exp_ib.size()) == 0,
                "programs=1 reconstructs exact lossless draw-IB PM4 bytes");

        // Hard per-capture byte cap bounds programs=1 output strictly.
        const auto cap_out = dir / "cap-out.txt";
        std::filesystem::remove(cap_out);
        f.engine.trace().set_output_path(cap_out);
        f.engine.trace().set_output_byte_limit(2048);
        set_trigger("frames=3 match=textured_fs programs=1\n", ++mtime);
        f.submit(encode_multi()); // arms
        f.submit(encode_multi()); // frame 1 hits 2048 B cap
        f.submit(encode_multi()); // frame 2 suppressed
        f.submit(encode_multi()); // frame 3 closes
        require(f.engine.trace().output_truncated() && f.engine.trace().output_bytes() <= 2048,
                "per-capture hard cap truncates programs=1 output at <= limit");
        const auto cap_lines = read_lines(cap_out);
        require(count_starting(cap_lines, "trace-truncated bytes=") == 1,
                "per-capture cap emits exactly one trace-truncated sentinel");
        require(std::filesystem::file_size(cap_out) < 3072,
                "per-capture cap bounds file size on disk");

        // Hard cumulative file cap prevents unbounded growth across repeated captures.
        f.engine.trace().set_output_byte_limit(RuntimeTrace::kDefaultOutputByteLimit);
        f.engine.trace().set_max_file_bytes(std::filesystem::file_size(cap_out));
        const auto size_before = std::filesystem::file_size(cap_out);
        set_trigger("frames=2 match=textured_fs programs=1\n", ++mtime);
        f.submit(encode_multi()); // arms at exhausted file cap
        f.submit(encode_multi());
        f.submit(encode_multi());
        require(std::filesystem::file_size(cap_out) == size_before,
                "cumulative file cap prevents any further disk growth across captures");

        f.engine.trace().set_max_file_bytes(RuntimeTrace::kDefaultMaxFileBytes);
        f.engine.trace().set_output_path(out);
        std::filesystem::remove(prog_out);
        std::filesystem::remove(cap_out);
    }

    // 7. Warm on-disk shader cache hit still retains SPIR-V and supports live ablation.
    {
        std::filesystem::remove(trigger);
        TraceFixture warm(library, false);
        warm.engine.trace().set_trigger_path(trigger);
        warm.engine.trace().set_output_path(out);
        warm.engine.trace().set_clock([clock] { return (*clock)(); });
        const auto warm_pipe = warm.program("quad_vs", "textured_fs");
        const auto st = warm.engine.cache_stats();
        require(st.hits >= 1 && st.compilations == 0 && st.translations == 0,
                "warm restart loads baseline pipeline from disk cache without compiling");
        const auto warm_vs = buffer(warm.engine, std::array{0.f, 0.f, 0.f, 0.f});
        const auto warm_fs = buffer(warm.engine, std::array{1.f, 1.f, 1.f, 0.5f});
        const auto warm_tex = warm.engine.allocate(tex_layout.size_bytes());
        auto encode_warm = [&]() {
            RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
            pass.colors[0] = color(warm.output.buffer, warm.output.pitch);
            RenderEncoder enc(pass);
            enc.set_pipeline(warm_pipe);
            enc.vertex().buffers[0] = {warm.vertices};
            enc.vertex().buffers[1] = {warm_vs};
            enc.fragment().textures[0] = SampledTexture{{warm_tex}, tex_layout, {}};
            enc.fragment().samplers[0] = tex::SamplerSpec{};
            enc.fragment().buffers[4] = {warm_fs};
            enc.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
            return warm.engine.encode(enc);
        };
        set_trigger("ablate=A\n", ++mtime);
        warm.submit(encode_warm()); // detects trigger
        const auto cmd_a = encode_warm();
        warm.submit(cmd_a);
        const auto ma = inspect_draw_ib(cmd_a.streams().front().rendering);
        require(ma.vs_early_on == 0 && ma.vs_early_off == 1 &&
                ma.ps_early_on == 0 && ma.ps_early_off == 1,
                "warm disk-cached pipeline specializes ablate=A on demand");
        std::filesystem::remove(trigger);
    }

    std::filesystem::remove_all(dir);
    std::cout << "BR_SP live ablation: A-G verified, runtime switching safe, submits=1/split=1, "
                 "programs=1 lossless round-trip, and hard output caps all verified\n";
}
