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
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <numeric>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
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
            encoder.set_texture(RenderStage::Fragment, 3, i ? chain[i - 1].sampled() : source.sampled());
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
            encoder.set_texture(RenderStage::Fragment, 3, source.sampled());
            encoder.set_texture(RenderStage::Fragment, 4, chain.back().sampled());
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

// --- Asynchronous replay helpers and S54 DirectHeapRanges/DirectHeapLease mirror ---

std::vector<uint8_t> reflected_descriptor_kinds(const RenderPipeline& pipe, gfx::Program stage)
{
    std::vector<uint8_t> kinds;
    for (const auto& res : pipe.resources(stage)) {
        size_t slot = res.heap_index;
        if (res.kind == GFX_TEXTURE || res.kind == GFX_COMBINED) {
            if (slot >= kinds.size())
                kinds.resize(slot + 1);
            kinds[slot] = 1;
            ++slot;
        }
        if (res.kind == GFX_SAMPLER || res.kind == GFX_COMBINED) {
            if (slot >= kinds.size())
                kinds.resize(slot + 1);
            kinds[slot] = 3;
        }
    }
    return kinds;
}

bool has_violation(const std::vector<test::RetireViolation>& list,
                   std::string_view kind, std::string_view reason)
{
    return std::ranges::any_of(list, [&](const test::RetireViolation& v) {
        return (kind.empty() || v.kind == kind) && (reason.empty() || v.reason == reason);
    });
}

// Mirrors QuartzCore's 256 KiB per-frame shared argument arena from rep5/trace-file.txt,
// where each draw binds {buffer, arena_bytes - remaining, remaining} sharing the same end.
struct FrameArena {
    static constexpr uint64_t kBytes = 256u * 1024u;
    RenderBuffer storage;
    uint64_t seed = 0;

    void reset_poison(uint64_t frame_tag)
    {
        auto bytes = storage.contents();
        std::memset(bytes.data(), 0xa5, bytes.size());
        seed = frame_tag << 16;
        // Stamp the whole arena with pad-shaped FAR qwords at 64-byte boundaries
        // so any reuse/overwrite race changes visible bytes immediately.
        for (size_t off = 0; off + sizeof(uint64_t) <= bytes.size(); off += 64) {
            const uint64_t poison = UINT64_C(0x000101003f3f8000) ^ (seed++ << 32);
            std::memcpy(bytes.data() + off, &poison, sizeof(poison));
        }
    }

    BufferView slice_remaining(uint64_t remaining) const
    {
        if (!remaining)
            return {};
        require(remaining <= storage.size(), "frame arena slice exceeds capacity");
        return {storage, storage.size() - remaining, remaining};
    }
};

// Faithful mirror of DirectHeapRanges + DirectHeapLease (DirectDevice.inc:102-139, 233-263)
// and NAMDirectResource -dealloc / -makeAliasable (DirectMetal.inc:666-673, 746-757) as
// shipped on claude/next with commit 36ee920bd + 13c2611f9.
struct SimHeapRanges {
    using Ranges = std::multimap<uint64_t, uint64_t>;
    Ranges ranges;
    uint64_t used = 0;

    template<class Visit>
    void visit_free(uint64_t size, uint64_t alignment, Visit visit) const
    {
        uint64_t end = 0;
        for (const auto& [start, length] : ranges) {
            const uint64_t padding = (uint64_t(0) - end) & (alignment - 1);
            if (start > end && padding < start - end && visit(end + padding, start - end - padding))
                return;
            end = std::max(end, start + length);
        }
        const uint64_t padding = (uint64_t(0) - end) & (alignment - 1);
        if (padding < size - end)
            visit(end + padding, size - end - padding);
    }
};

struct SimHeapLease {
    std::shared_ptr<SimHeapRanges> owner;
    std::optional<SimHeapRanges::Ranges::iterator> entry;
    std::shared_ptr<test::GraphicsMock> mock;
    uint64_t reservation_id = 0;

    ~SimHeapLease() { release("DirectDevice.inc:127 ~DirectHeapLease"); }

    void release(std::string_view site)
    {
        if (!owner)
            return;
        if (entry) {
            owner->used -= (*entry)->second;
            owner->ranges.erase(*entry);
            entry.reset();
            if (mock && reservation_id)
                mock->release_heap_reservation(reservation_id, std::string(site));
        }
    }
};

