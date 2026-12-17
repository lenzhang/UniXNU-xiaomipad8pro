/* SPDX-License-Identifier: MIT */
// Replay the pad2 QuartzCore Liquid Glass pass sequence with the real AIR
// library supplied by PIANO_REAL_QC_METALLIB. No Apple bytes live in the tree.
#include "DirectRenderEngine.hpp"
#include "DirectRenderMock.hpp"
#include "../tex/DirectTextureIO.hpp"
#include "../gfx/air.h"

#include <IOSurface/IOSurface.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

using namespace piano::a830;
using namespace piano::a830::render;

namespace {

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

struct RealLibrary {
    std::vector<uint8_t> storage;
    size_t offset = 0, length = 0;

    std::span<const uint8_t> air() const { return {storage.data() + offset, length}; }
};

RealLibrary read_real_library()
{
    const char* path = std::getenv("PIANO_REAL_QC_METALLIB");
    require(path && *path, "PIANO_REAL_QC_METALLIB is required for the real QuartzCore replay");
    std::ifstream file(path, std::ios::binary);
    require(bool(file), "open PIANO_REAL_QC_METALLIB");
    RealLibrary result{{std::istreambuf_iterator<char>(file), {}}, 0, 0};
    result.length = result.storage.size();
    require(result.length >= 8, "short real metallib");
    const auto word = [&](size_t at) {
        require(at <= result.storage.size() && result.storage.size() - at >= 4, "truncated fat header");
        const auto* p = result.storage.data() + at;
        return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    };
    if (word(0) == 0xcafebabe) {
        const uint32_t count = word(4);
        require(count <= (result.storage.size() - 8) / 20, "invalid fat slice count");
        bool found = false;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t at = 8 + i * 20;
            if (word(at) != 0x01000017)
                continue;
            result.offset = word(at + 8);
            result.length = word(at + 12);
            require(result.offset <= result.storage.size() &&
                    result.length <= result.storage.size() - result.offset && result.length >= 4,
                    "invalid AIR slice");
            found = true;
            break;
        }
        require(found, "universal metallib has no AIR slice");
    }
    require(std::equal(result.air().begin(), result.air().begin() + 4, "MTLB"),
            "real library's AIR slice is not MTLB");
    return result;
}

enum class ShaderPair { Glass, Fixed, Downsample };

PipelineDescriptor pipeline(std::span<const uint8_t> bytes, ShaderPair pair, uint32_t format, bool blend = false)
{
    const bool glass = pair == ShaderPair::Glass;
    const bool fixed = pair == ShaderPair::Fixed;
    PipelineDescriptor d{
        .vertex = {bytes, glass ? "variable_blur_vert_lph" :
                     fixed ? "fixed_vert_lph_spc" : "downsample_blur_vert_lph"},
        .fragment = {bytes, glass ? "glass_background_cr_lph" :
                       fixed ? "fixed_frag_lph_cpf" : "variable_blur_downsample_frag_lph"},
    };
    d.formats.color_formats[0] = format;
    d.attributes[0] = {vfd::VertexFormat::Float4, 0, 1};
    if (fixed) {
        d.attributes[3] = {vfd::VertexFormat::Float4, 16, 1};
    } else {
        d.attributes[1] = {vfd::VertexFormat::Float2, 16, 1};
        if (glass)
            d.attributes[2] = {vfd::VertexFormat::Float2, 24, 1};
    }
    d.layouts[1].stride = 32;
    if (blend) {
        d.blend.attachments[0] = {
            .blending_enabled = true,
            .source_rgb_blend_factor = rop::BlendFactor::One,
            .destination_rgb_blend_factor = rop::BlendFactor::OneMinusSourceAlpha,
            .source_alpha_blend_factor = rop::BlendFactor::One,
            .destination_alpha_blend_factor = rop::BlendFactor::OneMinusSourceAlpha,
        };
    }
    return d;
}

struct Image {
    RenderBuffer storage;
    tex::TextureLayout layout;
    rop::PixelFormat format = rop::PixelFormat::Invalid;

