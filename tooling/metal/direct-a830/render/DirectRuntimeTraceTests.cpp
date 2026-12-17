/* SPDX-License-Identifier: MIT */
// Host tests for the runtime trace trigger: absent file is silent; frames=N
// bounds the capture to N submits; match= dumps only the named draw; re-arm
// happens only on an mtime change; an unwritable output takes the os_log
// fallback. The trigger and output paths and the clock are injected through
// the engine's RuntimeTrace.
#include "DirectRenderEngine.hpp"
#include "DirectRenderTransport.hpp"
#include "DirectRenderMock.hpp"
#include "../tex/DirectTextureIO.hpp"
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