struct SimHeapResource {
    RenderBuffer backing;
    std::shared_ptr<SimHeapLease> lease;
    bool aliasable = false;

    // Exact 36ee920bd NAMDirectResource -dealloc (DirectMetal.inc:666-673):
    // synchronously releases the heap range even if Commands::suballocations
    // still holds a shared_ptr<DirectHeapLease>.
    ~SimHeapResource()
    {
        if (lease)
            lease->release("DirectMetal.inc:671 dealloc -> DirectDevice.inc:128 DirectHeapLease::release");
    }

    // Exact 36ee920bd NAMDirectResource -makeAliasable (DirectMetal.inc:746-757):
    // synchronously releases the heap range without waiting for GPU completion.
    void make_aliasable_immediate()
    {
        if (lease) {
            lease->release("DirectMetal.inc:752 makeAliasable -> DirectDevice.inc:128 DirectHeapLease::release");
            lease.reset();
            aliasable = true;
        }
    }
};

struct SimAutomaticHeap {
    RenderBuffer backing;
    std::shared_ptr<SimHeapRanges> ranges = std::make_shared<SimHeapRanges>();
    std::shared_ptr<test::GraphicsMock> mock;

    std::shared_ptr<SimHeapResource> suballocate(uint64_t length, uint64_t align, std::string owner_label)
    {
        const uint64_t aligned = (length + align - 1) & ~(align - 1);
        std::optional<uint64_t> placement;
        ranges->visit_free(backing.size(), align, [&](uint64_t start, uint64_t avail) {
            if (avail < aligned)
                return false;
            placement = start;
            return true;
        });
        if (!placement)
            return {};
        auto lease = std::make_shared<SimHeapLease>();
        lease->owner = ranges;
        lease->entry = ranges->ranges.emplace(*placement, aligned);
        ranges->used += aligned;
        lease->mock = mock;
        lease->reservation_id = mock->track_heap_reservation(backing.gpu_address() + *placement, aligned,
                                                             std::move(owner_label));
        auto res = std::make_shared<SimHeapResource>();
        res->lease = lease;
        res->backing = backing.suballocate(*placement, aligned, std::move(lease));
        return res;
    }
};

struct SimHeapImage {
    std::shared_ptr<SimHeapResource> resource;
    tex::TextureLayout layout;
    rop::PixelFormat format = rop::PixelFormat::Invalid;

    SampledTexture sampled() const { return {{resource->backing}, layout, {}}; }
    Attachment attachment(tiler::LoadAction load = tiler::LoadAction::Clear) const
    {
        const auto& mip = layout.mips().front();
        return {.format = format, .load = load, .store = tiler::StoreAction::Store,
                .backing = {.storage = {resource->backing, mip.offset, mip.slice_bytes},
                            .row_pitch = mip.row_pitch, .layer_stride = layout.layer_stride(0),
                            .tiled = mip.mode != tex::LayoutMode::linear}};
    }
};