    SampledTexture sampled() const { return {{storage}, layout, {}}; }
    Attachment attachment(tiler::LoadAction load = tiler::LoadAction::Clear) const
    {
        const auto& mip = layout.mips().front();
        Attachment result{.format = format, .load = load, .store = tiler::StoreAction::Store,
            .backing = {.storage = {storage, mip.offset, mip.slice_bytes}, .row_pitch = mip.row_pitch,
                        .layer_stride = layout.layer_stride(0), .tiled = mip.mode != tex::LayoutMode::linear}};
        if (mip.flag_slice_bytes)
            result.backing.flags = SurfaceFlags{{storage, mip.flag_offset, mip.flag_slice_bytes},
                                                mip.flag_pitch, layout.flag_layer_stride()};
        return result;
    }
};

Image image(DirectRenderEngine& engine, uint32_t width, uint32_t height,
            rop::PixelFormat format = rop::PixelFormat::BGRA8Unorm)
{
    const auto metal = rop::to_metal(format);
    auto layout = tex::TextureLayout::create({.format = tex::metal_format_info(metal).format,
        .mode = tex::LayoutMode::ubwc, .width = width, .height = height});
    auto storage = engine.allocate(layout.size_bytes());
    return {std::move(storage), std::move(layout), format};
}

struct Imported {
    RenderBuffer buffer;
    uint32_t pitch;
};

Imported iosurface(DirectRenderEngine& engine, uint32_t width, uint32_t height)
{
    const uint32_t stride = (width * 4 + 63) & ~63u;
    NSDictionary* properties = @{
        (__bridge NSString*)kIOSurfaceWidth: @(width), (__bridge NSString*)kIOSurfaceHeight: @(height),
        (__bridge NSString*)kIOSurfacePixelFormat: @(present::kFourccBgra8),
        (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString*)kIOSurfaceBytesPerRow: @(stride),
    };
    auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface != nullptr, "create full-screen replay IOSurface");
    const bool locked = IOSurfaceLock(surface, 0, nullptr) == kIOReturnSuccess;
    auto owner = std::shared_ptr<const void>(surface, [locked](const void* value) {
        auto surface = (IOSurfaceRef)value;
        if (locked)
            IOSurfaceUnlock(surface, 0, nullptr);
        CFRelease(surface);
    });
    require(locked, "lock full-screen replay IOSurface");
    auto bytes = std::span(static_cast<std::byte*>(IOSurfaceGetBaseAddress(surface)), IOSurfaceGetAllocSize(surface));
    return {engine.import(bytes, std::move(owner), false, IOSurfaceGetID(surface)),
            uint32_t(IOSurfaceGetBytesPerRow(surface))};
}

struct Arena {
    RenderBuffer storage;
    size_t cursor;
    uint64_t seed = 0;

    BufferView take(uint64_t bytes)
    {
        if (!bytes)
            return {};
        require(bytes <= cursor, "argument arena underflow");
        cursor -= size_t(bytes);
        BufferView view{storage, cursor, size_t(bytes)};
        auto contents = storage.contents().subspan(cursor, size_t(bytes));
        std::memset(contents.data(), 0xa5, contents.size());
        // A bad heap alias or slot decode sees exactly the pad's float-shaped FAR.
        const uint64_t poison = UINT64_C(0x000101003f3f8000) ^ (seed++ << 32);
        std::memcpy(contents.data(), &poison, sizeof(poison));
        return view;
    }
};

Arena arena(DirectRenderEngine& engine, std::initializer_list<uint64_t> lengths)
{
    const size_t bytes = std::accumulate(lengths.begin(), lengths.end(), size_t(0));
    return {engine.allocate(bytes), bytes};
}

void bind_arena(RenderEncoder& encoder, Arena& a,
                uint64_t vs1, uint64_t vs2, uint64_t vs3,
                uint64_t fs1, uint64_t fs2, uint64_t fs6)
{
    encoder.vertex().buffers[1] = a.take(vs1);
    encoder.vertex().buffers[2] = a.take(vs2);
    encoder.vertex().buffers[3] = a.take(vs3);
    encoder.fragment().buffers[1] = a.take(fs1);
    encoder.fragment().buffers[2] = a.take(fs2);
    encoder.fragment().buffers[6] = a.take(fs6);
}

