/* SPDX-License-Identifier: MIT */
#include "DirectRenderC.h"
#include "../rop/DirectClear.hpp"
#include "DirectRenderEngine.hpp"
#include "DirectRenderMock.hpp"
#include "DirectScanoutPresenter.hpp"
#include "../pm4.hpp"
#include "../gfx/DirectGraphicsXR.h"

#include "AdrenoPM4.h"
#include "fd6_hw.h"
#include "adreno_pm4.xml.h"

#include <IOSurface/IOSurface.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <system_error>

void xr_reference(const char* path);
extern "C" bool piano_test_xr_fold(gfx_xr_class, float*, unsigned);

using namespace piano::a830;
using namespace piano::a830::render;

namespace {

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

std::vector<uint8_t> read_file(const char* path)
{
    std::ifstream file(path, std::ios::binary);
    require(bool(file), "open shader fixture");
    return {std::istreambuf_iterator<char>(file), {}};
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

Attachment color(RenderBuffer bo, uint32_t pitch, rop::PixelFormat format = rop::PixelFormat::BGRA8Unorm)
{
    return {.format = format, .load = tiler::LoadAction::Clear, .store = tiler::StoreAction::Store,
            .backing = {.storage = {bo}, .row_pitch = pitch},
            .clear = {format == rop::PixelFormat::RGBA16Float ? 0u : 0xff000000u,
                      format == rop::PixelFormat::RGBA16Float ? 0x3c000000u : 0u}};
}

struct Imported {
    RenderBuffer buffer;
    uint32_t pitch;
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
    auto bytes = std::span(static_cast<std::byte*>(IOSurfaceGetBaseAddress(surface)), IOSurfaceGetAllocSize(surface));
    return {engine.import(bytes, std::move(owner), false, IOSurfaceGetID(surface)),
            uint32_t(IOSurfaceGetBytesPerRow(surface))};
}

std::vector<piano::a830::detail::Packet> packets(std::span<const uint32_t> words)
{
    std::vector<AdrenoPM4Packet> decoded(words.size());
    size_t count = 0;
    require(AdrenoPM4Plan(words.data(), words.size(), decoded.data(), decoded.size(), &count) ==
            AdrenoPM4Success, "verify PM4 headers and lengths");
    std::vector<piano::a830::detail::Packet> result;
    while (!words.empty()) {
        piano::a830::detail::Packet packet{};
        require(piano::a830::detail::read_packet(words, packet), "independent packet decode");
        result.push_back(packet);
    }
    require(result.size() == count, "independent packet count agrees");
    return result;
}

using Registers = std::map<uint32_t, uint32_t>;

void record(Registers& regs, const piano::a830::detail::Packet& packet)
{
    if (packet.register_write)
        for (size_t i = 0; i < packet.payload.size(); ++i)
            regs[packet.id + uint32_t(i)] = packet.payload[i];
}

bool draw_packet(const piano::a830::detail::Packet& packet)
{
    return !packet.register_write && (packet.id == CP_DRAW_INDX_OFFSET ||
        packet.id == CP_DRAW_INDIRECT || packet.id == CP_DRAW_INDX_INDIRECT);
}

bool has_op(std::span<const uint32_t> words, uint32_t opcode)
{
    return std::ranges::any_of(packets(words), [&](const auto& packet) {
        return !packet.register_write && packet.id == opcode;
    });
}

bool has_event(std::span<const uint32_t> words, uint32_t event)
{
    return std::ranges::any_of(packets(words), [&](const auto& packet) {
        return !packet.register_write && packet.id == CP_EVENT_WRITE7 &&
               !packet.payload.empty() && (packet.payload[0] & 0xff) == event;
    });
}

std::vector<Registers> draw_registers(const CommandInfo& command)
{
    Registers regs;
    for (const auto& packet : packets(command.primary)) {
        if (!packet.register_write && packet.id == CP_INDIRECT_BUFFER)
            break;
        record(regs, packet);
    }
    std::vector<Registers> result;
    std::vector<uint32_t> written;
    for (const auto& packet : packets(command.rendering)) {
        record(regs, packet);
        if (packet.register_write)
            for (unsigned i = 0; i < packet.payload.size(); ++i) {
                require(std::ranges::find(written, packet.id + i) == written.end(),
                        "one writer per draw register");
                written.push_back(packet.id + i);
            }
        if (draw_packet(packet)) {
            result.push_back(regs);
            written.clear();
        }
    }
    return result;
}

rop::RopRegisters raster(const Registers& regs)
{
    auto base = rop::emit_rop_state(rop::RopState{});
    for (const auto& packet : packets(base))
        for (size_t i = 0; i < packet.payload.size(); ++i)
            const_cast<uint32_t&>(packet.payload[i]) = regs.at(packet.id + uint32_t(i));
    rop::RopRegisters result;
    std::string error;
    require(rop::decode_rop_stream(base, result, &error), error);
    return result;
}

vfd::VfdRegisters fetch(const Registers& regs)
{
    vfd::VfdRegisters result;
    for (unsigned i = 0; i < 7; ++i)
        result.cntl[i] = regs.at(vfd::kRegVfdCntl + i);
    result.pc_vs_input_cntl = regs.at(vfd::kRegPcVsInputCntl);
    result.mode_cntl = regs.at(vfd::kRegVfdModeCntl);
    result.index_offset = regs.at(vfd::kRegVfdIndexOffset);
    result.instance_start_offset = regs.at(vfd::kRegVfdIndexOffset + 1);
    result.pc_cntl = regs.at(vfd::kRegPcCntl);
    result.vpc_pc_cntl = regs.at(vfd::kRegVpcPcCntl);
    result.restart_index = regs.at(vfd::kRegPcRestartIndex);
    for (uint32_t i = 0; i < (result.cntl[0] & 0x3f); ++i) {
        result.decode[i] = {regs.at(vfd::kRegVfdDecode + i * 2), regs.at(vfd::kRegVfdDecode + i * 2 + 1),
                            regs.at(vfd::kRegVfdDestCntl + i)};
        if (!(result.decode[i].dest & 0xf))
            continue;
        const auto slot = result.decode[i].instr & 31;
        const auto reg = vfd::kRegVfdVertexBuffer + slot * 4;
        result.binding[slot] = {uint64_t(regs.at(reg + 1)) << 32 | regs.at(reg),
                                regs.at(reg + 2), regs.at(reg + 3)};
    }
    return result;
}

void check_vertex(const Registers& regs, const RenderBuffer& buffer, const RenderPipeline& pipeline,
                  uint32_t index = 1)
{
    const auto view = buffer.contents();
    vfd::VertexMemory memory{{{buffer.gpu_address(), {
        reinterpret_cast<const uint8_t*>(view.data()), view.size()}}}};
    vfd::FetchRecord fetched;
    std::string error;
    require(vfd::simulate_vertex_fetch(fetch(regs), memory, index, 0, &fetched, &error), error);
    for (const auto& input : pipeline.program(gfx::Program::RenderingVertex).attributes) {
        if (input.index == 0)
            require(fetched.regs[input.regid] == std::bit_cast<uint32_t>(quad[index].position[0]),
                    "ir3 position input receives the vertex fetch");
        if (input.index == 3)
            require(fetched.regs[input.regid] == std::bit_cast<uint32_t>(quad[index].uv[0]),
                    "sparse Metal UV attribute receives the vertex fetch");
    }
}

bool close(float x, float y, float tolerance = .005f) { return std::abs(x - y) < tolerance; }

constexpr IovaWindow render_aperture{0x100000000, 0x40000000};
constexpr IovaWindow compute_aperture{0x1c0000000, 0x40000000};

SharedTransport shared(std::shared_ptr<test::GraphicsMock> io)
{
    return {.context = io.get(),
        .call = [](void* context, unsigned method, const void* in, size_t size, void* out, size_t* used) {
            return static_cast<test::GraphicsMock*>(context)->call(method, in, size, out, used);
        },
        .map_cpu = [](void* context, unsigned token, bool coherent, uintptr_t* address, size_t* bytes) {
            return static_cast<test::GraphicsMock*>(context)->map_cpu(token, coherent, *address, *bytes);
        },
        .unmap_cpu = [](void* context, unsigned token, uintptr_t address) {
            return static_cast<test::GraphicsMock*>(context)->unmap_cpu(token, address);
        },
        .lifetime = std::move(io)};
}

struct Fixture {
    explicit Fixture(piano::a830::detail::MockOptions options = {})
        : transport(std::make_shared<test::GraphicsMock>(true, options)), engine(transport, render_aperture) {}
    std::shared_ptr<test::GraphicsMock> transport;
    DirectRenderEngine engine;
    RenderBuffer vertices = buffer(engine, quad);
    RenderBuffer index = buffer(engine, indices);

    void bind(RenderEncoder& encoder, const RenderPipeline& program)
    {
        encoder.set_pipeline(program);
        encoder.vertex().buffers[0] = {vertices};
    }

    void submit(const RenderCommands& commands, const PresentRequest* display = nullptr)
    {
        const auto old = transport->stats();
        const auto fence = engine.submit(commands, display);
        const auto now = transport->stats();
        require(fence != 0 && now.submitted - old.submitted == commands.streams().size() &&
                now.retired == now.submitted, "ABI v3 manifest submitted and retired");
        require(now.max_manifest <= NativeAdrenoAbiMaxManifestAccesses, "ABI manifest entry limit");
        require(now.max_buffers <= NativeAdrenoAbiMaxBuffers, "ABI 128 IB/BO limit");
    }
};

void textured(std::span<const uint8_t> library, bool coherent)
{
    Fixture f({.cached_coherent = coherent});
    const auto output = iosurface(f.engine, 64, 32, present::kFourccBgra8, 4);
    RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
    pass.colors[0] = color(output.buffer, output.pitch);
    pass.colors[0]->clear[0] = 0xffff0000;
    RenderEncoder encoder(pass);
    auto descriptor = pipeline(library, "quad_vs", "textured_fs", rop::PixelFormat::BGRA8Unorm);
    descriptor.blend.attachments[0].blending_enabled = true;
    const auto program = f.engine.create_render_pipeline(descriptor);
    f.bind(encoder, program);
    encoder.vertex().buffers[1] = {buffer(f.engine, std::array{0.f, 0.f, 0.f, 0.f})};
    encoder.fragment().buffers[4] = {buffer(f.engine, std::array{1.f, 1.f, 1.f, .5f})};
    const auto texture = tex::TextureLayout::create({.width = 16, .height = 4});
    const auto pixels = f.engine.allocate(texture.size_bytes());
    const std::array<uint8_t, 4> texel{128, 64, 192, 255};
    for (size_t i = 0; i < pixels.size(); i += sizeof(texel))
        std::memcpy(pixels.contents().data() + i, texel.data(), sizeof(texel));
    encoder.fragment().textures[0] = SampledTexture{{pixels}, texture, {}};
    encoder.fragment().samplers[0] = tex::SamplerSpec{};
    encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
    const auto commands = f.engine.encode(encoder);
    const auto& frame = commands.streams().front();
    require(frame.mode == Mode::Sysmem && frame.binning.empty(), "WindowServer chooses SYSMEM");
    require(has_op(frame.rendering, CP_LOAD_STATE6_GEOM) &&
            has_op(frame.rendering, CP_LOAD_STATE6_FRAG), "both stage UBO loads");
    const auto regs = draw_registers(frame).front();
    check_vertex(regs, f.vertices, program);
    const auto state = raster(regs);
    const auto sample = rop::simulate_rop_pixel(state, {rop::PixelFormat::BGRA8Unorm}, 0,
        {.source = {texel[0] / 255.f, texel[1] / 255.f, texel[2] / 255.f, texel[3] / 510.f}},
        {.color = {0, 0, 1, 1}});
    require(sample.color_written && close(sample.pixel.color[0], .25f) &&
            close(sample.pixel.color[2], .875f), "source-alpha BGRA blend reference");

    bool swapped = false;
    const PresentRequest present{.source = {output.buffer},
        .surface = {present::kFourccBgra8, 64, 32, 0, output.pitch, output.buffer.size(), 1},
        .scanout = {64, 32, 256, 8192}, .gate = {true, false, true, true, false},
        .swap = [&](const auto& plan, uint64_t fence, const auto& source) {
            require(fence && plan.action == present::Action::kDirectDpuFlip &&
                    source.buffer.gpu_address() == output.buffer.gpu_address() &&
                    f.transport->stats().retired == 1, "flip the same IOSurface after retirement");
            swapped = true;
        }};
    f.submit(commands, &present);
    require(swapped && f.transport->stats().imported_writes == 1, "render-target import in manifest");
}

void volume_draw(std::span<const uint8_t> library)
{
    Fixture f;
    RenderPass pass{.width = 64, .height = 32};
    pass.colors[0] = color(f.engine.allocate(8192), 256);
    RenderEncoder encoder(pass);
    auto desc = pipeline(library, "mesh_vs", "volume_fs", rop::PixelFormat::BGRA8Unorm);
    f.bind(encoder, f.engine.create_render_pipeline(desc));
    using T = tex::TextureType;
    using F = tex::Format;
    const std::array views{
        tex::TextureSpec{.format = F::rgba16_float, .type = T::d3, .width = 16, .height = 16, .depth = 8, .mip_levels = 5},
        tex::TextureSpec{.format = F::astc_4x4_srgb, .type = T::cube, .width = 32, .height = 32, .layers = 6, .mip_levels = 6},
        tex::TextureSpec{.format = F::bc1_rgba, .type = T::cube_array, .width = 16, .height = 16, .layers = 12, .mip_levels = 5},
        tex::TextureSpec{.format = F::r16_unorm, .type = T::d1_array, .width = 16, .layers = 2, .mip_levels = 5},
        tex::TextureSpec{.format = F::r16_float, .type = T::buffer, .width = 64, .linear_import = tex::LinearImport{0, 64}}};
    for (unsigned i = 0; i < views.size(); ++i) {
        const auto layout = tex::TextureLayout::create(views[i]);
        encoder.fragment().textures[i] = SampledTexture{{f.engine.allocate(layout.size_bytes())}, layout, {}};
    }
    encoder.fragment().buffers[4] = {buffer(f.engine, std::array{1.f, .5f, .25f, 1.f})};
    encoder.fragment().samplers[0] = tex::SamplerSpec{.mip_filter = tex::MipFilter::linear};
    encoder.draw({.vertex_count = 3, .instance_count = 1});
    const auto commands = f.engine.encode(encoder);
    require(has_op(commands.streams().front().rendering, CP_LOAD_STATE6_FRAG), "volume draw resource state");
    f.submit(commands);
}

void format_targets(std::span<const uint8_t> library)
{
    Fixture f;
    using F = tex::Format;
    using P = rop::PixelFormat;
    const auto target = f.engine.allocate(64 * 32 * 16);
    for (const auto& info : tex::format_table) {
        if (!info.color()) continue;
        try {
            auto fmt = rop::from_metal(uint32_t(info.format));
            const auto fragment = info.numeric == tex::Numeric::Sint ? "sint_fs" :
                                  info.numeric == tex::Numeric::Uint ? "uint_fs" : "flat_fs";
            auto descriptor = pipeline(library, "mesh_vs", fragment, fmt);
            descriptor.formats.color_formats[0] = uint32_t(info.format);
            descriptor.blend.attachments[0].blending_enabled = info.blend();
            auto program = f.engine.create_render_pipeline(descriptor);
            for (Mode mode : {Mode::Sysmem, Mode::Gmem}) {
                RenderPass pass{.width = 64, .height = 32, .mode = mode};
                auto& att = pass.colors[0].emplace(color(target, 64 * info.bytes, fmt));
                att.clear = rop::pack_clear(info.format, {.25, .5, .75, 1});
                RenderEncoder encoder(pass);
                f.bind(encoder, program);
                encoder.draw({.vertex_count = 3, .instance_count = 1});
                const auto commands = f.engine.encode(encoder);
                require(commands.streams().front().mode == mode, "requested target memory mode");
                f.submit(commands);
            }
        } catch (const std::exception& e) {
            throw std::runtime_error("Metal color format " + std::to_string(uint32_t(info.format)) + ": " + e.what());
        }
    }
    for (const auto fmt : {F::depth16_unorm, F::depth24_stencil8, F::depth32_float,
                           F::depth32_stencil8, F::stencil8}) {
        const auto layout = tex::TextureLayout::create({.format = fmt, .mode = tex::LayoutMode::tiled,
                                                        .width = 64, .height = 32});
        const auto bo = f.engine.allocate(layout.size_bytes());
        auto attachment = [&](const tex::TextureLayout& l) {
            const auto& mip = l.mips()[0];
            return Attachment{.format = rop::from_metal(uint32_t(l.spec().format)),
                .load = tiler::LoadAction::Clear, .store = tiler::StoreAction::Store,
                .backing = {.storage = {bo, mip.offset}, .row_pitch = mip.row_pitch, .tiled = true}};
        };
        for (Mode mode : {Mode::Sysmem, Mode::Gmem}) {
            RenderPass pass{.width = 64, .height = 32, .mode = mode};
            pass.colors[0] = color(target, 256);
            auto descriptor = pipeline(library, "mesh_vs", "flat_fs", P::BGRA8Unorm);
            if (fmt != F::stencil8) {
                pass.depth = attachment(layout);
                pass.depth->clear[0] = rop::depth_clear(fmt, .5, 77);
                if (fmt == F::depth24_stencil8) pass.depth->clear_mask = 1;
                descriptor.formats.depth_format = uint32_t(fmt);
            }
            if (fmt == F::stencil8 || fmt == F::depth32_stencil8) {
                pass.stencil = attachment(fmt == F::stencil8 ? layout : layout.stencil_plane());
                pass.stencil->clear[0] = 77;
            }
            RenderEncoder encoder(pass);
            f.bind(encoder, f.engine.create_render_pipeline(descriptor));
            encoder.draw({.vertex_count = 3, .instance_count = 1});
            f.submit(f.engine.encode(encoder));
        }
    }
}

void xr_srgb(std::span<const uint8_t> library)
{
    const auto desc = pipeline(library, "xr_vs", "xr_fs", rop::PixelFormat::BGRA8Unorm);
    auto base = gfx::DirectGraphicsPipeline::compile(desc.vertex, desc.fragment, desc.formats);
    for (const auto type : {GFX_XR_BGR_SRGB, GFX_XR_BGRA_SRGB}) {
        const uint64_t bits = (type & 3) << 6;
        auto linear = base.specialize_textures({0, bits});
        auto srgb = base.specialize_textures({0, bits | (UINT64_C(1) << 35)});
        require(!std::ranges::equal(linear.program(gfx::Program::Fragment).binary,
                                    srgb.program(gfx::Program::Fragment).binary), "ir3 XR sRGB variant");
        const bool packed = type == GFX_XR_BGR_SRGB;
        for (unsigned code = 0; code <= 1023; ++code) {
            const float v = packed ? code / 1023.f : code * 64 / 65535.f;
            float channels[4]{v, v, v, v};
            require(piano_test_xr_fold(type, channels, 1), "fold extended sRGB transfer");
            const double x = (double(code) - 384) / 510;
            const double expected = std::abs(x) <= .04045 ? x / 12.92 :
                std::copysign(std::pow((std::abs(x) + .055) / 1.055, 2.4), x);
            for (unsigned c = 0; c < 3; ++c)
                require(std::abs(channels[c] - expected) < .00001, "extended sRGB code");
            require(std::abs(channels[3] - (packed ? 1 : std::clamp(x, 0., 1.))) < .00001, "linear XR alpha");
        }
    }
}

void xr_draws(std::span<const uint8_t> library)
{
    char directory[] = "direct-xr-cache.XXXXXXXX";
    require(mkdtemp(directory) && !setenv("PIANO_DIRECT_RENDER_CACHE_DIR", directory, 1),
            "isolate XR10 variant cache");
    const auto cleanup = std::shared_ptr<const void>(directory, [](const void* path) {
        std::error_code error;
        std::filesystem::remove_all(static_cast<const char*>(path), error);
    });

    using F = tex::Format;
    const auto descriptor = pipeline(library, "xr_vs", "xr_fs", rop::PixelFormat::BGRA8Unorm);
    const auto base = gfx::DirectGraphicsPipeline::compile(descriptor.vertex, descriptor.fragment, descriptor.formats);
    const auto bgr = base.specialize_textures({0, GFX_XR_BGR << 6});
    const auto bgra = base.specialize_textures({0, GFX_XR_BGRA << 6});
    const auto fs = gfx::Program::Fragment;
    require(!std::ranges::equal(base.program(fs).binary, bgr.program(fs).binary) &&
            !std::ranges::equal(base.program(fs).binary, bgra.program(fs).binary) &&
            !std::ranges::equal(bgr.program(fs).binary, bgra.program(fs).binary),
            "ir3 distinguishes the two XR10 decodes and ordinary UNORM");
    for (bool reopen : {false, true}) {
        Fixture f;
        RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
        pass.colors[0] = color(f.engine.allocate(8192), 256);
        RenderEncoder encoder(pass);
        encoder.set_pipeline(f.engine.create_render_pipeline(descriptor));
        encoder.fragment().samplers[1] = tex::SamplerSpec{.min_filter = tex::Filter::linear,
                                                         .mag_filter = tex::Filter::linear};
        auto texture = [&](F format, uint32_t code, unsigned bytes) {
            const auto image = iosurface(f.engine, 17, 5, code, bytes);
            auto layout = tex::TextureLayout::create({.format = format, .width = 17, .height = 5,
                .linear_import = tex::LinearImport{image.pitch}});
            return SampledTexture{{image.buffer}, layout, {}};
        };
        auto narrow = texture(F::bgr10_xr, 'w30r', 4);
        auto wide = texture(F::bgra10_xr, 'w40a', 8);
        auto ordinary = texture(F::bgr10a2_unorm, 'l10r', 4);
        for (auto* input : {&ordinary, &narrow, &wide, &narrow, &ordinary}) {
            encoder.fragment().textures[3] = *input;
            // Stale bindings on unused slots and stages must not specialize the draw.
            encoder.fragment().textures[1] = wide;
            encoder.vertex().textures[3] = narrow;
            encoder.draw({.vertex_count = 3, .instance_count = 1});
        }
        const auto commands = f.engine.encode(encoder);
        const auto regs = draw_registers(commands.streams().front());
        const auto shader = [&](size_t i) { return regs.at(i).at(REG_A6XX_SP_PS_BASE); };
        require(regs.size() == 5 && shader(0) != shader(1) && shader(0) != shader(2) &&
                shader(1) != shader(2) && shader(1) == shader(3) && shader(0) == shader(4),
                "draw snapshots select and reuse the correct resident fragment program");
        auto stats = f.engine.cache_stats();
        require(stats.translations == (reopen ? 0 : 1) && stats.compilations == (reopen ? 0 : 3) &&
                stats.hits == (reopen ? 4 : 1), "separate XR10 memory and disk cache entries");
        f.submit(commands);
        // The same texture index in VS and FS must have independent class bits.
        const auto pair = pipeline(library, "xr_displace_vs", "xr_pair_fs", rop::PixelFormat::BGRA8Unorm);
        RenderEncoder mixed(pass);
        f.bind(mixed, f.engine.create_render_pipeline(pair));
        mixed.vertex().samplers[1] = mixed.fragment().samplers[1] = tex::SamplerSpec{};
        mixed.fragment().textures[15] = wide;
        auto draw = [&](const SampledTexture& vs_input, const SampledTexture& fs_input) {
            mixed.vertex().textures[3] = vs_input;
            mixed.fragment().textures[3] = fs_input;
            mixed.draw({.vertex_count = 3, .instance_count = 1});
        };
        draw(narrow, ordinary);
        draw(ordinary, narrow);
        draw(wide, narrow);
        mixed.fragment().textures[15] = narrow;
        draw(wide, narrow);
        f.submit(f.engine.encode(mixed));
        const auto total = f.engine.cache_stats();
        require(total.compilations == (reopen ? 0 : 8) && total.hits == (reopen ? 9 : 1) &&
                total.translations == (reopen ? 0 : 2), "XR10 cache keys isolate stages and slot 15");
        require(!f.transport->stats().blits && !f.transport->stats().imported_writes,
                "sampling XR10 requires no blit or source write");
    }
}

void hdr(std::span<const uint8_t> library, std::span<const std::byte> kernels)
{
    unsigned conversions = 0;
    Fixture f({.context = &conversions,
        .complete = [](void* context, const piano::a830::detail::MockDispatch& dispatch) {
            require(dispatch.local == present::kWave64Tile && dispatch.groups == piano::a830::Size{2, 8, 1},
                    "scanout_convert dispatch shape");
            present::FrameParams params;
            const auto& args = dispatch.arguments;
            require(args[3].bytes.size() == sizeof(params), "scanout_convert params UBO");
            std::memcpy(&params, args[3].bytes.data(), sizeof(params));
            require(args[2].bytes.size() == 65536 * 4, "scanout_convert half table");
            auto codes = std::vector<uint32_t>(65536);
            std::memcpy(codes.data(), args[2].bytes.data(), args[2].bytes.size());
            require(present::reference_rgba16f_to_bgrx8(args[0].bytes, args[1].bytes, codes, params),
                    "convert RGBA16F");
            ++*static_cast<unsigned*>(context);
        }});
    Engine compute(shared(f.transport), compute_aperture);
    present::DirectScanoutPresenter presenter(compute, kernels);
    const auto surface = iosurface(f.engine, 32, 32, present::kFourccRgba16f, 8);
    RenderPass pass{.width = 32, .height = 32};
    pass.colors[0] = color(surface.buffer, surface.pitch, rop::PixelFormat::RGBA16Float);
    RenderEncoder encoder(pass);
    const auto program = f.engine.create_render_pipeline(pipeline(library, "mesh_vs", "hdr_fs",
                                                                   rop::PixelFormat::RGBA16Float));
    f.bind(encoder, program);
    encoder.draw({.vertex_count = 3, .instance_count = 1});
    const auto commands = f.engine.encode(encoder);
    const auto state = raster(draw_registers(commands.streams().front()).front());
    const auto pixel = rop::simulate_rop_pixel(state, {rop::PixelFormat::RGBA16Float}, 0,
                                             {.source = {2, .5f, .25f, 1}}, {});
    require(pixel.color_written && close(pixel.pixel.color[0], 2), "HDR output survives ROP");
    const std::array<uint16_t, 4> half{0x4000, 0x3800, 0x3400, 0x3c00};
    std::memcpy(surface.buffer.contents().data(), half.data(), sizeof(half));
    const auto scanout = compute.allocate(4096);
    bool swapped = false;
    const PresentRequest present{.source = {surface.buffer},
        .surface = {present::kFourccRgba16f, 32, 32, 0, surface.pitch, surface.buffer.size(), 1},
        .scanout = {32, 32, 128, scanout.size()},
        .swap = [&](const auto& plan, uint64_t fence, const auto&) {
            require(fence && conversions == 1 && plan.action == present::Action::kDirectGpuConvertRgba16f,
                    "HDR chooses and retires native scanout_convert before swap");
            swapped = true;
        },
        .presenter = &presenter, .scanout_buffer = scanout};
    f.submit(commands, &present);
    const auto pixel_bytes = scanout.contents();
    require(swapped && pixel_bytes[0] == std::byte{137} && pixel_bytes[1] == std::byte{188} &&
            pixel_bytes[2] == std::byte{255} && pixel_bytes[3] == std::byte{255}, "HDR BGRX8 code");
}

Attachment depth(DirectRenderEngine& engine, uint32_t w, uint32_t h, uint32_t samples = 1)
{
    const auto layout = tex::TextureLayout::create({.format = tex::Format::depth32_float,
        .mode = tex::LayoutMode::tiled, .width = w, .height = h, .samples = samples});
    Attachment result{.format = rop::PixelFormat::Depth32Float, .load = tiler::LoadAction::Clear,
        .store = tiler::StoreAction::Store,
        .backing = {.storage = {engine.allocate(layout.size_bytes())},
                    .row_pitch = layout.mips().front().row_pitch, .tiled = true},
        .clear = {std::bit_cast<uint32_t>(1.f), 0, 0, 0}};
    return result;
}

void mesh(std::span<const uint8_t> library, bool retry = false)
{
    Fixture f;
    RenderPass pass{.width = 1024, .height = 768};
    pass.colors[0] = color(f.engine.allocate(4096 * 768), 4096);
    pass.depth = depth(f.engine, 1024, 768);
    RenderEncoder encoder(pass);
    auto descriptor = pipeline(library, "mesh_vs", "flat_fs", rop::PixelFormat::BGRA8Unorm);
    descriptor.formats.depth_format = uint32_t(rop::PixelFormat::Depth32Float);
    const auto program = f.engine.create_render_pipeline(descriptor);
    f.bind(encoder, program);
    encoder.state().rasterizer.cull_mode = rop::CullMode::Back;
    encoder.state().depth_stencil = {true, rop::CompareFunction::Less};
    encoder.draw({.index_type = vfd::IndexType::UInt16, .vertex_count = 6, .instance_count = 2,
                  .max_index = 3}, {f.index});
    const auto commands = f.engine.encode(encoder);
    const auto& frame = commands.streams().front();
    require(frame.mode == Mode::Gmem && frame.tiles.hw_binning &&
            frame.tiles.tiles_x * frame.tiles.tiles_y > 2 && !frame.binning.empty(), "multi-tile GMEM binning");
    require(!has_op(frame.binning, CP_LOAD_STATE6_FRAG) &&
            has_op(frame.primary, CP_SET_BIN_DATA5_OFFSET), "binning visibility stream");
    const auto registers = draw_registers(frame).front();
    check_vertex(registers, f.vertices, program);
    const auto state = raster(registers);
    require(state.cull_back && !state.cull_front, "back-face cull is in the child IB");
    const std::array<rop::SimPoint, 3> points{{{-.8, -.8, .25, 1}, {.8, -.8, .25, 1},
                                                {-.8, .8, .25, 1}}};
    auto reversed = points;
    std::swap(reversed[0], reversed[1]);
    require(rop::simulate_rop_triangle(state, points).culled != rop::simulate_rop_triangle(state, reversed).culled,
            "ROP culls precisely one of the two windings");
    const auto visible = rop::simulate_rop_pixel(state,
        {rop::PixelFormat::BGRA8Unorm, rop::PixelFormat::Depth32Float}, 0,
        {.position = {0, 0, .25, 1}, .source = {1, 0, 0, 1}}, {.depth = .5f});
    const auto hidden = rop::simulate_rop_pixel(state,
        {rop::PixelFormat::BGRA8Unorm, rop::PixelFormat::Depth32Float}, 0,
        {.position = {0, 0, .75, 1}}, {.depth = .5f});
    require(visible.depth_written && close(visible.pixel.depth, .25f) && !hidden.color_written,
            "depth comparison updates only a nearer sample");
    if (retry) {
        f.transport->overflow_next_binning_pass();
        require(f.engine.submit(commands) != 0, "overflow retry completes");
        const auto stats = f.transport->stats();
        require(stats.submitted == 2 && stats.retired == 2 && stats.bin_draws == 1,
                "safe overflow replays with software tile selection and retires both fences");
    } else {
        f.submit(commands);
        require(f.transport->stats().bin_draws == 1 && f.transport->stats().draws > 2,
                "ABI submission visits one bin IB and several render tiles");
    }
}

void msaa(std::span<const uint8_t> library)
{
    Fixture f;
    const auto output = iosurface(f.engine, 128, 64, present::kFourccBgra8, 4);
    RenderPass pass{.width = 128, .height = 64, .samples = 4};
    pass.colors[0] = Attachment{.format = rop::PixelFormat::BGRA8Unorm,
        .load = tiler::LoadAction::Clear, .store = tiler::StoreAction::MultisampleResolve,
        .resolve = {.storage = {output.buffer}, .row_pitch = output.pitch}};
    pass.depth = Attachment{.format = rop::PixelFormat::Depth32Float_Stencil8,
        .load = tiler::LoadAction::Clear, .clear = {std::bit_cast<uint32_t>(1.f), 0, 0, 0}};
    pass.stencil = Attachment{.format = rop::PixelFormat::Depth32Float_Stencil8,
        .load = tiler::LoadAction::Clear};
    RenderEncoder encoder(pass);
    auto descriptor = pipeline(library, "mesh_vs", "msaa_fs", rop::PixelFormat::BGRA8Unorm);
    descriptor.formats.samples = 4;
    descriptor.formats.depth_format = uint32_t(rop::PixelFormat::Depth32Float_Stencil8);
    const auto program = f.engine.create_render_pipeline(descriptor);
    f.bind(encoder, program);
    encoder.state().depth_stencil = {true, rop::CompareFunction::Less, true, true};
    encoder.draw({.vertex_count = 3, .instance_count = 1});
    const auto commands = f.engine.encode(encoder);
    const auto& frame = commands.streams().front();
    require(frame.mode == Mode::Gmem && frame.tiles.planes[0].bytes_per_pixel == 16 &&
            frame.tiles.planes[8].bytes_per_pixel == 16 && frame.tiles.planes[9].bytes_per_pixel == 4,
            "GMEM makes four-sample color, depth and separate stencil planes");
    require(has_event(frame.primary, CCU_RESOLVE), "hardware resolve event");
    require(program.program(gfx::Program::Fragment).per_sample, "sample_id compiles per-sample shader");
    const auto state = raster(draw_registers(frame).front());
    require(state.samples == rop::HwSamples::Four, "ROP receives four-sample register state");
    float total = 0;
    for (unsigned sample = 0; sample != 4; ++sample) {
        const auto out = rop::simulate_rop_pixel(state,
            {rop::PixelFormat::BGRA8Unorm, rop::PixelFormat::Depth32Float_Stencil8}, 0,
            {.position = {0, 0, .25, 1}, .sample = sample, .source = {float(sample) / 3, 0, 0, 1}}, {});
        require(out.color_written, "all four MSAA samples run");
        total += out.pixel.color[0];
    }
    require(close(total / 4, .5f), "four samples average to the reference resolve");
    f.submit(commands);
    require(f.transport->stats().imported_writes == 1, "single-sample resolve target in manifest");
}

void mrt(std::span<const uint8_t> library)
{
    Fixture f;
    RenderPass pass{.width = 64, .height = 32};
    pass.colors[0] = color(f.engine.allocate(8192), 256);
    pass.colors[1] = color(f.engine.allocate(8192), 256, rop::PixelFormat::RGBA8Unorm);
    pass.depth = depth(f.engine, 64, 32);
    pass.stencil = Attachment{.format = rop::PixelFormat::Stencil8, .load = tiler::LoadAction::Clear,
        .store = tiler::StoreAction::Store, .backing = {.storage = {f.engine.allocate(8192)},
                                                      .row_pitch = 128, .tiled = true}};
    auto descriptor = pipeline(library, "bases_vs", "mrt_fs", rop::PixelFormat::BGRA8Unorm);
    descriptor.formats.color_formats[1] = uint32_t(rop::PixelFormat::RGBA8Unorm);
    descriptor.formats.depth_format = uint32_t(rop::PixelFormat::Depth32Float_Stencil8);
    descriptor.blend.attachments[1].blending_enabled = true;
    descriptor.blend.attachments[1].source_rgb_blend_factor = rop::BlendFactor::BlendColor;
    descriptor.blend.attachments[1].destination_rgb_blend_factor = rop::BlendFactor::OneMinusBlendColor;
    const auto program = f.engine.create_render_pipeline(descriptor);
    require(program.program(gfx::Program::Fragment).mrt_mask == 3, "ir3 exports both MRTs");
    RenderEncoder encoder(pass);
    f.bind(encoder, program);
    encoder.state().viewport = rop::Viewport{0, 0, 64, 32, 0, 1};
    encoder.state().scissor = rop::ScissorRect{0, 0, 64, 32};
    encoder.state().depth_stencil.has_front_face_stencil = true;
    encoder.state().depth_stencil.front_face_stencil.depth_stencil_pass_operation = rop::StencilOperation::Replace;
    encoder.state().stencil_reference = 19;
    encoder.state().blend_color = {0.25f, 0.5f, 0.75f, 1};
    encoder.draw({.vertex_count = 3, .instance_count = 1});
    encoder.state().viewport = rop::Viewport{4, 4, 48, 24, 0, 1};
    encoder.state().scissor = rop::ScissorRect{8, 8, 32, 16};
    encoder.state().stencil_reference = 57;
    encoder.state().blend_color = {.75f, .5f, .25f, 1};
    const auto args = buffer(f.engine, std::array<uint32_t, 4>{3, 1, 0, 1});
    encoder.draw({.indirect = true, .vertex_count = 3, .instance_count = 1}, {}, {args});
    const auto indexed = buffer(f.engine, std::array<uint32_t, 5>{6, 1, 0, 0, 2});
    encoder.draw({.indirect = true, .index_type = vfd::IndexType::UInt16, .instance_count = 1,
                  .max_index = 3}, {f.index}, {indexed});
    const auto commands = f.engine.encode(encoder);
    require(has_op(commands.streams().front().rendering, CP_DRAW_INDIRECT) &&
            has_op(commands.streams().front().rendering, CP_DRAW_INDX_INDIRECT) &&
            has_op(commands.streams().front().rendering, CP_MEM_TO_MEM),
            "non-indexed and indexed indirect packets populate shader base parameters");
    const auto snapshots = draw_registers(commands.streams().front());
    const auto first = raster(snapshots[0]), second = raster(snapshots[1]);
    require(first.stencil_reference == 19 && second.stencil_reference == 57 &&
            first.x_scale != second.x_scale && first.screen_scissor.left == 0 &&
            second.screen_scissor.left == 8 && close(second.blend_constant[0], .75f),
            "dynamic state snapshots survive encoding");
    const auto pixel = rop::simulate_rop_pixel(second,
        {rop::PixelFormat::RGBA8Unorm, rop::PixelFormat::Depth32Float_Stencil8}, 1,
        {.source = {.8f, .4f, .1f, .5f}}, {.color = {0, 0, 1, 1}});
    require(pixel.color_written && close(pixel.pixel.color[0], .6f) &&
            close(pixel.pixel.color[2], .775f) && close(pixel.pixel.color[3], .5f) &&
            pixel.pixel.stencil == 57, "MRT1 constant blend and replace stencil");
    f.submit(commands);
}

void constant_budget(std::span<const uint8_t> library)
{
    Fixture f;
    auto compile = [&](const char* vs, const char* fs) {
        return f.engine.create_render_pipeline(pipeline(library, vs, fs, rop::PixelFormat::BGRA8Unorm));
    };
    const auto vs = gfx::Program::RenderingVertex;
    const auto fs = gfx::Program::Fragment;
    const auto vertex = compile("budget_vs", "flat_fs").program(vs).const_vec4s;
    const auto fragment = compile("mesh_vs", "budget_fs").program(fs).const_vec4s;
    const auto pair = compile("budget_vs", "budget_fs");
    const auto trimmed = pair.program(vs).const_vec4s + pair.program(fs).const_vec4s;
    std::cout << "VS=" << vertex << " FS=" << fragment << " combined after trim=" << trimmed << "\n";
    require(vertex + fragment > 512 && trimmed <= 512, "ir3 trims the combined VS/FS constant budget");
    require(!pair.program(gfx::Program::BinningVertex).binary.empty(), "budgeted VS has binning variant");
}

void argument_pointers(std::span<const uint8_t> library)
{
    Fixture f;
    RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
    pass.colors[0] = color(f.engine.allocate(8192), 256);
    RenderEncoder encoder(pass);
    auto descriptor = pipeline(library, "quad_vs", "pointer_fs", rop::PixelFormat::BGRA8Unorm);
    const auto program = f.engine.create_render_pipeline(descriptor);
    f.bind(encoder, program);
    encoder.vertex().buffers[1] = {buffer(f.engine, std::array{0.f, 0.f, 0.f, 0.f})};
    const auto colors = buffer(f.engine, std::array{1.f, 0.f, 0.f, 1.f, 0.f, 0.f, 1.f, 1.f});
    encoder.fragment().buffers[4] = {buffer(f.engine, colors.gpu_address())};
    auto args = std::make_shared<IndirectResources>();
    args->buffers.push_back({colors});
    encoder.fragment().indirect = args;
    encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
    const auto commands = f.engine.encode(encoder);
    require(has_op(commands.streams().front().rendering, CP_LOAD_STATE6_FRAG), "fragment physical root upload");
}

void argument_textures(std::span<const uint8_t> library)
{
    Fixture f;
    RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
    pass.colors[0] = color(f.engine.allocate(8192), 256);
    RenderEncoder encoder(pass);
    auto descriptor = pipeline(library, "quad_vs", "indirect_fs", rop::PixelFormat::BGRA8Unorm);
    const auto program = f.engine.create_render_pipeline(descriptor);
    f.bind(encoder, program);
    encoder.vertex().buffers[1] = {buffer(f.engine, std::array{0.f, 0.f, 0.f, 0.f})};
    encoder.fragment().buffers[4] = {buffer(f.engine, std::array<uint64_t,3>{117, 38, 0x3f800000})};
    const auto texture = tex::TextureLayout::create({.width = 16, .height = 4});
    const auto pixels = f.engine.allocate(texture.size_bytes());
    auto args = std::make_shared<IndirectResources>();
    args->images.push_back({117, {{pixels}, texture, {}}, 0});
    args->samplers.push_back({38, tex::sampler_slot(tex::pack_sampler({})), 0});
    encoder.fragment().indirect = args;
    encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
    const auto commands = f.engine.encode(encoder);
    require(program.program(gfx::Program::Fragment).bindless &&
            has_op(commands.streams().front().rendering, CP_LOAD_STATE6_FRAG), "bindless fragment argument resources");
}

void function_tables(std::span<const uint8_t> library)
{
    Fixture f;
    auto descriptor = pipeline(library, "quad_vs", "table_fs", rop::PixelFormat::BGRA8Unorm);
    const auto bytes = std::as_bytes(library);
    const auto visibility = LinkedAirVisibility::public_function;
    std::array links{LinkedAirFunction{bytes, "toneDouble", {}, {}, visibility},
                     LinkedAirFunction{bytes, "toneSquare", {}, {}, visibility}};
    descriptor.fragment_links = links;
    const auto first = f.engine.create_render_pipeline(descriptor);
    require(!first.program(gfx::Program::Fragment).binary.empty(), "fragment function table ir3");
    const auto before = f.engine.cache_stats();
    const auto again = f.engine.create_render_pipeline(descriptor);
    require(f.engine.cache_stats().hits > before.hits, "linked stage cache hit");
    std::swap(links[0], links[1]);
    const auto reordered = f.engine.create_render_pipeline(descriptor);
    require(!std::ranges::equal(again.program(gfx::Program::Fragment).binary,
                                reordered.program(gfx::Program::Fragment).binary),
            "reordered function words specialize the fragment pipeline");
}

void warm(std::span<const uint8_t> air)
{
    char directory[] = "direct-render-cache.XXXXXXXX";
    require(mkdtemp(directory) != nullptr, "create native shader cache fixture");
    const auto cleanup = std::shared_ptr<const void>(directory, [](const void* path) {
        std::error_code error;
        std::filesystem::remove_all(static_cast<const char*>(path), error);
    });
    require(setenv("PIANO_DIRECT_RENDER_CACHE_DIR", directory, 1) == 0, "configure native shader cache");
    Fixture f;
    auto descriptor = pipeline(air, "special_vs", "special_fs", rop::PixelFormat::BGRA8Unorm);
    float shift = .0625f, exposure = .5f;
    const std::array vs{FunctionConstant{0, 3, std::as_bytes(std::span(&shift, 1))}};
    const std::array fs{FunctionConstant{0, 3, std::as_bytes(std::span(&exposure, 1)), "exposure"}};
    descriptor.vertex_constants = vs;
    descriptor.fragment_constants = fs;
    const auto first = f.engine.create_render_pipeline(descriptor);
    const auto before = f.engine.cache_stats();
    const auto second = f.engine.create_render_pipeline(descriptor);
    const auto after = f.engine.cache_stats();
    require(before.compilations == 1 && after.compilations == before.compilations &&
            after.hits == before.hits + 1, "warm linked pipeline hit does zero recompiles");
    for (auto stage : {gfx::Program::RenderingVertex, gfx::Program::BinningVertex, gfx::Program::Fragment})
        require(first.program(stage).binary.data() == second.program(stage).binary.data(),
                "cache stores all three compiler variants");
    Fixture reopened;
    const auto disk = reopened.engine.create_render_pipeline(descriptor);
    const auto disk_stats = reopened.engine.cache_stats();
    require(disk_stats.hits == 1 && disk_stats.compilations == 0 && disk_stats.translations == 0,
            "the disk hit restores linked variants without AIR translation or ir3 compilation");
    for (auto stage : {gfx::Program::RenderingVertex, gfx::Program::BinningVertex, gfx::Program::Fragment})
        require(std::ranges::equal(first.program(stage).binary, disk.program(stage).binary),
                "all disk-cached shader binaries match a cold compile");
    exposure = .25f;
    const auto third = f.engine.create_render_pipeline(descriptor);
    require(!std::ranges::equal(first.program(gfx::Program::Fragment).binary,
                                third.program(gfx::Program::Fragment).binary),
            "Metal constant specializes ir3 binary and invalidates cache key");

    RenderPass pass{.width = 64, .height = 32};
    pass.colors[0] = color(reopened.engine.allocate(8192), 256);
    RenderEncoder cached_encoder(pass);
    reopened.bind(cached_encoder, disk);
    cached_encoder.draw({.vertex_count = 3, .instance_count = 1});
    const auto commands = reopened.engine.encode(cached_encoder);
    check_vertex(draw_registers(commands.streams().front()).front(), reopened.vertices, disk);
    reopened.submit(commands);
}

void chunking(std::span<const uint8_t> library)
{
    Fixture f;
    RenderPass pass{.width = 64, .height = 32};
    pass.colors[0] = color(f.engine.allocate(8192), 256);
    RenderEncoder encoder(pass);
    const auto program = f.engine.create_render_pipeline(pipeline(library, "quad_vs", "hdr_fs",
                                                                   rop::PixelFormat::BGRA8Unorm));
    f.bind(encoder, program);
    for (unsigned i = 0; i < 135; ++i) {
        encoder.vertex().buffers[1] = {buffer(f.engine, std::array{float(i) / 128, 0.f, 0.f, 0.f})};
        encoder.draw({.vertex_count = 3, .instance_count = 1});
    }
    const auto commands = f.engine.encode(encoder);
    require(commands.streams().size() > 1, "split across both manifest and 128-buffer limits");
    require(has_event(commands.streams().front().primary, CCU_RESOLVE), "first chunk applies clear");
    for (const auto& chunk : commands.streams().subspan(1))
        require(!has_event(chunk.primary, CCU_RESOLVE), "continued chunks keep accumulated color");
    f.submit(commands);
    require(f.transport->stats().draws == 135, "all split draws were submitted");
}

struct RetryTransport final : piano::a830::detail::Transport {
    test::GraphicsMock mock;
    unsigned waits = 0, timeout_at = 0, timeouts = 0;
    unsigned reject_submits = 0;

    IOReturn call(unsigned method, const void* in, size_t size, void* out, size_t* used) override
    {
        if (method == NativeAdrenoMethodSubmitManifest && reject_submits) {
            if (--reject_submits)
                return kIOReturnBusy;
            throw std::runtime_error("injected pre-submit failure");
        }
        if (method == NativeAdrenoMethodWaitFence && ++waits >= timeout_at && timeouts) {
            --timeouts;
            return kIOReturnTimeout;
        }
        if (method == NativeAdrenoMethodBoImport) {
            // Make an accidental acquire of unpublished staging deterministic.
            const auto& import = *static_cast<const NativeAdrenoAbiBoImport*>(in);
            std::memset(reinterpret_cast<void*>(import.address), 0xcc, import.bytes);
        }
        return mock.call(method, in, size, out, used);
    }

    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
    {
        return mock.map_cpu(token, coherent, address, bytes);
    }

    IOReturn unmap_cpu(unsigned token, uintptr_t address) override
    {
        return mock.unmap_cpu(token, address);
    }
};

void chunk_retirement(unsigned active, bool retry_succeeds)
{
    // Offset by one byte to force separate staging even on a coherent host.
    struct alignas(64) Image {
        std::byte pad;
        std::array<std::byte, 4096> pixels;
        bool filled(uint8_t value) const {
            return std::ranges::all_of(pixels, [=](std::byte b) { return b == std::byte{value}; });
        }
    };
    auto first = std::make_shared<Image>(), last = std::make_shared<Image>();
    first->pixels.fill(std::byte{0x11});
    last->pixels.fill(std::byte{0x22});
    auto io = std::make_shared<RetryTransport>();
    io->timeout_at = active + 1;
    io->timeouts = retry_succeeds ? 1 : 2;
    {
        DirectRenderEngine engine(io, render_aperture);
        std::vector<Blit> fills;
        fills.push_back({.destination = {engine.import_linear_image(first->pixels, first)},
                         .row_bytes = 4096, .fill = 0xaa});
        // The writeback and primary IB reserve two tagged manifest entries.
        while (fills.size() < NativeAdrenoAbiMaxManifestAccesses - 2)
            fills.push_back({.destination = {engine.allocate(4)}, .row_bytes = 4});
        fills.push_back({.destination = {engine.import_linear_image(last->pixels, last)},
                         .row_bytes = 4096, .fill = 0xbb});
        try {
            engine.blit(fills);
            require(false, "expected a render fence timeout");
        } catch (const std::system_error& error) {
            require(error.code().value() == kIOReturnTimeout && engine.lost(), "timeout loses the queue");
        }
        require(first->filled(active ? 0xaa : 0x11) && last->filled(0x22),
                "only completed chunks published before teardown");
        if (active)
            first->pixels.fill(std::byte{0x33}); // A retired chunk must not be acquired twice.
    }
    const auto stats = io->mock.stats();
    require(stats.max_manifest == NativeAdrenoAbiMaxManifestAccesses &&
            io->waits == active + 2 && stats.submitted == active + 1 &&
            stats.retired == active + unsigned(retry_succeeds), "retry only the pending fence");
    require(first->filled(active ? 0x33 : retry_succeeds ? 0xaa : 0x11), "first chunk import after retry");
    require(last->filled(active && retry_succeeds ? 0xbb : 0x22), "second chunk import after retry");
    std::weak_ptr<Image> owner = active ? last : first;
    first.reset();
    last.reset();
    require(owner.expired() == retry_succeeds, "retain mappings until retirement is known");
}

void submit_rejection()
{
    auto io = std::make_shared<RetryTransport>();
    DirectRenderEngine engine(io, render_aperture);
    const Blit fill{.destination = {engine.allocate(4)}, .row_bytes = 4};
    io->reject_submits = 2; // Busy, then throw before accepting the retry.
    try {
        engine.blit(fill);
    } catch (const std::runtime_error& error) {
        require(std::string_view(error.what()) == "injected pre-submit failure", "submit exception");
    }
    require(!engine.lost() && !io->waits && !io->mock.stats().submitted, "rejected submit leaves queue idle");
    require(engine.blit(fill) && io->mock.stats().retired == 1, "queue reusable after rejected submit");
}

void gmem_chunking(std::span<const uint8_t> library)
{
    Fixture f;
    const auto output = iosurface(f.engine, 128, 64, present::kFourccBgra8, 4);
    RenderPass pass{.width = 128, .height = 64, .samples = 2};
    pass.colors[0] = Attachment{.format = rop::PixelFormat::BGRA8Unorm,
        .load = tiler::LoadAction::Clear, .store = tiler::StoreAction::MultisampleResolve,
        .resolve = {.storage = {output.buffer}, .row_pitch = output.pitch}};
    auto descriptor = pipeline(library, "quad_vs", "msaa_fs", rop::PixelFormat::BGRA8Unorm);
    descriptor.formats.samples = 2;
    RenderEncoder encoder(pass);
    f.bind(encoder, f.engine.create_render_pipeline(descriptor));
    for (unsigned i = 0; i < 65; ++i) {
        encoder.vertex().buffers[1] = {buffer(f.engine, std::array{float(i) / 128, 0.f, 0.f, 0.f})};
        encoder.draw({.vertex_count = 3, .instance_count = 1});
    }
    const auto commands = f.engine.encode(encoder);
    require(commands.streams().size() > 1 &&
            std::ranges::all_of(commands.streams(), [](const auto& chunk) {
                return chunk.mode == Mode::Gmem && chunk.tiles.planes[0].bytes_per_pixel == 8;
            }), "split GMEM preserves 2x samples via transient fdl6 storage");
    f.submit(commands);
    require(f.transport->stats().imported_writes == 1,
            "only the final GMEM chunk resolves to the imported surface");
}

void policy(std::span<const uint8_t> library)
{
    Fixture f;
    const auto program = f.engine.create_render_pipeline(pipeline(library, "mesh_vs", "hdr_fs",
                                                                   rop::PixelFormat::RGBA16Float));
    const auto layout = tex::TextureLayout::create({.format = tex::Format::rgba16_float,
        .mode = tex::LayoutMode::ubwc, .width = 128, .height = 64});
    const auto& mip = layout.mips().front();
    require(mip.mode == tex::LayoutMode::ubwc, "fdl6 offscreen UBWC layout");
    const auto image = f.engine.allocate(layout.size_bytes());
    RenderPass pass{.width = 128, .height = 64, .prefer_gmem = true};
    pass.colors[0] = color(image, mip.row_pitch, rop::PixelFormat::RGBA16Float);
    pass.colors[0]->backing = {.storage = {image, mip.offset, mip.slice_bytes}, .row_pitch = mip.row_pitch,
        .layer_stride = layout.layer_stride(0), .tiled = true,
        .flags = SurfaceFlags{{image, mip.flag_offset, mip.flag_slice_bytes}, mip.flag_pitch,
                              layout.flag_layer_stride()}};
    RenderEncoder encoder(pass);
    f.bind(encoder, program);
    encoder.draw({.vertex_count = 3, .instance_count = 1});
    const auto sysmem = f.engine.encode(encoder);
    require(sysmem.streams().front().mode == Mode::Sysmem, "UBWC offscreen target chooses SYSMEM");
    const auto image_regs = draw_registers(sysmem.streams().front()).front();
    const uint32_t flags = REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(0);
    require((uint64_t(image_regs.at(flags + 1)) << 32 | image_regs.at(flags)) ==
            image.gpu_address() + mip.flag_offset, "SYSMEM binds the separate UBWC flag region");
    f.submit(sysmem);

    pass.prefer_gmem = false;
    pass.colors[0] = color(f.engine.allocate(128 * 64 * 8), 128 * 8, rop::PixelFormat::RGBA16Float);
    RenderEncoder simple(pass);
    f.bind(simple, program);
    simple.draw({.vertex_count = 3, .instance_count = 1});
    require(setenv("PIANO_DIRECT_RENDER_MODE", "gmem", 1) == 0, "set force-GMEM policy");
    const auto tiled = f.engine.encode(simple);
    require(tiled.streams().front().mode == Mode::Gmem, "GMEM override selects the tile engine");
    f.submit(tiled);
    require(setenv("PIANO_DIRECT_RENDER_MODE", "sysmem", 1) == 0, "set force-SYSMEM policy");
    const auto linear = f.engine.encode(simple);
    require(linear.streams().front().mode == Mode::Sysmem, "SYSMEM override selects the bypass");
    f.submit(linear);
    require(setenv("PIANO_DIRECT_RENDER_MODE", "auto", 1) == 0, "restore automatic policy");

    const auto mipped = tex::TextureLayout::create({.mode = tex::LayoutMode::tiled,
        .width = 128, .height = 64, .mip_levels = 2});
    const auto texture = f.engine.allocate(mipped.size_bytes());
    const auto& level0 = mipped.mips().front();
    pass.colors[0] = color(texture, level0.row_pitch, rop::PixelFormat::RGBA8Unorm);
    pass.colors[0]->backing = {.storage = {texture, level0.offset, level0.slice_bytes},
                              .row_pitch = level0.row_pitch,
                              .layer_stride = mipped.layer_stride(0), .tiled = true};
    pass.depth = Attachment{.format = rop::PixelFormat::Depth32Float, .load = tiler::LoadAction::Clear};
    auto textured = pipeline(library, "quad_vs", "textured_fs", rop::PixelFormat::RGBA8Unorm);
    textured.formats.depth_format = uint32_t(rop::PixelFormat::Depth32Float);
    RenderEncoder disjoint(pass);
    f.bind(disjoint, f.engine.create_render_pipeline(textured));
    disjoint.vertex().buffers[1] = {buffer(f.engine, std::array{0.f, 0.f, 0.f, 0.f})};
    disjoint.fragment().buffers[4] = {buffer(f.engine, std::array{1.f, 1.f, 1.f, 1.f})};
    disjoint.fragment().textures[0] = SampledTexture{{texture}, mipped, {.base_mip = 1}};
    disjoint.fragment().samplers[0] = tex::SamplerSpec{};
    disjoint.draw({.vertex_count = 3, .instance_count = 1});
    const auto disjoint_commands = f.engine.encode(disjoint);
    require(disjoint_commands.streams().front().mode == Mode::Gmem,
            "sampling a disjoint mip of the render BO does not prevent memoryless GMEM");
    f.submit(disjoint_commands);
}

void texel_buffer(std::span<const uint8_t> library)
{
    Fixture f;
    RenderPass pass{.width = 64, .height = 32};
    pass.colors[0] = color(f.engine.allocate(8192), 256);
    const auto program = f.engine.create_render_pipeline(pipeline(library, "mesh_vs", "texel_buffer_fs",
                                                                   rop::PixelFormat::BGRA8Unorm));
    const std::array<float, 16> entries{1, 0, .5f, 1, 0, 1, .5f, 1, .5f, 1, 0, 1, .25f, .5f, .75f, 1};
    const auto table = buffer(f.engine, entries);
    RenderEncoder encoder(pass);
    f.bind(encoder, program);
    encoder.fragment().textures[2] = SampledTexelBuffer{{table},
        {.format = tex::Format::rgba32_float, .element_count = 4}};
    encoder.draw({.vertex_count = 3, .instance_count = 1});
    const auto commands = f.engine.encode(encoder);
    const auto regs = draw_registers(commands.streams().front()).front();
    require(program.program(gfx::Program::Fragment).bindless &&
            (regs.at(REG_A7XX_SP_GFX_BINDLESS_BASE(1)) & 3u) == BINDLESS_DESCRIPTOR_64B,
            "typed texel buffer is bound through a 64-byte FS descriptor");
    const auto fragment = rop::simulate_rop_pixel(raster(regs), {rop::PixelFormat::BGRA8Unorm}, 0,
        {.source = {entries[12], entries[13], entries[14], entries[15]}}, {});
    require(fragment.color_written && close(fragment.pixel.color[2], .75f), "typed lookup reference pixel");
    f.submit(commands);
}

void c_abi(std::span<const uint8_t> library)
{
    auto io = std::make_shared<test::GraphicsMock>(false);
    auto transport = shared(io);
    const piano_render_transport callbacks{
        .context = &transport,
        .call = [](void* ptr, uint32_t method, const void* in, size_t size, void* out, size_t* used) {
            const auto& io = *static_cast<SharedTransport*>(ptr);
            return io.call(io.context, method, in, size, out, used);
        },
        .map_cpu = [](void* ptr, uint32_t token, uint8_t coherent, uintptr_t* address, size_t* bytes) {
            const auto& io = *static_cast<SharedTransport*>(ptr);
            return io.map_cpu(io.context, token, coherent, address, bytes);
        },
        .unmap_cpu = [](void* ptr, uint32_t token, uintptr_t address) {
            const auto& io = *static_cast<SharedTransport*>(ptr);
            return io.unmap_cpu(io.context, token, address);
        },
    };
    const auto ok = [](int status) { require(status == PIANO_RENDER_OK, piano_render_last_error()); };
    piano_render_engine* native_engine = nullptr;
    ok(piano_render_engine_create_with_transport(&callbacks, render_aperture.base, render_aperture.bytes,
                                                 &native_engine));
    std::unique_ptr<piano_render_engine, decltype(&piano_render_engine_destroy)>
        engine(native_engine, piano_render_engine_destroy);
    piano_render_buffer* native_color = nullptr;
    ok(piano_render_buffer_allocate(engine.get(), 8192, &native_color));
    std::unique_ptr<piano_render_buffer, decltype(&piano_render_buffer_destroy)>
        target(native_color, piano_render_buffer_destroy);
    piano_render_buffer* native_vertices = nullptr;
    ok(piano_render_buffer_allocate(engine.get(), sizeof(quad), &native_vertices));
    std::unique_ptr<piano_render_buffer, decltype(&piano_render_buffer_destroy)>
        vertices(native_vertices, piano_render_buffer_destroy);
    std::memcpy(piano_render_buffer_contents(vertices.get()), quad.data(), sizeof(quad));

    piano_render_pass_desc pass;
    piano_render_pass_defaults(&pass);
    pass.width = 64;
    pass.height = 32;
    pass.colors[0] = {.format = 80, .load = 2, .store = 1, .backing = {{target.get()}, 0, 256}};
    piano_render_encoder* native_encoder = nullptr;
    ok(piano_render_begin(&pass, &native_encoder));
    std::unique_ptr<piano_render_encoder, decltype(&piano_render_encoder_destroy)>
        encoder(native_encoder, piano_render_encoder_destroy);

    piano_render_pipeline_desc desc;
    piano_render_pipeline_defaults(&desc);
    desc.vertex = {library.data(), library.size(), "mesh_vs"};
    desc.fragment = {library.data(), library.size(), "flat_fs"};
    desc.color_formats[0] = 80;
    desc.attributes[0] = {31, 0, 0};
    desc.attributes[3] = {29, 16, 0};
    desc.layouts[0].stride = sizeof(Vertex);
    piano_render_pipeline* native_pipeline = nullptr;
    ok(piano_render_pipeline_create(engine.get(), &desc, &native_pipeline));
    std::unique_ptr<piano_render_pipeline, decltype(&piano_render_pipeline_destroy)>
        program(native_pipeline, piano_render_pipeline_destroy);
    ok(piano_render_set_pipeline(encoder.get(), program.get()));
    ok(piano_render_set_buffer(encoder.get(), PIANO_RENDER_VERTEX, 0, {vertices.get()}));
    ok(piano_render_set_viewport(encoder.get(), 0, 0, 64, 32, 0, 1));
    ok(piano_render_set_scissor(encoder.get(), 4, 4, 56, 24));
    ok(piano_render_set_stencil_reference(encoder.get(), 1, 2));
    ok(piano_render_set_blend_color(encoder.get(), 1, 0, 0, 1));
    const piano_render_draw_desc command{.primitive = 3, .count = 3, .instances = 1};
    ok(piano_render_draw(encoder.get(), &command));
    piano_render_commands* native_commands = nullptr;
    ok(piano_render_end(engine.get(), encoder.get(), &native_commands));
    std::unique_ptr<piano_render_commands, decltype(&piano_render_commands_destroy)>
        commands(native_commands, piano_render_commands_destroy);
    vertices.reset();
    program.reset();
    encoder.reset();
    uint64_t fence = 0;
    ok(piano_render_submit(engine.get(), commands.get(), nullptr, &fence));
    require(fence && io->stats().retired == 1 && io->stats().draws == 1,
            "C ABI compiles, encodes, retains resources and retires a legacy manifest");
}

} // namespace

int main(int argc, char* argv[])
{
    @autoreleasepool {
        try {
            require(argc == 5, "usage: direct-render-tests scenario metallib air scanout-air");
            require(piano_render_enabled(), "C ABI feature flag");
            piano_render_pipeline_desc defaults{};
            piano_render_pipeline_defaults(&defaults);
            require(defaults.samples == 1 && defaults.layouts[0].step_rate == 1 &&
                    defaults.blend[0].write_mask == 0xf, "C ABI defaults");
            const std::string_view scenario(argv[1]);
            const auto library = read_file(scenario == "warm" ? argv[3] : argv[2]);
            if (scenario == "textured") {
                for (bool coherent : {false, true})
                    textured(library, coherent);
            }
            else if (scenario == "format-targets") {
                format_targets(library);
                volume_draw(library);
            }
            else if (scenario == "xr10-srgb") xr_srgb(library);
            else if (scenario == "xr10") {
                xr_reference(argv[2]);
                xr_draws(library);
            }
            else if (scenario == "hdr") {
                const auto kernels = read_file(argv[4]);
                hdr(library, std::as_bytes(std::span(kernels)));
            }
            else if (scenario == "mesh") mesh(library);
            else if (scenario == "vsc-overflow") mesh(library, true);
            else if (scenario == "msaa") msaa(library);
            else if (scenario == "mrt") mrt(library);
            else if (scenario == "constant-budget") constant_budget(library);
            else if (scenario == "argument-pointers") argument_pointers(library);
            else if (scenario == "argument-textures") argument_textures(library);
            else if (scenario == "function-tables") function_tables(library);
            else if (scenario == "warm") warm(library);
            else if (scenario == "chunking") chunking(library);
            else if (scenario == "chunk-retirement") {
                chunk_retirement(0, true);
                chunk_retirement(0, false);
                chunk_retirement(1, true);
                chunk_retirement(1, false);
                submit_rejection();
            }
            else if (scenario == "gmem-chunking") gmem_chunking(library);
            else if (scenario == "c-abi") c_abi(library);
            else if (scenario == "policy") policy(library);
            else if (scenario == "texel-buffer") texel_buffer(library);
            else throw std::invalid_argument("unknown render scenario");
            std::cout << "PASS " << scenario << "\n";
        } catch (const std::exception& error) {
            std::cerr << "FAIL " << (argc > 1 ? argv[1] : "render") << ": " << error.what() << "\n";
            return 1;
        }
    }
}