class AsyncGlassReplay {
public:
    AsyncGlassReplay()
        : transport(make_transport()), engine(transport, {0x100000000, 0x40000000}),
          source(image(engine, 3200, 2136)),
          fixed_target(image(engine, 1722, 180, rop::PixelFormat::RGBA16Float)),
          glass9(engine.allocate(256u * 1024u))
    {
        std::memset(source.storage.contents().data(), 0x2a, source.storage.size());
        std::memset(glass9.contents().data(), 0xa5, glass9.size());
        for (size_t i = 0; i < 3; ++i) {
            outputs.push_back(iosurface(engine, 3200, 2136));
            arenas.push_back({engine.allocate(FrameArena::kBytes), 0});
        }
        const std::array<std::pair<uint32_t, uint32_t>, 5> sizes{{
            {960, 192}, {480, 96}, {240, 48}, {120, 24}, {60, 12},
        }};
        for (const auto [width, height] : sizes)
            chain.push_back(image(engine, width, height));
        const auto bytes = library.air();
        glass = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Glass, 80, true));
        fixed80 = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Fixed, 80, true));
        fixed115 = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Fixed, 115));
        fixed115_blend = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Fixed, 115, true));
        downsample = engine.create_render_pipeline(pipeline(bytes, ShaderPair::Downsample, 80));

        downsample_kinds = reflected_descriptor_kinds(downsample, gfx::Program::Fragment);
        glass_kinds = reflected_descriptor_kinds(glass, gfx::Program::Fragment);
        require(downsample_kinds.size() == 2 && glass_kinds.size() == 5,
                "reflected real QuartzCore fragment descriptor slot counts");
    }

    struct InFlightPass {
        uint32_t fence = 0;
        RenderCommands commands;
        std::vector<std::shared_ptr<SimHeapResource>> retained_refs;
        std::vector<std::shared_ptr<SimHeapLease>> deferred_alias_leases;
    };

    struct FrameTargets {
        const SampledTexture* source_tex = nullptr;
        std::array<std::optional<SampledTexture>, 5> chain_sampled;
        std::array<Attachment, 5> chain_att;
        Attachment fixed_att;
        const Imported* output_surface = nullptr;
        FrameArena* arena = nullptr;
        std::vector<std::shared_ptr<SimHeapResource>> retained;
        std::vector<std::shared_ptr<SimHeapLease>> deferred_alias;
    };

    void bind_frame_arena(RenderEncoder& encoder, const FrameArena& a,
                          uint64_t vs1, uint64_t vs2, uint64_t vs3,
                          uint64_t fs1, uint64_t fs2, uint64_t fs6) const
    {
        encoder.vertex().buffers[1] = a.slice_remaining(vs1);
        encoder.vertex().buffers[2] = a.slice_remaining(vs2);
        encoder.vertex().buffers[3] = a.slice_remaining(vs3);
        encoder.fragment().buffers[1] = a.slice_remaining(fs1);
        encoder.fragment().buffers[2] = a.slice_remaining(fs2);
        encoder.fragment().buffers[6] = a.slice_remaining(fs6);
    }

    std::vector<std::pair<RenderCommands, std::vector<piano::a830::detail::MockLayout>>>
    encode_frame_passes(const FrameTargets& t, uint32_t frame_index)
    {
        static constexpr std::array<uint32_t, 5> widths{960, 480, 240, 120, 60};
        static constexpr std::array<uint32_t, 5> heights{192, 96, 48, 24, 12};
        static constexpr std::array<uint64_t, 5> vs1{154880, 154112, 153344, 152576, 151808};
        static constexpr std::array<uint64_t, 5> fs1{155392, 154624, 153856, 153088, 152320};
        static constexpr std::array<uint64_t, 5> fs_alt{155072, 154304, 153536, 152768, 152000};

        std::vector<std::pair<RenderCommands, std::vector<piano::a830::detail::MockLayout>>> passes;
        passes.reserve(7);

        for (size_t i = 0; i < 5; ++i) {
            RenderPass pass{.width = widths[i], .height = heights[i], .mode = Mode::Sysmem};
            pass.colors[0] = t.chain_att[i];
            RenderEncoder encoder(pass);
            encoder.set_pipeline(downsample);
            bind_frame_arena(encoder, *t.arena, vs1[i], vs1[i] + 64, vs1[i] + 128, fs1[i],
                             i ? 0 : fs_alt[i], i ? fs_alt[i] : 0);
            encoder.set_texture(RenderStage::Fragment, 3, i ? *t.chain_sampled[i - 1] : *t.source_tex);
            draw(encoder);
            piano::a830::detail::MockLayout ds_layout;
            ds_layout.key = {0, 0, 0, piano::a830::detail::MockStage::fragment, 1, 1};
            ds_layout.sentinel = false;
            ds_layout.kinds = downsample_kinds;
            passes.emplace_back(engine.encode(encoder), std::vector{ds_layout});
        }

        static constexpr std::array<uint64_t, 9> fixed_vs{
            151104, 149952, 148800, 147648, 146496, 145344, 144192, 143040, 141888};
        static constexpr std::array<uint64_t, 9> fixed_fs{
            151552, 150272, 149120, 147968, 146816, 145664, 144512, 143360, 142208};
        {
            RenderPass pass{.width = 1722, .height = 180, .mode = Mode::Sysmem};
            pass.colors[0] = t.fixed_att;
            RenderEncoder encoder(pass);
            for (size_t i = 0; i < 9; ++i) {
                encoder.set_pipeline(i >= 2 && i <= 5 ? fixed115_blend : fixed115);
                bind_frame_arena(encoder, *t.arena, fixed_vs[i], 151168, 151232, fixed_fs[i], 0, 0);
                draw(encoder);
            }
            passes.emplace_back(engine.encode(encoder), std::vector<piano::a830::detail::MockLayout>{});
        }

        {
            RenderPass pass{.width = 3200, .height = 2136, .mode = Mode::Sysmem, .latency_sensitive = true};
            pass.colors[0] = Attachment{.format = rop::PixelFormat::BGRA8Unorm,
                .load = tiler::LoadAction::Load, .store = tiler::StoreAction::Store,
                .backing = {.storage = {t.output_surface->buffer}, .row_pitch = t.output_surface->pitch}};
            RenderEncoder encoder(pass);
            const uint64_t glass9_offset = (uint64_t(frame_index) * 64u) % (glass9.size() - 213888u);
            const BufferView glass9_view{glass9, glass9_offset, 213888};
            const std::array<std::array<uint64_t, 6>, 2> lengths{{
                {141056, 141120, 141184, 141632, 141312, 141248},
                {140736, 141120, 140800, 141632, 141312, 141248},
            }};
            const std::array scissors{
                rop::ScissorRect{839, 322, 295, 137}, rop::ScissorRect{1378, 322, 1142, 137}};
            for (size_t i = 0; i < 2; ++i) {
                const auto& n = lengths[i];
                encoder.set_pipeline(glass);
                bind_frame_arena(encoder, *t.arena, n[0], n[1], n[2], n[3], n[4], n[5]);
                encoder.fragment().buffers[9] = glass9_view;
                encoder.set_texture(RenderStage::Fragment, 3, *t.source_tex);
                encoder.set_texture(RenderStage::Fragment, 4, *t.chain_sampled[4]);
                draw(encoder, scissors[i]);
            }
            encoder.set_pipeline(fixed80);
            bind_frame_arena(encoder, *t.arena, 140096, 141120, 140160, 140480, 141312, 141248);
            encoder.fragment().buffers[9] = glass9_view;
            draw(encoder, rop::ScissorRect{2178, 338, 326, 72});

            std::vector<piano::a830::detail::MockLayout> layouts;
            for (uint32_t bind = 0; bind < 2; ++bind) {
                piano::a830::detail::MockLayout gl;
                gl.key = {0, 0, bind, piano::a830::detail::MockStage::fragment, 1, 1};
                gl.sentinel = false;
                gl.kinds = glass_kinds;
                layouts.push_back(std::move(gl));
            }
            passes.emplace_back(engine.encode(encoder), std::move(layouts));
        }
        return passes;
    }

    uint32_t submit_with_layouts(const RenderCommands& commands,
                                 std::vector<piano::a830::detail::MockLayout> layouts)
    {
        next_layouts = std::move(layouts);
        const uint64_t fence = engine.submit(commands);
        require(fence != 0, "async replay pass submit returned nonzero fence");
        return uint32_t(fence);
    }

    void retire_passes(std::deque<InFlightPass>& queue, size_t count,
                       std::vector<test::RetireViolation>& violations)
    {
        for (size_t i = 0; i < count; ++i) {
            require(!queue.empty(), "retire_passes queue non-empty");
            auto pass = std::move(queue.front());
            queue.pop_front();
            require(transport->retire_fence(pass.fence, &violations), "retire deferred pass fence");
            // Matches finishExecutionAt: releasing retained ObjC refs after GPU completion.
            for (auto& lease : pass.deferred_alias_leases)
                lease->release("control:post-retire-makeAliasable");
            pass.retained_refs.clear();
        }
    }

    // Scenario A: Pure DirectRenderEngine async pipeline (N=14 = 2 full frames in flight
    // across 4 frames = 28 passes, 68 real draws, 3-deep arena & IOSurface rings).
    void run_pure_engine_async()
    {
        transport->clear_violations();
        transport->set_deferred_retire(14);
        std::deque<InFlightPass> in_flight;
        size_t peak_in_flight = 0;
        std::vector<test::RetireViolation> violations;
        const auto sampled_source = source.sampled();

        for (uint32_t frame = 0; frame < 4; ++frame) {
            // Retire frame (f - 2) before recycling its 3-deep arena/IOSurface slot.
            if (frame >= 2)
                retire_passes(in_flight, 7, violations);
            auto& frame_arena = arenas[frame % 3];
            frame_arena.reset_poison(frame + 1);
            FrameTargets targets;
            targets.source_tex = &sampled_source;
            for (size_t i = 0; i < 5; ++i) {
                targets.chain_sampled[i] = chain[i].sampled();
                targets.chain_att[i] = chain[i].attachment();
            }
            targets.fixed_att = fixed_target.attachment();
            targets.output_surface = &outputs[frame % 3];
            targets.arena = &frame_arena;

            auto passes = encode_frame_passes(targets, frame);
            for (auto& [cmds, layouts] : passes) {
                const uint32_t fence = submit_with_layouts(cmds, std::move(layouts));
                in_flight.push_back({fence, std::move(cmds), {}, {}});
                peak_in_flight = std::max(peak_in_flight, transport->in_flight_count());
            }
        }
        retire_passes(in_flight, in_flight.size(), violations);
        require(peak_in_flight == 14 && transport->in_flight_count() == 0 && violations.empty(),
                "pure DirectRenderEngine 4-frame async replay (peak 14 in flight) has zero retire violations");
    }

    // Scenario B: True multi-threaded held-fence concurrency on real DirectRenderEngine::submit.
    void run_concurrent_held_fence()
    {
        transport->clear_violations();
        transport->set_deferred_retire(0);
        transport->set_hold_fences(true);
        const auto sampled_source = source.sampled();

        auto make_targets = [&](uint32_t slot) {
            arenas[slot].reset_poison(100 + slot);
            FrameTargets t;
            t.source_tex = &sampled_source;
            for (size_t i = 0; i < 5; ++i) {
                t.chain_sampled[i] = chain[i].sampled();
                t.chain_att[i] = chain[i].attachment();
            }
            t.fixed_att = fixed_target.attachment();
            t.output_surface = &outputs[slot];
            t.arena = &arenas[slot];
            return t;
        };

        auto frame0 = encode_frame_passes(make_targets(0), 0);
        auto& glass_pass = frame0.back();
        std::string worker_error;
        uint32_t submitted_fence = 0;
        std::thread worker([&] {
            try {
                submitted_fence = submit_with_layouts(glass_pass.first, std::move(glass_pass.second));
            } catch (const std::exception& e) {
                worker_error = e.what();
            }
        });
        require(transport->wait_for_held_fence(5000), "real glass pass reached held WaitFence");
        // While Thread A is blocked inside WaitFence on the 3200x2136 glass pass,
        // Thread B encodes all 7 passes of Frame 1 on the same DirectRenderEngine.
        auto frame1 = encode_frame_passes(make_targets(1), 1);
        transport->release_next_fence();
        worker.join();
        transport->set_hold_fences(false);
        require(worker_error.empty() && submitted_fence != 0 && transport->violations().empty(),
                "concurrent real Liquid Glass encode during held DirectRenderEngine::submit has zero violations");
        // Submit and retire Frame 1 cleanly too.
        for (auto& [cmds, layouts] : frame1)
            submit_with_layouts(cmds, std::move(layouts));
        require(transport->violations().empty(), "follow-up real Liquid Glass frame retires cleanly");
    }

    enum class HeapMode { RetainedNoAlias, RetainedMakeAliasable, RetainedMakeAliasableDeferred, UnretainedDrop };

    // Scenarios C, D, E: S54 c179/direct automatic MTLHeap lifecycle (36ee920bd + 13c2611f9).
    std::vector<test::RetireViolation> run_s54_heap_model(HeapMode mode)
    {
        transport->clear_violations();
        transport->untrack_heap_reservations();
        transport->set_deferred_retire(14);

        // Size automatic heaps tight enough to force immediate slot reuse across frames
        // whenever DirectHeapLease::release() fires (mirroring real WindowServer heap reuse).
        const std::array<std::pair<uint32_t, uint32_t>, 5> sizes{{
            {960, 192}, {480, 96}, {240, 48}, {120, 24}, {60, 12},
        }};
        std::vector<tex::TextureLayout> chain_layouts;
        uint64_t chain_bytes = 0;
        for (const auto [w, h] : sizes) {
            auto layout = tex::TextureLayout::create({.format = tex::Format::bgra8_unorm,
                .mode = tex::LayoutMode::linear, .width = w, .height = h});
            chain_bytes += (layout.size_bytes() + 4095u) & ~uint64_t(4095u);
            chain_layouts.push_back(std::move(layout));
        }
        auto fixed_layout = tex::TextureLayout::create({.format = tex::Format::rgba16_float,
            .mode = tex::LayoutMode::linear, .width = 1722, .height = 180});
        const uint64_t fixed_bytes = (fixed_layout.size_bytes() + 4095u) & ~uint64_t(4095u);

        // In RetainedNoAlias / Deferred, size for 2 frames so Frame 1 can allocate without
        // aliasing Frame 0; in immediate-release modes (36ee920bd makeAliasable / unretained),
        // size for 1 frame so Frame 1 deterministically reuses Frame 0's freed heap ranges.
        const uint64_t factor = (mode == HeapMode::RetainedNoAlias ||
                                 mode == HeapMode::RetainedMakeAliasableDeferred) ? 2u : 1u;
        SimAutomaticHeap tex_heap{engine.allocate((chain_bytes + fixed_bytes) * factor),
                                  std::make_shared<SimHeapRanges>(), transport};
        SimAutomaticHeap arena_heap{engine.allocate(FrameArena::kBytes * factor),
                                    std::make_shared<SimHeapRanges>(), transport};

        const auto sampled_source = source.sampled();
        std::deque<InFlightPass> in_flight;
        std::vector<test::RetireViolation> violations;
        std::array<uint64_t, 5> frame0_chain_iova{};
        uint64_t frame0_arena_iova = 0;

        for (uint32_t frame = 0; frame < 3; ++frame) {
            if (frame >= 2)
                retire_passes(in_flight, 7, violations);
            std::vector<SimHeapImage> heap_chain;
            heap_chain.reserve(5);
            for (size_t i = 0; i < 5; ++i) {
                auto res = tex_heap.suballocate(chain_layouts[i].size_bytes(), 4096,
                                                "frame" + std::to_string(frame) + "_chain" + std::to_string(i));
                require(res != nullptr, "allocate downsample texture from automatic heap");
                if (frame == 0)
                    frame0_chain_iova[i] = res->backing.gpu_address();
                else if (frame == 1 && (mode == HeapMode::RetainedMakeAliasable || mode == HeapMode::UnretainedDrop))
                    require(res->backing.gpu_address() == frame0_chain_iova[i],
                            "S54 36ee920bd heap release aliased exact in-flight downsample texture IOVA");
                heap_chain.push_back({std::move(res), chain_layouts[i], rop::PixelFormat::BGRA8Unorm});
            }
            auto fixed_res = tex_heap.suballocate(fixed_layout.size_bytes(), 4096,
                                                  "frame" + std::to_string(frame) + "_fixed115");
            require(fixed_res != nullptr, "allocate format-115 target from automatic heap");
            SimHeapImage heap_fixed{std::move(fixed_res), fixed_layout, rop::PixelFormat::RGBA16Float};

            auto arena_res = arena_heap.suballocate(FrameArena::kBytes, 256,
                                                    "frame" + std::to_string(frame) + "_arena");
            require(arena_res != nullptr, "allocate shared argument arena from automatic heap");
            if (frame == 0)
                frame0_arena_iova = arena_res->backing.gpu_address();
            else if (frame == 1 && (mode == HeapMode::RetainedMakeAliasable || mode == HeapMode::UnretainedDrop))
                require(arena_res->backing.gpu_address() == frame0_arena_iova,
                        "S54 36ee920bd heap release aliased exact in-flight shared arena IOVA");
            FrameArena frame_arena{arena_res->backing, 0};
            frame_arena.reset_poison(200 + frame);

            FrameTargets targets;
            targets.source_tex = &sampled_source;
            for (size_t i = 0; i < 5; ++i) {
                targets.chain_sampled[i] = heap_chain[i].sampled();
                targets.chain_att[i] = heap_chain[i].attachment();
            }
            targets.fixed_att = heap_fixed.attachment();
            targets.output_surface = &outputs[frame % 3];
            targets.arena = &frame_arena;

            auto passes = encode_frame_passes(targets, frame);
            std::vector<std::shared_ptr<SimHeapResource>> frame_resources;
            for (auto& img : heap_chain)
                frame_resources.push_back(img.resource);
            frame_resources.push_back(heap_fixed.resource);
            frame_resources.push_back(arena_res);

            for (size_t p = 0; p < passes.size(); ++p) {
                const uint32_t fence = submit_with_layouts(passes[p].first, std::move(passes[p].second));
                InFlightPass entry{fence, std::move(passes[p].first), {}, {}};
                if (mode != HeapMode::UnretainedDrop && p + 1 == passes.size()) {
                    // 13c2611f9 retainedReferences=YES holds referenced resources until completion.
                    entry.retained_refs = frame_resources;
                    if (mode == HeapMode::RetainedMakeAliasableDeferred) {
                        for (auto& r : frame_resources)
                            entry.deferred_alias_leases.push_back(r->lease);
                    }
                }
                in_flight.push_back(std::move(entry));
            }

            if (mode == HeapMode::RetainedMakeAliasable) {
                // 36ee920bd: makeAliasable releases ranges immediately while Frame is in flight.
                for (auto& r : frame_resources)
                    r->make_aliasable_immediate();
            }
            // Local scope drops heap_chain, heap_fixed, arena_res, frame_resources.
            // In UnretainedDrop mode, ~SimHeapResource() runs immediately (36ee920bd -dealloc).
        }
        retire_passes(in_flight, in_flight.size(), violations);
        transport->untrack_heap_reservations();
        return violations;
    }

    // Scenario F: Early shared arena ring wrap + post-submit glass descriptor mutation.
    void run_arena_wrap_and_descriptor_mutation()
    {
        const auto sampled_source = source.sampled();
        transport->clear_violations();
        transport->set_deferred_retire(21);

        // F1: 2-deep shared arena ring with 3 frames in flight -> Frame 2 overwrites Frame 0.
        {
            std::deque<InFlightPass> in_flight;
            for (uint32_t frame = 0; frame < 3; ++frame) {
                auto& a = arenas[frame % 2]; // 2-deep ring for 3 in-flight frames!
                a.reset_poison(300 + frame);
                FrameTargets t;
                t.source_tex = &sampled_source;
                for (size_t i = 0; i < 5; ++i) {
                    t.chain_sampled[i] = chain[i].sampled();
                    t.chain_att[i] = chain[i].attachment();
                }
                t.fixed_att = fixed_target.attachment();
                t.output_surface = &outputs[frame % 3];
                t.arena = &a;
                auto passes = encode_frame_passes(t, frame);
                for (auto& [cmds, layouts] : passes)
                    in_flight.push_back({submit_with_layouts(cmds, std::move(layouts)), std::move(cmds), {}, {}});
            }
            std::vector<test::RetireViolation> violations;
            retire_passes(in_flight, in_flight.size(), violations);
            require(has_violation(violations, "ubo-buffer", "bytes-modified") &&
                    has_violation(violations, "vfd-buffer", "bytes-modified"),
                    "early shared arena ring wrap caught on in-flight real glass passes");
        }

        // F2: Post-submit overwrite of real glass_background_cr_lph set-1 descriptor slot 0
        // with exact pad FAR 0x000101003f3f8000.
        {
            arenas[0].reset_poison(400);
            FrameTargets t;
            t.source_tex = &sampled_source;
            for (size_t i = 0; i < 5; ++i) {
                t.chain_sampled[i] = chain[i].sampled();
                t.chain_att[i] = chain[i].attachment();
            }
            t.fixed_att = fixed_target.attachment();
            t.output_surface = &outputs[0];
            t.arena = &arenas[0];
            auto passes = encode_frame_passes(t, 0);
            auto& glass_pass = passes.back();
            const uint32_t fence = submit_with_layouts(glass_pass.first, std::move(glass_pass.second));
            const auto heap_iova = transport->in_flight_range_iova(fence, "descriptor-heap");
            require(heap_iova.has_value(), "real glass pass captured 320-byte fragment set-1 descriptor heap");
            const std::array<uint32_t, 2> bad_far{0x3f3f8000u, 0x00010100u};
            require(transport->write_live_iova_for_test(*heap_iova, std::as_bytes(std::span(bad_far))),
                    "corrupt live real glass descriptor heap slot 0 after submit");
            std::vector<test::RetireViolation> violations;
            require(transport->retire_fence(fence, &violations), "retire mutated real glass pass");
            require(has_violation(violations, "descriptor-heap", "bytes-modified") &&
                    has_violation(violations, "descriptor-slot", "descriptor-words-modified") &&
                    has_violation(violations, "descriptor-slot", "invalid-at-retire"),
                    "retire-time verifier catches post-submit overwrite of real glass_background_cr_lph descriptor");
        }
    }

    void run()
    {
        run_pure_engine_async();
        run_concurrent_held_fence();

        const auto retained_clean = run_s54_heap_model(HeapMode::RetainedNoAlias);
        require(retained_clean.empty(),
                "S54 retained automatic heap without makeAliasable has zero retire violations");

        const auto alias_race = run_s54_heap_model(HeapMode::RetainedMakeAliasable);
        require(has_violation(alias_race, "descriptor-texture-data", "heap-range-released") &&
                has_violation(alias_race, "descriptor-texture-data", "heap-range-reused") &&
                has_violation(alias_race, "ubo-buffer", "heap-range-released") &&
                has_violation(alias_race, "ubo-buffer", "heap-range-reused") &&
                has_violation(alias_race, "ubo-buffer", "bytes-modified"),
                "S54 36ee920bd makeAliasable reproduces post-submit heap-range aliasing and byte overwrite");

        const auto alias_control = run_s54_heap_model(HeapMode::RetainedMakeAliasableDeferred);
        require(alias_control.empty(),
                "control: deferring makeAliasable release until retirement yields zero violations");

        const auto unretained_race = run_s54_heap_model(HeapMode::UnretainedDrop);
        require(has_violation(unretained_race, "descriptor-texture-data", "heap-range-released") &&
                has_violation(unretained_race, "descriptor-texture-data", "heap-range-reused") &&
                has_violation(unretained_race, "ubo-buffer", "heap-range-released") &&
                has_violation(unretained_race, "ubo-buffer", "heap-range-reused") &&
                has_violation(unretained_race, "ubo-buffer", "bytes-modified"),
                "S54 36ee920bd unretained dealloc reproduces post-submit heap-range aliasing and byte overwrite");

        run_arena_wrap_and_descriptor_mutation();

        std::cout << "Async real QuartzCore replay: pure DirectRenderEngine (4 frames, peak 14 in flight) "
                  << "and held-fence concurrent encode 0 violations; S54 36ee920bd makeAliasable ("
                  << alias_race.size() << " violations) and unretained dealloc ("
                  << unretained_race.size() << " violations) reproduced post-submit heap-range aliasing "
                  << "and shared-arena overwrite; deferred-release control 0 violations\n";
    }

private:
    std::shared_ptr<test::GraphicsMock> make_transport()
    {
        piano::a830::detail::MockOptions options;
        options.poison_on_reuse = true;
        options.context = this;
        options.layout_for_attempt = [](void* ctx, uint64_t attempt) {
            auto* self = static_cast<AsyncGlassReplay*>(ctx);
            auto copy = self->next_layouts;
            for (auto& layout : copy)
                layout.key.submission = attempt;
            return copy;
        };
        return std::make_shared<test::GraphicsMock>(true, std::move(options));
    }

    RealLibrary library = read_real_library();
    std::vector<piano::a830::detail::MockLayout> next_layouts;
    std::shared_ptr<test::GraphicsMock> transport;
    DirectRenderEngine engine;
    Image source, fixed_target;
    RenderBuffer glass9;
    std::vector<Imported> outputs;
    std::vector<FrameArena> arenas;
    std::vector<Image> chain;
    RenderPipeline glass, fixed80, fixed115, fixed115_blend, downsample;
    std::vector<uint8_t> downsample_kinds, glass_kinds;
};

} // namespace

void glass_replay()
{
    Replay replay;
    replay.run();
}

void glass_async_replay()
{
    AsyncGlassReplay replay;
    replay.run();
}