void draw(RenderEncoder& encoder, std::optional<rop::ScissorRect> scissor = std::nullopt)
{
    if (scissor)
        encoder.state().scissor = *scissor;
    encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
}

class Replay {
public:
    Replay()
        : transport(poisoned_transport()), engine(transport, {0x100000000, 0x40000000}),
          output(iosurface(engine, 3200, 2136)), source(image(engine, 3200, 2136)),
          fixed_target(image(engine, 1722, 180, rop::PixelFormat::RGBA16Float))
    {
        const std::array<std::pair<uint32_t, uint32_t>, 5> sizes{{
            {960, 192}, {480, 96}, {240, 48}, {120, 24}, {60, 12},
        }};
        chain.reserve(sizes.size());
        for (const auto [width, height] : sizes)
            chain.push_back(image(engine, width, height));
        const auto bytes = library.air();
        glass = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Glass, 80, true));
        fixed80 = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Fixed, 80, true));
        fixed115 = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Fixed, 115));
        fixed115_blend = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Fixed, 115, true));
        downsample = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Downsample, 80));
        require(glass.resources(gfx::Program::Fragment).size() == 6 &&
                downsample.resources(gfx::Program::Fragment).size() == 2 &&
                fixed80.program(gfx::Program::Fragment).bindless == false,
                "real shader reflection changed the expected descriptor layouts");
    }

    void frame()
    {
        static constexpr std::array<uint64_t, 5> vs1{154880, 154112, 153344, 152576, 151808};
        static constexpr std::array<uint64_t, 5> fs1{155392, 154624, 153856, 153088, 152320};
        static constexpr std::array<uint64_t, 5> fs_alt{155072, 154304, 153536, 152768, 152000};
        for (size_t i = 0; i < chain.size(); ++i) {
            RenderPass pass{.width = chain[i].layout.spec().width, .height = chain[i].layout.spec().height,
                            .mode = Mode::Sysmem};
            pass.colors[0] = chain[i].attachment();
            RenderEncoder encoder(pass);
            encoder.set_pipeline(downsample);
            Arena a = arena(engine, {vs1[i], vs1[i] + 64, vs1[i] + 128, fs1[i], fs_alt[i]});
            bind_arena(encoder, a, vs1[i], vs1[i] + 64, vs1[i] + 128, fs1[i],
                       i ? 0 : fs_alt[i], i ? fs_alt[i] : 0);
            encoder.fragment().textures[3] = i ? chain[i - 1].sampled() : source.sampled();
            draw(encoder);
            submit(encoder);
        }

        static constexpr std::array<uint64_t, 9> fixed_vs{
            151104, 149952, 148800, 147648, 146496, 145344, 144192, 143040, 141888};
        static constexpr std::array<uint64_t, 9> fixed_fs{
            151552, 150272, 149120, 147968, 146816, 145664, 144512, 143360, 142208};
        {
            RenderPass pass{.width = 1722, .height = 180, .mode = Mode::Sysmem};
            pass.colors[0] = fixed_target.attachment();
            RenderEncoder encoder(pass);
            for (size_t i = 0; i < 9; ++i) {
                encoder.set_pipeline(i >= 2 && i <= 5 ? fixed115_blend : fixed115);
                Arena a = arena(engine, {fixed_vs[i], 151168, 151232, fixed_fs[i]});
                bind_arena(encoder, a, fixed_vs[i], 151168, 151232, fixed_fs[i], 0, 0);
                draw(encoder);
            }
            submit(encoder);
        }

        RenderPass pass{.width = 3200, .height = 2136, .mode = Mode::Sysmem, .latency_sensitive = true};
        pass.colors[0] = Attachment{.format = rop::PixelFormat::BGRA8Unorm,
            .load = tiler::LoadAction::Load, .store = tiler::StoreAction::Store,
            .backing = {.storage = {output.buffer}, .row_pitch = output.pitch}};
        RenderEncoder encoder(pass);
        auto glass9 = engine.allocate(213888);
        std::memset(glass9.contents().data(), 0xa5, glass9.contents().size());
        const std::array<std::array<uint64_t, 6>, 2> lengths{{
            {141056, 141120, 141184, 141632, 141312, 141248},
            {140736, 141120, 140800, 141632, 141312, 141248},
        }};
        const std::array scissors{
            rop::ScissorRect{839, 322, 295, 137}, rop::ScissorRect{1378, 322, 1142, 137}};
        for (size_t i = 0; i < 2; ++i) {
            const auto& n = lengths[i];
            encoder.set_pipeline(glass);
            Arena a = arena(engine, {n[0], n[1], n[2], n[3], n[4], n[5]});
            bind_arena(encoder, a, n[0], n[1], n[2], n[3], n[4], n[5]);
            encoder.fragment().buffers[9] = {glass9};
            encoder.fragment().textures[3] = source.sampled();
            encoder.fragment().textures[4] = chain.back().sampled();
            draw(encoder, scissors[i]);
        }
        encoder.set_pipeline(fixed80);
        Arena a = arena(engine, {140096, 141120, 140160, 140480, 141312, 141248});
        bind_arena(encoder, a, 140096, 141120, 140160, 140480, 141312, 141248);
        encoder.fragment().buffers[9] = {glass9};
        draw(encoder, rop::ScissorRect{2178, 338, 326, 72});
        submit(encoder);
    }

    void run()
    {
        const auto dir = std::filesystem::temp_directory_path() /
                         ("piano-glass-replay-" + std::to_string(getpid()));
        std::filesystem::create_directories(dir);
        const auto trigger = dir / "trigger";
        const auto output_path = dir / "trace.txt";
        {
            std::ofstream file(trigger, std::ios::binary | std::ios::trunc);
            file << "frames=21\nmatch=_\ndescriptors=1\n";
        }
        engine.trace().set_trigger_path(trigger);
        engine.trace().set_output_path(output_path);
        require(engine.trace().check() && engine.trace().capturing(), "arm real replay descriptor checker");
        for (unsigned i = 0; i < 3; ++i)
            frame();
        require(!engine.trace().capturing(), "21 captured submits close the replay trace");
        const auto stats = transport->stats();
        require(stats.draws == 51 && stats.submitted == 21 && stats.retired == 21,
                "17 real draws per frame and 21 retired passes");
        std::ifstream file(output_path, std::ios::binary);
        const std::string trace{std::istreambuf_iterator<char>(file), {}};
        require(trace.find("fs=glass_background_cr_lph") != std::string::npos &&
                trace.find("fs=variable_blur_downsample_frag_lph") != std::string::npos &&
                trace.find("fs=fixed_frag_lph_cpf") != std::string::npos,
                "trace proves all six real functions reached the render engine");
        require(trace.find("descriptor-read") != std::string::npos &&
                trace.find("stage=fs heap slot=4") != std::string::npos,
                "the five-slot real glass descriptor heap was read back at submit");
        const auto occurrences = [&](std::string_view needle) {
            size_t count = 0, at = 0;
            while ((at = trace.find(needle, at)) != std::string::npos) {
                ++count;
                at += needle.size();
            }
            return count;
        };
        require(occurrences(" bytes=320 data=") == 6 && occurrences("stage=fs heap slot=4") == 6,
                "both real glass draws emit five descriptors in every replayed frame");
        std::filesystem::remove(trigger);
        std::filesystem::remove(output_path);
        std::filesystem::remove(dir);
        std::cout << "Real QuartzCore replay: six functions, 17 draws/frame x3, "
                  << "21 descriptor-checked submissions, poisoned upload arenas\n";
    }

private:
    static std::shared_ptr<test::GraphicsMock> poisoned_transport()
    {
        piano::a830::detail::MockOptions options;
        options.poison_on_reuse = true;
        return std::make_shared<test::GraphicsMock>(true, std::move(options));
    }

    void submit(const RenderEncoder& encoder)
    {
        const auto commands = engine.encode(encoder);
        require(!commands.streams().empty() && engine.submit(commands), "submit real replay pass");
    }

    RealLibrary library = read_real_library();
    std::shared_ptr<test::GraphicsMock> transport;
    DirectRenderEngine engine;
    Imported output;
    Image source, fixed_target;
    std::vector<Image> chain;
    RenderPipeline glass, fixed80, fixed115, fixed115_blend, downsample;
};

} // namespace

void glass_replay()
{
    Replay replay;
    replay.run();
}
