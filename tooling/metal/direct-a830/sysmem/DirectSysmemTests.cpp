// SPDX-License-Identifier: MIT
#include "DirectSysmemPass.hpp"
#include "../tex/DirectTextureDescriptors.hpp"

#include "AdrenoPM4.h"
#include "fd6_hw.h"
// This decoder uses the register indices, independently of the pack structs.
#undef __FD_DEPRECATED
#define __FD_DEPRECATED

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace sysmem = piano::a830::sysmem;
namespace tex = piano::a830::tex;
using namespace piano::a830::tiler;

namespace {

constexpr uint64_t va_limit = uint64_t{1} << 48;
constexpr uint64_t data_base = 0x123456000000;
constexpr uint64_t draw_base = 0x234567000000;
constexpr uint32_t br_only = 0x08000001, both_threads = 3;
constexpr uint32_t draw_value = 0x80706050;
constexpr uint32_t draw_initiator = DI_PT_TRILIST | (DI_SRC_SEL_AUTO_INDEX << 6);
constexpr uint32_t depth_id = 8, stencil_id = 9;
using Pixel = std::array<uint32_t, 4>;

unsigned checks = 0, mutations = 0, valid_streams = 0;
size_t validated_words = 0;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

void check(bool condition, std::string_view message)
{
    require(condition, message);
    ++checks;
}

struct BuiltPass : CommandStream {
    std::vector<uint32_t> words;
};

// The stream of a pass, empty when the builder refused it.
BuiltPass built(const Pass& pass, const Resources& resources)
{
    piano::a830::detail::HeapWords words;
    BuiltPass result{build(pass, resources, words), {}};
    if (result.error == decltype(result.error)::None)
        result.words = words.take();
    return result;
}

struct BuiltSysmem : sysmem::PassStream {
    std::vector<uint32_t> words;
};

// The stream of a pass, empty when the builder refused it.
BuiltSysmem built_sysmem(const Pass& pass, const sysmem::Resources& resources)
{
    piano::a830::detail::HeapWords words;
    BuiltSysmem result{sysmem::build(pass, resources, words), {}};
    if (result.error == decltype(result.error)::None)
        result.words = words.take();
    return result;
}

std::vector<AdrenoPM4Packet> decode(std::span<const uint32_t> words, bool count_words = false)
{
    std::vector<AdrenoPM4Packet> packets(words.size());
    size_t count = 0;
    require(AdrenoPM4Plan(words.data(), words.size(), packets.data(), packets.size(), &count) ==
                AdrenoPM4Success, "AdrenoPM4Plan rejected stream");
    packets.resize(count);
    size_t at = 0;
    for (const auto& packet : packets) {
        require(packet.header_word == at, "decoder did not account for every word");
        at += 1 + packet.payload_words;
    }
    require(at == words.size(), "decoder did not consume the stream");
    if (count_words) {
        ++valid_streams;
        validated_words += at;
    }
    return packets;
}

std::array<uint32_t, 5> draw_fixture()
{
    uint32_t header = 0;
    require(AdrenoPM4Type7(CP_DRAW_INDX_OFFSET, 4, &header) == AdrenoPM4Success,
            "invalid fixture header");
    return {header, draw_initiator, 1, 3, 0};
}

Rect render_area(const Pass& pass)
{
    return pass.render_area.value_or(Rect{0, 0, pass.width, pass.height});
}

const std::optional<Attachment>& attachment(const Pass& pass, uint32_t id)
{
    if (id < depth_id)
        return pass.colors[id];
    return id == depth_id ? pass.depth : pass.stencil;
}

struct Format {
    uint32_t cpp, rb;
    bool bgr = false;
};

Format encoding(piano::a830::tiler::Format format)
{
    using F = piano::a830::tiler::Format;
    switch (format) {
    case F::RGBA8: return {4, 0x30};
    case F::BGRA8: return {4, 0x30, true};
    case F::BGR10A2: return {4, 0x37, true};
    case F::RGBA16Float: return {8, 0x62};
    case F::RGBA32Float: return {16, 0x82};
    case F::Depth16: return {2, 0x15};
    case F::Depth24Stencil8: return {4, 0xa0};
    case F::Depth32Float: return {4, 0x4a};
    case F::Stencil8: return {1, 0x05};
    }
    throw std::runtime_error("unrecognized fixture format");
}

uint32_t xy(uint32_t x, uint32_t y)
{
    return x | (y << 16);
}

uint64_t u64(uint32_t low, uint32_t high)
{
    return low | (uint64_t(high) << 32);
}

// Linear buffers have their real row and layer padding. Tiled buffers use a
// logical pixel array. Compression flags track which layer was accessed,
// with each metadata address and stride checked against the supplied view.
class Image {
public:
    Image(const Pass& pass, const Surface& surface, uint32_t cpp)
        : pass(pass), surface(surface), cpp(cpp), metadata_written(pass.layers),
          bytes(surface.tiled ? pass.layers * pass.width * pass.height * cpp * pass.samples
                              : surface.range.bytes, 0xa5) {}

    void write(uint32_t layer, uint32_t x, uint32_t y, const Pixel& value)
    {
        for (uint32_t s = 0; s < pass.samples; ++s)
            std::memcpy(bytes.data() + offset(layer, x, y, s), value.data(), cpp);
    }

    Pixel read(uint32_t layer, uint32_t x, uint32_t y, uint32_t sample) const
    {
        Pixel value{};
        std::memcpy(value.data(), bytes.data() + offset(layer, x, y, sample), cpp);
        return value;
    }

    void write_metadata(uint32_t layer) { metadata_written.at(layer) = true; }
    bool metadata_touched(uint32_t layer) const { return metadata_written.at(layer); }

    void verify_linear_padding() const
    {
        if (surface.tiled)
            return;
        for (uint32_t layer = 0; layer < pass.layers; ++layer) {
            for (uint32_t row = 0; row < pass.height; ++row) {
                const auto end = layer * surface.layer_stride + (row + 1) * surface.row_pitch;
                const auto padding = surface.row_pitch - pass.width * cpp * pass.samples;
                require(std::all_of(bytes.begin() + end - padding, bytes.begin() + end,
                                    [](uint8_t byte) { return byte == 0xa5; }), "linear row padding overwritten");
            }
        }
    }

private:
    size_t offset(uint32_t layer, uint32_t x, uint32_t y, uint32_t sample) const
    {
        require(layer < pass.layers && x < pass.width && y < pass.height && sample < pass.samples,
                "pixel index outside view");
        const uint32_t byte_x = (x * pass.samples + sample) * cpp;
        const size_t at = surface.tiled ? ((layer * pass.height + y) * pass.width * pass.samples * cpp + byte_x)
                                        : (layer * surface.layer_stride + y * surface.row_pitch + byte_x);
        require(at + cpp <= bytes.size(), "pixel write outside allocation");
        return at;
    }

    const Pass& pass;
    Surface surface;
    uint32_t cpp;
    std::vector<bool> metadata_written;
    std::vector<uint8_t> bytes;
};

enum Control : uint32_t {
    Br = 0x100, Both, Predicate, Marker, SkipGlobal, SkipLocal, Wait, Ccu, Visibility, Mode, Draw, Cleanup, Blit,
};

bool resolves(StoreAction action)
{
    return action == StoreAction::MultisampleResolve || action == StoreAction::StoreAndMultisampleResolve;
}

class Simulator {
public:
    Simulator(const Pass& pass, const sysmem::Resources& resources, std::span<const uint32_t> draw)
        : pass(pass), resources(resources), draw(draw), area(render_area(pass)),
          sample_bits(uint32_t(std::countr_zero(pass.samples))), single(pass)
    {
        single.samples = 1;
        for (uint32_t id = 0; id <= stencil_id; ++id)
            if (const auto& att = attachment(pass, id)) {
                images[id].emplace(pass, att->backing, encoding(att->format).cpp);
                if (resolves(att->store))
                    resolved[id].emplace(single, att->resolve, encoding(att->format).cpp);
            }
    }

    void run(std::span<const uint32_t> words, bool count_words = false)
    {
        for (const auto& packet : decode(words, count_words)) {
            require(trace.empty() || trace.back() != Cleanup, "packet after resource cleanup");
            const auto payload = words.subspan(packet.header_word + 1, packet.payload_words);
            if (packet.type == 4) {
                for (uint32_t i = 0; i < payload.size(); ++i)
                    write_reg(packet.identifier + i, payload[i]);
            } else {
                execute(packet.identifier, payload, count_words);
            }
        }
        verify_trace();
        verify_render_state();
        verify_attachments();
        verify_pixels();
    }

    Pixel pixel(uint32_t id, uint32_t x, uint32_t y) const
    {
        return images.at(id)->read(0, x, y, 0);
    }

private:
    uint32_t reg(uint32_t address) const
    {
        const auto it = registers.find(address);
        require(it != registers.end(), "required register was never written");
        return it->second;
    }

    uint64_t reg64(uint32_t address) const { return u64(reg(address), reg(address + 1)); }

    const std::optional<sysmem::FlagSurface>& flag_surface(uint32_t id) const
    {
        return id < depth_id ? resources.color_flags[id] : resources.depth_flags;
    }

    uint64_t flag_stride(const sysmem::FlagSurface& meta, uint32_t cpp) const
    {
        if (meta.layer_stride)
            return meta.layer_stride;
        const uint32_t rows_per_block = cpp * pass.samples == 32 ? 2 : 4;
        const uint32_t rows = ((pass.height + rows_per_block * 16 - 1) / (rows_per_block * 16)) * 16;
        return (uint64_t(meta.row_pitch) * rows + 4095) & ~uint64_t{4095};
    }

    void verify_flags(uint32_t first, uint32_t id, uint32_t layer = 0) const
    {
        const auto& meta = flag_surface(id);
        const auto cpp = encoding(attachment(pass, id)->format).cpp;
        if (meta) {
            const auto stride = flag_stride(*meta, cpp);
            require(reg64(first) == meta->range.iova + stride * layer, "UBWC flags address mismatch");
            const uint32_t encoded = reg(first + 2);
            const uint32_t pitch_mask = id == depth_id && first != REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE
                ? 0x7f : 0x7ff;
            require((encoded & pitch_mask) * 64 == meta->row_pitch &&
                    (encoded >> 11) * 512 == stride, "UBWC pitch mismatch");
        } else {
            require(reg64(first) == 0 && !reg(first + 2), "stale UBWC state");
        }
    }

    bool compressed(uint32_t id) const
    {
        return id != stencil_id && flag_surface(id).has_value();
    }

    void verify_trace() const
    {
        std::vector<uint32_t> expected{Br, Predicate, Marker, SkipGlobal, SkipLocal,
            CCU_CLEAN_COLOR, CCU_CLEAN_DEPTH, CCU_INVALIDATE_COLOR, CCU_INVALIDATE_DEPTH,
            CACHE_CLEAN, CACHE_INVALIDATE7, Wait, Ccu, Both, Br, Visibility, Mode};
        unsigned clears = 0;
        for (uint32_t id = 0; id <= stencil_id; ++id)
            if (const auto& att = attachment(pass, id); att && att->load == LoadAction::Clear)
                clears += pass.layers;
        for (unsigned i = 0; i < clears; ++i)
            expected.insert(expected.end(), {CCU_RESOLVE, CCU_END_RESOLVE_GROUP});
        if (clears)
            expected.insert(expected.end(), {CCU_RESOLVE_CLEAN, Wait});
        if (!draw.empty())
            expected.push_back(Draw);
        // tu6_emit_sysmem_resolves: clean what the draws wrote, then one 2D
        // blit per resolved attachment and layer.
        unsigned blits = 0;
        bool depth_stencil = false;
        for (uint32_t id = 0; id <= stencil_id; ++id)
            if (const auto& att = attachment(pass, id); att && resolves(att->store)) {
                blits += pass.layers;
                depth_stencil |= id >= depth_id;
            }
        if (blits) {
            expected.push_back(CCU_CLEAN_COLOR);
            if (depth_stencil)
                expected.push_back(CCU_CLEAN_DEPTH);
            expected.insert(expected.end(), {CACHE_INVALIDATE7, Wait});
            expected.insert(expected.end(), blits, Blit);
            expected.push_back(CCU_RESOLVE_CLEAN);
        }
        expected.insert(expected.end(), {SkipGlobal, CCU_CLEAN_COLOR, CCU_CLEAN_DEPTH, CACHE_CLEAN, Wait, Cleanup});
        require(trace == expected, "cache, thread, clear, draw, or cleanup ordering");
    }

    void verify_render_state() const
    {
        require(reg(0x8812) == 0x3ff && reg(0x88e4) == 0, "Gen8 SYSMEM buffer/clear location");
        require(reg(REG_A8XX_GRAS_SC_BIN_CNTL) == 0x80008000 && reg(0x8800) == 0x80000000 &&
                reg(REG_A6XX_VFD_RENDER_MODE) == 0, "BR rendering or LRZ mode");
        const auto tl = xy(area.x, area.y), br = xy(area.x + area.width - 1, area.y + area.height - 1);
        require(reg(REG_A8XX_GRAS_SC_WINDOW_SCISSOR_TL) == tl && reg(REG_A8XX_GRAS_SC_WINDOW_SCISSOR_BR) == br &&
                reg(REG_A8XX_GRAS_A2D_SCISSOR_TL) == tl && reg(REG_A8XX_GRAS_A2D_SCISSOR_BR) == br, "window clip");
        for (const auto address : {REG_A6XX_RB_WINDOW_OFFSET, REG_A6XX_RB_RESOLVE_WINDOW_OFFSET,
                                   REG_A8XX_SP_WINDOW_OFFSET, REG_A6XX_TPL1_WINDOW_OFFSET,
                                   REG_A7XX_TPL1_A2D_WINDOW_OFFSET, REG_A8XX_TPL1_BIN_SIZE,
                                   REG_A8XX_TPL1_A2D_BIN_SIZE, REG_A8XX_SP_BIN_SIZE,
                                   REG_A8XX_RB_RESOLVE_CNTL_3, REG_A8XX_RB_DEPTH_GMEM_DIMENSION,
                                   REG_A8XX_RB_STENCIL_GMEM_DIMENSION, REG_A8XX_RB_RESOLVE_GMEM_DIMENSION,
                                   REG_A8XX_GRAS_BIN_FOVEAT, REG_A7XX_RB_BIN_FOVEAT,
                                   REG_A8XX_GRAS_LRZ_CNTL, REG_A6XX_RB_LRZ_CNTL})
            require(reg(address) == 0, "stale offset, tile dimension, foveation or LRZ");
        for (uint32_t i = 0; i < 8; ++i)
            require(reg(REG_A8XX_RB_MRT_GMEM_DIMENSION(i)) == 0, "stale MRT GMEM dimensions");
        require(reg(REG_A8XX_GRAS_CL_ARRAY_SIZE) + 1 == pass.layers, "layer count");
        for (const auto address : {REG_A6XX_TPL1_RAS_MSAA_CNTL, REG_A8XX_GRAS_SC_RAS_MSAA_CNTL,
                                   REG_A6XX_RB_RAS_MSAA_CNTL}) {
            require(reg(address) == sample_bits && reg(address + 1) == (pass.samples == 1 ? 4u : sample_bits),
                    "MSAA raster/destination state");
        }

        // Derive the end-anchored offsets from the documented per-CCU
        // capacities, independently of tiler::carve and the pack macros.
        const uint32_t end = resources.gmem_capacity & ~4095u;
        const uint32_t bv_pos = end - 6 * 32768;
        const uint32_t attr = bv_pos - 6 * 131072;
        const uint32_t pos = attr - 6 * 65536;
        const uint32_t color = pos - 6 * 131072;
        const uint32_t depth = color - 6 * 262144;
        require(reg(0x88e5) == ((depth / 4096) << 16 | (color / 4096)), "FULL CCU carve");
        require(reg(0x9314) == 131072 && reg(0x9315) == attr && reg(0x9b16) == 131072 &&
                reg(0x9316) == 65536 && reg(0x9317) == pos && reg(0x9b17) == 65536 &&
                reg(0x9318) == 32768 && reg(0x9319) == bv_pos && reg(0x9b18) == 32768,
                "VPC/PC carve");
    }

    void verify_attachments() const
    {
        for (uint32_t id = 0; id <= stencil_id; ++id) {
            const auto& att = attachment(pass, id);
            const auto& view = id == depth_id && !att ? pass.stencil : att;
            const auto surface = view ? view->backing : Surface{};
            const auto pitch = id < depth_id ? REG_A6XX_RB_MRT_PITCH(id) :
                               id == depth_id ? REG_A6XX_RB_DEPTH_BUFFER_PITCH : REG_A6XX_RB_STENCIL_BUFFER_PITCH;
            require(reg(pitch) * 64 == surface.row_pitch && uint64_t(reg(pitch + 1)) * 64 == surface.layer_stride &&
                    reg64(pitch + 2) == surface.range.iova && reg(pitch + 4) == 0, "render attachment address/pitch");
            if (id < depth_id) {
                const auto fmt = att ? encoding(att->format) : Format{0, 0xff};
                const uint32_t info = fmt.rb | (surface.tiled ? 3u << 8 : 0) |
                    (compressed(id) && att ? 1u << 11 : 0) | (fmt.bgr && !surface.tiled ? 1u << 13 : 0);
                require(reg(pitch - 1) == info && reg(REG_A6XX_SP_PS_MRT_REG(id)) == fmt.rb, "MRT format");
                if (att)
                    verify_flags(REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(id), id);
                else
                    require(reg64(REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(id)) == 0 &&
                            reg(REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(id) + 2) == 0, "inactive MRT flags");
            } else if (id == depth_id) {
                using F = piano::a830::tiler::Format;
                const uint32_t depth_format = !view ? 0u : view->format == F::Depth16 ? uint32_t(DEPTH6_16) :
                    view->format == F::Depth24Stencil8 ? uint32_t(DEPTH6_24_8) : uint32_t(DEPTH6_32);
                const auto info = view ? 0x60u | depth_format | (compressed(id) ? 0x80 : 0) : 0;
                require(reg(pitch - 1) == info && reg(REG_A8XX_GRAS_SU_DEPTH_BUFFER_INFO) == depth_format,
                        "depth attachment format");
                if (att)
                    verify_flags(REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, id);
                else
                    require(reg64(REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE) == 0 && !reg(REG_A6XX_RB_DEPTH_FLAG_BUFFER_PITCH),
                            "inactive depth flags");
            } else {
                require(reg(pitch - 1) == (att ? 0xdu : 0u), "S8 attachment format");
            }
        }
    }

    static Pixel swizzle(Pixel value, uint32_t format, bool swap)
    {
        if (swap && format == 0x30) {
            const auto rgba = value[0];
            value[0] = (rgba & 0xff00ff00) | ((rgba & 0xff) << 16) | ((rgba >> 16) & 0xff);
        }
        if (swap && format == 0x37) {
            const auto rgba = value[0];
            value[0] = (rgba & 0xc00ffc00) | ((rgba & 0x3ff) << 20) | ((rgba >> 20) & 0x3ff);
        }
        return value;
    }

    void clear()
    {
        require(!resolve_open && thread == br_only && trace.back() != Draw, "clear outside BR pass");
        require(reg(0x8812) == 0x3ff && reg(0x88e4) == 0, "clear outside SYSMEM");
        require(reg(REG_A6XX_RB_RESOLVE_CNTL_0) == 0 &&
                reg(REG_A6XX_RB_RESOLVE_GMEM_BUFFER_INFO) == sample_bits << 3 &&
                reg(REG_A6XX_RB_RESOLVE_GMEM_BUFFER_BASE) == 0, "generic clear state");

        const uint32_t operation = reg(REG_A6XX_RB_RESOLVE_OPERATION);
        const uint32_t id = (operation >> 12) & 0xf;
        require(id <= stencil_id && images[id].has_value(), "clear targets inactive attachment");
        require(operation == ((id << 12) | 0xf2u | (id >= depth_id ? 0xcu : 0)), "generic clear operation");
        const auto& att = *attachment(pass, id);
        require(att.load == LoadAction::Clear, "clear targets a loaded or discarded attachment");
        const auto format = encoding(att.format);
        const auto& surface = att.backing;
        const uint64_t base = reg64(REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE);
        require(base >= surface.range.iova && base < surface.range.iova + surface.range.bytes, "clear outside backing");
        const auto delta = base - surface.range.iova;
        const uint64_t layer = surface.layer_stride ? delta / surface.layer_stride : 0;
        require(layer < pass.layers && layer * surface.layer_stride == delta, "incorrect clear layer base");
        const uint32_t info = reg(REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO);
        const uint32_t swap = format.bgr && !surface.tiled;
        require(info == ((format.rb << 7) | (swap << 5) | (sample_bits << 3) |
                         (compressed(id) ? 4 : 0) | (surface.tiled ? 3 : 0)), "clear surface format");
        require(reg(REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_PITCH) * 64 == surface.row_pitch, "clear row pitch");
        if (id != stencil_id)
            verify_flags(REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE, id, uint32_t(layer));
        else
            require(reg64(REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE) == 0 &&
                    !reg(REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_PITCH), "stencil UBWC");

        const uint32_t tl = reg(REG_A6XX_RB_RESOLVE_CNTL_1), br = reg(REG_A6XX_RB_RESOLVE_CNTL_2);
        require(tl == xy(area.x, area.y) && br == xy(area.x + area.width - 1, area.y + area.height - 1),
                "clear scissor changed");
        Pixel packed;
        for (uint32_t i = 0; i < packed.size(); ++i)
            packed[i] = reg(REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0 + i);
        const auto value = swizzle(packed, (info >> 7) & 0xff, (info >> 5) & 1);
        for (uint32_t y = tl >> 16; y <= br >> 16; ++y)
            for (uint32_t x = tl & 0xffff; x <= (br & 0xffff); ++x)
                images[id]->write(uint32_t(layer), x, y, value);
        if (compressed(id))
            images[id]->write_metadata(uint32_t(layer));
        resolve_open = true;
    }

    void execute_draw(std::span<const uint32_t> payload, bool count_words)
    {
        require(payload.size() == 3 && thread == br_only && !resolve_open, "invalid draw IB call");
        require(!draw.empty() && u64(payload[0], payload[1]) == resources.draw_ib.iova &&
                payload[2] == draw.size(), "draw IB address/size");
        const auto commands = decode(draw, count_words);
        require(commands.size() == 1 && commands[0].type == 7 &&
                commands[0].identifier == CP_DRAW_INDX_OFFSET && commands[0].payload_words == 4 &&
                draw[1] == draw_initiator && draw[2] == 1 && draw[3] == 3 && draw[4] == 0, "unexpected draw command");
        verify_render_state();
        verify_attachments();
        // The fixture rasterizes one pixel per layer. Its depth and stencil
        // writes are disabled. This tests IB dispatch and in-place MRT writes.
        const auto origin = reg(REG_A8XX_GRAS_SC_WINDOW_SCISSOR_TL);
        for (uint32_t layer = 0; layer < pass.layers; ++layer) {
            for (uint32_t id = 0; id < pass.colors.size(); ++id) {
                if (!images[id])
                    continue;
                const uint32_t info = reg(REG_A6XX_RB_MRT_PITCH(id) - 1);
                const auto value = swizzle({draw_value + id}, info & 0xff, (info >> 13) & 1);
                images[id]->write(layer, origin & 0xffff, origin >> 16, value);
                if (info & (1u << 11))
                    images[id]->write_metadata(layer);
            }
        }
    }

    // The 2D engine reads every sample of the multisample backing and writes
    // the single-sample view. The fixture's samples of a pixel are equal, so
    // averaging and sample 0 give the same texel; the fields select which.
    void blit()
    {
        require(thread == br_only && !resolve_open, "resolve blit outside the BR pass");
        const uint64_t source = reg64(REG_A8XX_TPL1_A2D_SRC_TEXTURE_BASE);
        uint32_t id = 0;
        for (; id <= stencil_id; ++id) {
            const auto& att = attachment(pass, id);
            if (att && resolves(att->store) && source >= att->backing.range.iova &&
                source < att->backing.range.iova + att->backing.range.bytes)
                break;
        }
        require(id <= stencil_id, "resolve source is no resolved attachment's backing");
        const auto& att = *attachment(pass, id);
        const auto format = encoding(att.format);
        const auto& src = att.backing;
        const auto& dst = att.resolve;
        const uint64_t delta = source - src.range.iova;
        const uint32_t layer = uint32_t(src.layer_stride ? delta / src.layer_stride : 0);
        require(layer < pass.layers && layer * src.layer_stride == delta, "resolve source layer base");
        require(!done[id][layer], "one resolve per attachment layer");
        done[id][layer] = true;
        const bool integer = id >= depth_id;
        // Packed Z24S8 moves as 8:8:8:8, as FMT6_Z24_UNORM_S8_UINT_AS_R8G8B8A8 when compressed.
        const bool packed = att.format == piano::a830::tiler::Format::Depth24Stencil8;
        const auto& src_meta = id < stencil_id ? flag_surface(id) : std::nullopt;
        const uint32_t src_format = packed ? (src_meta ? FMT6_Z24_UNORM_S8_UINT_AS_R8G8B8A8 : FMT6_8_8_8_8_UNORM)
                                           : format.rb;
        const uint32_t dst_format = packed ? FMT6_8_8_8_8_UNORM : format.rb;
        const uint32_t src_info = reg(REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO);
        require(src.tiled && ((src_info & A6XX_TPL1_A2D_SRC_TEXTURE_INFO_TILE_MODE__MASK) >>
                              A6XX_TPL1_A2D_SRC_TEXTURE_INFO_TILE_MODE__SHIFT) == 3 &&
                ((src_info & A6XX_TPL1_A2D_SRC_TEXTURE_INFO_SAMPLES__MASK) >>
                 A6XX_TPL1_A2D_SRC_TEXTURE_INFO_SAMPLES__SHIFT) == sample_bits &&
                ((src_info & A6XX_TPL1_A2D_SRC_TEXTURE_INFO_COLOR_FORMAT__MASK) >>
                 A6XX_TPL1_A2D_SRC_TEXTURE_INFO_COLOR_FORMAT__SHIFT) == src_format &&
                bool(src_info & A6XX_TPL1_A2D_SRC_TEXTURE_INFO_FLAGS) == src_meta.has_value(),
                "resolve source is the tiled multisample backing");
        const uint64_t src_flags = src_meta ? src_meta->range.iova + flag_stride(*src_meta, format.cpp) * layer : 0;
        require(reg64(REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE) == src_flags &&
                reg(REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE + 2) == (src_meta ? src_meta->row_pitch / 64 : 0),
                "resolve source UBWC metadata");
        require(bool(src_info & A6XX_TPL1_A2D_SRC_TEXTURE_INFO_SAMPLES_AVERAGE) == !integer,
                "colour averages its samples, depth and stencil take sample 0");
        require(((reg(REG_A7XX_TPL1_A2D_SRC_TEXTURE_PITCH) & A7XX_TPL1_A2D_SRC_TEXTURE_PITCH_PITCH__MASK) >>
                 A7XX_TPL1_A2D_SRC_TEXTURE_PITCH_PITCH__SHIFT) == src.row_pitch, "resolve source pitch");
        require(reg64(REG_A6XX_RB_A2D_DEST_BUFFER_BASE) == dst.range.iova + dst.layer_stride * layer &&
                reg(REG_A6XX_RB_A2D_DEST_BUFFER_PITCH) * 64 == dst.row_pitch, "resolve destination layer and pitch");
        require(reg64(REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE) == 0, "resolve destination UBWC");
        const uint32_t dst_info = reg(REG_A6XX_RB_A2D_DEST_BUFFER_INFO);
        const uint32_t dst_swap = format.bgr && !dst.tiled;
        require((dst_info & 0xff) == dst_format &&
                ((dst_info >> 8) & 3) == (dst.tiled ? 3u : 0u) && ((dst_info >> 10) & 3) == dst_swap,
                "resolve destination format");
        const uint32_t tl = reg(REG_A8XX_GRAS_A2D_DEST_TL), br = reg(REG_A8XX_GRAS_A2D_DEST_BR);
        require(tl == xy(area.x, area.y) && br == xy(area.x + area.width - 1, area.y + area.height - 1) &&
                reg(REG_A8XX_GRAS_A2D_SRC_XMIN) >> 8 == area.x && reg(REG_A8XX_GRAS_A2D_SRC_YMIN) >> 8 == area.y &&
                reg(REG_A8XX_GRAS_A2D_SRC_XMAX) >> 8 == area.x + area.width - 1 &&
                reg(REG_A8XX_GRAS_A2D_SRC_YMAX) >> 8 == area.y + area.height - 1, "resolve covers the render area");
        const bool src_swap = format.bgr && !src.tiled;
        for (uint32_t y = area.y; y < area.y + area.height; ++y)
            for (uint32_t x = area.x; x < area.x + area.width; ++x) {
                const auto first = images[id]->read(layer, x, y, 0);
                for (uint32_t sample = 1; sample < pass.samples; ++sample)
                    require(images[id]->read(layer, x, y, sample) == first, "fixture samples are uniform");
                resolved[id]->write(layer, x, y, swizzle(first, format.rb, src_swap != bool(dst_swap)));
            }
    }

    void verify_pixels() const
    {
        for (uint32_t id = 0; id <= stencil_id; ++id) {
            if (!resolved[id])
                continue;
            const auto& att = *attachment(pass, id);
            const auto format = encoding(att.format);
            const bool swap = (format.bgr && !att.backing.tiled) != (format.bgr && !att.resolve.tiled);
            const Pixel initial{0xa5a5a5a5, 0xa5a5a5a5, 0xa5a5a5a5, 0xa5a5a5a5};
            for (uint32_t layer = 0; layer < pass.layers; ++layer) {
                require(done[id][layer], "every resolved layer is written");
                for (uint32_t y = 0; y < pass.height; ++y)
                    for (uint32_t x = 0; x < pass.width; ++x) {
                        const bool inside = x >= area.x && y >= area.y && x < area.x + area.width && y < area.y + area.height;
                        const auto expected = inside ? swizzle(images[id]->read(layer, x, y, 0), format.rb, swap) : initial;
                        const auto actual = resolved[id]->read(layer, x, y, 0);
                        require(std::memcmp(actual.data(), expected.data(), format.cpp) == 0,
                                "resolved texels inside the render area only");
                    }
            }
            resolved[id]->verify_linear_padding();
        }
        for (uint32_t id = 0; id <= stencil_id; ++id) {
            if (!images[id])
                continue;
            const auto& att = *attachment(pass, id);
            const auto format = encoding(att.format);
            const bool swap = format.bgr && !att.backing.tiled;
            const auto clear_pixel = swizzle(att.clear, format.rb, swap);
            const auto draw_pixel = swizzle({draw_value + id}, format.rb, swap);
            const Pixel initial{0xa5a5a5a5, 0xa5a5a5a5, 0xa5a5a5a5, 0xa5a5a5a5};
            for (uint32_t layer = 0; layer < pass.layers; ++layer) {
                for (uint32_t y = 0; y < pass.height; ++y) {
                    for (uint32_t x = 0; x < pass.width; ++x) {
                        const bool inside = x >= area.x && y >= area.y && x < area.x + area.width && y < area.y + area.height;
                        const bool drew = !draw.empty() && id < depth_id && x == area.x && y == area.y;
                        const auto& expected = drew ? draw_pixel : inside && att.load == LoadAction::Clear ? clear_pixel : initial;
                        for (uint32_t sample = 0; sample < pass.samples; ++sample) {
                            const auto actual = images[id]->read(layer, x, y, sample);
                            require(std::memcmp(actual.data(), expected.data(), format.cpp) == 0, "clear/draw pixels or clipping");
                        }
                    }
                }
                const bool touched = att.load == LoadAction::Clear || (!draw.empty() && id < depth_id);
                require(images[id]->metadata_touched(layer) == (compressed(id) && touched), "UBWC layer coverage");
            }
            images[id]->verify_linear_padding();
        }
    }

    void write_reg(uint32_t address, uint32_t value)
    {
        const bool is_vpc = (0x9314 <= address && address <= 0x9319) ||
                            (0x9b16 <= address && address <= 0x9b18);
        require(thread == (is_vpc ? both_threads : br_only), "register programmed on the wrong thread");
        if (address == 0x88e5)
            trace.push_back(Ccu);
        registers[address] = value;
    }

    void execute(uint32_t opcode, std::span<const uint32_t> p, bool count_words)
    {
        switch (opcode) {
        case CP_THREAD_CONTROL:
            require(p.size() == 1 && (p[0] == br_only || p[0] == both_threads), "thread control payload");
            thread = p[0];
            trace.push_back(thread == br_only ? Br : Both);
            break;
        case CP_REG_TEST:
            require(p.size() == 3 && p[0] == (A6XX_CP_REG_TEST_0_PRED_UPDATE | A6XX_CP_REG_TEST_0_SKIP_WAIT_FOR_ME) &&
                    p[1] == 4 && p[2] == 0, "binning predicate");
            trace.push_back(Predicate);
            break;
        case CP_SET_MARKER:
            require(p.size() == 1 && p[0] == 1, "direct render marker");
            trace.push_back(Marker);
            break;
        case CP_SKIP_IB2_ENABLE_GLOBAL:
        case CP_SKIP_IB2_ENABLE_LOCAL:
            require(p.size() == 1 && p[0] == 0, "IB2 skip must be disabled");
            trace.push_back(opcode == CP_SKIP_IB2_ENABLE_GLOBAL ? SkipGlobal : SkipLocal);
            break;
        case CP_SET_VISIBILITY_OVERRIDE:
            require(p.size() == 1 && p[0] == 1, "visibility override");
            trace.push_back(Visibility);
            break;
        case CP_SET_MODE:
            require(p.size() == 1 && p[0] == 0, "SYSMEM CP mode");
            trace.push_back(Mode);
            break;
        case CP_WAIT_FOR_IDLE:
            require(p.empty(), "WFI payload");
            trace.push_back(Wait);
            break;
        case CP_INDIRECT_BUFFER:
            execute_draw(p, count_words);
            trace.push_back(Draw);
            break;
        case CP_BLIT:
            require(p.size() == 1 && p[0] == CP_BLIT_0_OP(BLIT_OP_SCALE), "2D blit payload");
            blit();
            trace.push_back(Blit);
            break;
        case CP_EVENT_WRITE7:
            if (p.size() == 4) {
                require(p[0] == 0x09040001 && p[1] == 5 && p[2] == 0 && p[3] == 0,
                        "resource-list cleanup payload");
                trace.push_back(Cleanup);
                break;
            }
            require(p.size() == 1 && thread == br_only, "event payload or thread");
            if (p[0] == CCU_RESOLVE)
                clear();
            if (p[0] == CCU_END_RESOLVE_GROUP) {
                require(resolve_open, "unmatched resolve group end");
                resolve_open = false;
            }
            trace.push_back(p[0]);
            break;
        default:
            throw std::runtime_error("unexpected packet in SYSMEM IB1");
        }
    }

    const Pass& pass;
    const sysmem::Resources& resources;
    std::span<const uint32_t> draw;
    Rect area;
    uint32_t sample_bits, thread = 0;
    bool resolve_open = false;
    std::vector<uint32_t> trace;
    std::map<uint32_t, uint32_t> registers;
    std::array<std::optional<Image>, stencil_id + 1> images;
    Pass single;
    std::array<std::optional<Image>, stencil_id + 1> resolved;
    std::array<std::array<bool, 2048>, stencil_id + 1> done{};
};

struct Fixture {
    Pass pass;
    sysmem::Resources resources;
};

Fixture scanout()
{
    Fixture fixture;
    auto& pass = fixture.pass;
    pass.width = 65;
    pass.height = 12;
    pass.force_sysmem = true;
    pass.colors[0] = Attachment{.format = piano::a830::tiler::Format::BGRA8, .load = LoadAction::Clear,
        .store = StoreAction::Store, .backing = {{data_base, 320 * 12}, 320}, .clear = {0xff332211}};
    return fixture;
}

// The color/depth and flag views share one allocation from the texture layout.
Attachment image_attachment(const Pass& pass, piano::a830::tiler::Format format, tex::Format layout_format,
                            tex::LayoutMode mode, uint64_t iova, std::optional<sysmem::FlagSurface>& flags,
                            Pixel clear)
{
    const auto layout = tex::TextureLayout::create({
        .format = layout_format, .type = tex::TextureType::d2_array, .mode = mode,
        .width = pass.width, .height = pass.height, .layers = pass.layers, .samples = pass.samples
    });
    const auto& mip = layout.mips().front();
    if (mip.mode == tex::LayoutMode::ubwc)
        flags = sysmem::FlagSurface{{iova + mip.flag_offset, layout.size_bytes() - mip.flag_offset},
                                   mip.flag_pitch, layout.flag_layer_stride()};
    return {.format = format, .load = LoadAction::Clear, .store = StoreAction::Store,
            .backing = {{iova + mip.offset, layout.size_bytes() - mip.offset}, mip.row_pitch,
                        layout.layer_stride(0), mip.mode != tex::LayoutMode::linear}, .clear = clear};
}

Fixture layered(uint32_t samples = 1, bool with_draw = true, bool ubwc = true)
{
    using F = piano::a830::tiler::Format;
    Fixture fixture;
    auto& [pass, resources] = fixture;
    pass.width = 67;
    pass.height = 21;
    pass.layers = 3;
    pass.samples = samples;
    pass.render_area = Rect{3, 2, 57, 17};
    pass.colors[0] = image_attachment(pass, F::BGRA8, tex::Format::bgra8_unorm, tex::LayoutMode::linear,
        data_base, resources.color_flags[0], {0xff332211});
    const auto compressed_mode = ubwc ? tex::LayoutMode::ubwc : tex::LayoutMode::tiled;
    pass.colors[3] = image_attachment(pass, F::RGBA16Float, tex::Format::rgba16_float, compressed_mode,
        data_base + 0x100000, resources.color_flags[3], {0x40003c00, 0x38003400});
    pass.colors[7] = image_attachment(pass, F::BGR10A2, tex::Format::bgr10a2_unorm, tex::LayoutMode::tiled,
        data_base + 0x200000, resources.color_flags[7], {0xabcd1234});
    pass.depth = image_attachment(pass, F::Depth32Float, tex::Format::depth32_float, compressed_mode,
        data_base + 0x300000, resources.depth_flags, {0x3f000000});
    const uint32_t stencil_pitch = 128 * samples;
    const uint64_t stencil_stride = std::max(8192u, 32 * stencil_pitch);
    pass.stencil = Attachment{.format = F::Stencil8, .load = LoadAction::Clear,
        .store = StoreAction::Store, .backing = {{data_base + 0x400000, stencil_stride * pass.layers},
                                                stencil_pitch, stencil_stride, true}, .clear = {0x7a}};
    if (with_draw)
        resources.draw_ib = {draw_base, sizeof(draw_fixture())};
    return fixture;
}

std::vector<uint32_t> simulate(const Fixture& fixture)
{
    const auto& [pass, resources] = fixture;
    const auto draw = draw_fixture();
    const auto draw_words = resources.draw_ib.bytes ? std::span<const uint32_t>(draw) : std::span<const uint32_t>{};
    auto stream = built_sysmem(pass, resources);
    check(stream.error == sysmem::BuildError::None && !stream.words.empty(), "SYSMEM build failed");
    Simulator(pass, resources, draw_words).run(stream.words, true);
    ++checks;
    return stream.words;
}

void accepted(const Fixture& fixture, std::string_view name)
{
    const auto stream = built_sysmem(fixture.pass, fixture.resources);
    check(stream.error == sysmem::BuildError::None, name);
    (void)decode(stream.words, true);
}

void rejected(const Fixture& fixture, sysmem::BuildError error, std::string_view name)
{
    const auto stream = built_sysmem(fixture.pass, fixture.resources);
    check(stream.error == error && stream.words.empty(), name);
}

void routes()
{
    const auto run = [](const Fixture& fixture) {
        const auto& [pass, resources] = fixture;
        const auto layout = plan(pass);
        require(layout.has_value(), "planner rejected valid route fixture");
        if (layout->use_sysmem) {
            simulate(fixture);
        } else {
            const auto stream = built(pass, Resources{.draw_ib = resources.draw_ib});
            check(stream.error == BuildError::None && !stream.layout.use_sysmem && !stream.words.empty(),
                  "dispatch to tiled builder");
            (void)decode(stream.words, true);
        }
        return layout->fallback;
    };

    auto fixture = scanout();
    check(run(fixture) == Fallback::Requested, "explicit SYSMEM route");
    fixture.pass.force_sysmem = false;
    check(run(fixture) == Fallback::None, "tile engine route");
    fixture.pass.render_area = Rect{1, 0, 63, 12};
    check(run(fixture) == Fallback::Transfer, "unaligned transfer routes to SYSMEM");
    fixture.pass.render_area.reset();
    fixture.pass.tune_bandwidth = true;
    check(run(fixture) == Fallback::Bandwidth, "bandwidth route");

    fixture = layered(4, true, false);
    fixture.pass.render_area.reset();
    fixture.pass.colors[0]->store = StoreAction::MultisampleResolve;
    fixture.pass.colors[0]->resolve = {{data_base + 0x500000, 3 * 8192}, 320, 8192};
    check(run(fixture) == Fallback::None, "MSAA resolve routes to GMEM");
    fixture.pass.force_sysmem = true;
    rejected(fixture, sysmem::BuildError::InvalidSurface, "a SYSMEM resolve reads a tiled multisample backing");
    fixture.pass.colors[0]->store = StoreAction::StoreAndMultisampleResolve;
    rejected(fixture, sysmem::BuildError::InvalidSurface, "a SYSMEM store/resolve reads a tiled backing");
}

// A single-sample view of the pass, for resolve destinations.
Surface resolve_surface(const Pass& pass, tex::Format format, tex::LayoutMode mode, uint64_t iova)
{
    const auto layout = tex::TextureLayout::create({.format = format, .type = tex::TextureType::d2_array,
        .mode = mode, .width = pass.width, .height = pass.height, .layers = pass.layers});
    const auto& mip = layout.mips().front();
    return {{iova + mip.offset, layout.size_bytes() - mip.offset}, mip.row_pitch, layout.layer_stride(0),
            mip.mode != tex::LayoutMode::linear};
}

// SYSMEM multisample resolve (tu6_emit_sysmem_resolves). BGRA8 resolves into
// a linear view (the swap changes), RGBA16Float into tiled views, depth and
// stencil take sample 0.
Fixture resolve_fixture(uint32_t samples, unsigned colors, LoadAction load = LoadAction::Clear,
                        bool ubwc = false)
{
    using F = piano::a830::tiler::Format;
    Fixture fixture;
    auto& [pass, resources] = fixture;
    pass.width = 37;
    pass.height = 19;
    pass.layers = 2;
    pass.samples = samples;
    pass.render_area = Rect{2, 1, 30, 15};
    std::optional<sysmem::FlagSurface> none;
    for (unsigned i = 0; i < colors; ++i) {
        const bool bgra = i == 0;
        auto& att = pass.colors[i];
        att = image_attachment(pass, bgra ? F::BGRA8 : F::RGBA16Float,
            bgra ? tex::Format::bgra8_unorm : tex::Format::rgba16_float,
            ubwc && !bgra ? tex::LayoutMode::ubwc : tex::LayoutMode::tiled,
            data_base + 0x1000000 * i, ubwc && !bgra ? resources.color_flags[i] : none, {0xff332211 + i, 0x38003400});
        att->store = StoreAction::MultisampleResolve;
        att->resolve = resolve_surface(pass, bgra ? tex::Format::bgra8_unorm : tex::Format::rgba16_float,
            bgra ? tex::LayoutMode::linear : tex::LayoutMode::tiled, data_base + 0x1000000 * i + 0x800000);
    }
    pass.depth = image_attachment(pass, F::Depth32Float, tex::Format::depth32_float,
        ubwc ? tex::LayoutMode::ubwc : tex::LayoutMode::tiled, data_base + 0x10000000,
        ubwc ? resources.depth_flags : none, {0x3f000000});
    pass.depth->store = StoreAction::StoreAndMultisampleResolve;
    pass.depth->resolve = resolve_surface(pass, tex::Format::depth32_float, tex::LayoutMode::tiled,
                                          data_base + 0x10800000);
    pass.stencil = image_attachment(pass, F::Stencil8, tex::Format::stencil8, tex::LayoutMode::tiled,
        data_base + 0x11000000, none, {0x7a});
    pass.stencil->store = StoreAction::MultisampleResolve;
    pass.stencil->resolve = resolve_surface(pass, tex::Format::stencil8, tex::LayoutMode::tiled,
                                            data_base + 0x11800000);
    for (uint32_t id = 0; id <= stencil_id; ++id)
        if (auto& att = id < depth_id ? pass.colors[id] : id == depth_id ? pass.depth : pass.stencil)
            att->load = load;
    resources.draw_ib = {draw_base, sizeof(draw_fixture())};
    return fixture;
}

void resolves()
{
    simulate(resolve_fixture(4, 2));
    simulate(resolve_fixture(2, 1));
    // W-158 review P1-2: five RGBA16Float colours at 8x need 5 x 8 blocks for
    // one aligned 96x32 tile, more than GMEM's 34. The pass renders in memory.
    auto wide = resolve_fixture(8, 5);
    wide.pass.depth.reset();
    wide.pass.stencil.reset();
    const auto wide_plan = plan(wide.pass);
    check(wide_plan && wide_plan->use_sysmem && wide_plan->fallback == Fallback::Capacity,
          "five RGBA16Float 8x planes exceed GMEM");
    simulate(wide);
    simulate(resolve_fixture(8, 1));
    // A drawless load + resolve is not an empty pass.
    auto loaded = resolve_fixture(4, 2, LoadAction::Load);
    loaded.resources.draw_ib = {};
    loaded.resources.elide_empty_pass = true;
    simulate(loaded);
    // UBWC multisample backings: the 2D engine reads their metadata.
    auto compressed = resolve_fixture(4, 2, LoadAction::Clear, true);
    check(compressed.resources.color_flags[1] && compressed.resources.depth_flags, "UBWC resolve fixture");
    simulate(compressed);
    // TPL1_A2D_SRC_TEXTURE_FLAG_PITCH has 8 bits (of 64 bytes); the RB pitch has 11.
    for (const uint32_t units : {0xffu, 0x100u}) {
        auto wide_flags = compressed;
        auto& meta = *wide_flags.resources.color_flags[1];
        meta.row_pitch = units * 64;
        meta.range = {data_base + 0x1400000, 0x400000}; // between colour 1's backing and its resolve view
        meta.layer_stride = 0x100000;
        if (units == 0xff)
            check(built_sysmem(wide_flags.pass, wide_flags.resources).error == sysmem::BuildError::None,
                  "widest 2D-readable flag pitch");
        else
            rejected(wide_flags, sysmem::BuildError::InvalidSurface, "resolved backing flag pitch over 8 bits");
    }
    // Packed Z24S8 resolves both aspects (sample 0) as 8:8:8:8, plain and compressed.
    for (const bool ubwc : {false, true})
        for (const uint32_t samples : {2u, 4u, 8u}) {
            auto packed = resolve_fixture(samples, 1, LoadAction::Clear, ubwc);
            packed.pass.stencil.reset();
            packed.resources.depth_flags.reset();
            std::optional<sysmem::FlagSurface> none;
            packed.pass.depth = image_attachment(packed.pass, piano::a830::tiler::Format::Depth24Stencil8,
                tex::Format::depth24_stencil8, ubwc ? tex::LayoutMode::ubwc : tex::LayoutMode::tiled,
                data_base + 0x10000000, ubwc ? packed.resources.depth_flags : none, {0x7a123456});
            packed.pass.depth->store = StoreAction::MultisampleResolve;
            packed.pass.depth->resolve = resolve_surface(packed.pass, tex::Format::depth24_stencil8,
                                                         tex::LayoutMode::tiled, data_base + 0x10800000);
            check(packed.resources.depth_flags.has_value() == ubwc, "Z24S8 UBWC fixture");
            simulate(packed);
        }
    // The resolve view is a bound access: it must not alias the backing.
    auto aliased = resolve_fixture(4, 1);
    aliased.pass.colors[0]->resolve.range.iova = aliased.pass.colors[0]->backing.range.iova;
    rejected(aliased, sysmem::BuildError::Aliasing, "resolve destination aliases its backing");
    auto short_view = resolve_fixture(4, 1);
    short_view.pass.colors[0]->resolve.range.bytes = 64;
    rejected(short_view, sysmem::BuildError::InvalidSurface, "resolve destination smaller than the pass");
}

void bounds()
{
    using E = sysmem::BuildError;
    const auto good = layered();
    const auto fail = [&](auto mutate, E error, std::string_view name) {
        auto input = good;
        mutate(input.pass, input.resources);
        rejected(input, error, name);
    };
    fail([](Pass& p, auto&) { p.width = max_extent + 1; }, E::InvalidPass, "framebuffer extent");
    fail([](Pass& p, auto&) { p.samples = 16; }, E::InvalidPass, "sample count above 8");
    fail([](Pass& p, auto&) { p.samples = 3; }, E::InvalidPass, "sample count not a power of two");
    fail([](Pass& p, auto&) { p.layers = 2049; }, E::InvalidPass, "layer count");
    fail([](Pass& p, auto&) { p.render_area->height = UINT32_MAX; }, E::InvalidPass, "render area overflow");
    fail([](Pass& p, auto&) { p.render_area->width = 0; }, E::UnsupportedEmptyDraw, "empty render with opaque draw");
    fail([](Pass& p, auto&) { p.multisampled_render_to_single_sampled = true; },
         E::UnsupportedResolve, "MSAA render to single-sample storage");
    fail([](Pass&, auto& r) { r.gmem_capacity = gmem_bytes; }, E::InsufficientGmem, "3 MiB cannot fit FULL carve");
    fail([](Pass&, auto& r) { r.gmem_capacity = carve(true).bytes - 1; }, E::InsufficientGmem, "one byte short of carve");
    fail([](Pass&, auto& r) { r.gmem_capacity = UINT32_MAX; }, E::InsufficientGmem, "CCU offset field overflow");
    fail([](Pass&, auto& r) { r.max_ib_words = 0; }, E::CommandTooLarge, "IB1 budget zero");
    fail([](Pass&, auto& r) { r.draw_ib.iova = 0; }, E::InvalidIb, "null draw IOVA");
    fail([](Pass&, auto& r) { r.draw_ib.bytes = 0; }, E::InvalidIb, "half-empty draw IB");
    fail([](Pass&, auto& r) { r.draw_ib.iova += 2; }, E::InvalidIb, "draw IB alignment");
    fail([](Pass&, auto& r) { r.draw_ib.bytes -= 1; }, E::InvalidIb, "partial draw dword");
    fail([](Pass&, auto& r) { r.draw_ib.iova = va_limit; }, E::InvalidIb, "draw base above VA");
    fail([](Pass&, auto& r) { r.draw_ib.bytes = UINT64_MAX; }, E::InvalidIb, "draw range overflow");
    fail([](Pass&, auto& r) { r.draw_ib.bytes = (sysmem::max_pm4_ib_words + 1) * 4; }, E::InvalidIb, "20-bit draw size");
    fail([](Pass&, auto& r) { r.draw_ib.iova = 0x100000000 - 4; }, E::InvalidIb, "IB crossing 4 GiB");
    fail([](Pass& p, auto&) { ++p.colors[0]->backing.range.iova; }, E::InvalidSurface, "linear base alignment");
    fail([](Pass& p, auto&) { p.colors[3]->backing.range.iova += 64; }, E::InvalidSurface, "tiled base alignment");
    fail([](Pass& p, auto&) { p.colors[0]->backing.range.iova = va_limit - 64; }, E::InvalidSurface, "attachment end above VA");
    fail([](Pass& p, auto&) { p.colors[0]->backing.range.bytes = UINT64_MAX; }, E::InvalidSurface, "surface extent overflow");
    fail([](Pass& p, auto&) { p.colors[0]->backing.row_pitch = 256; }, E::InvalidSurface, "row shorter than visible color");
    fail([](Pass& p, auto&) { p.colors[0]->backing.row_pitch += 1; }, E::InvalidSurface, "fractional pitch units");
    fail([](Pass& p, auto&) { p.colors[3]->backing.row_pitch += 64; }, E::InvalidSurface, "invalid tiled pitch");
    fail([](Pass& p, auto&) { p.colors[0]->backing.row_pitch = 1u << 22; }, E::InvalidSurface, "MRT pitch field");
    fail([](Pass& p, auto&) { p.depth->backing.row_pitch = 1u << 20; }, E::InvalidSurface, "D32 pitch field");
    fail([](Pass& p, auto&) { p.stencil->backing.row_pitch = 1u << 18; }, E::InvalidSurface, "S8 pitch field");
    fail([](Pass& p, auto&) { p.colors[0]->backing.layer_stride = 64; }, E::InvalidSurface, "overlapping layers");
    fail([](Pass& p, auto&) { p.colors[3]->backing.layer_stride += 64; }, E::InvalidSurface, "tiled layer alignment");
    fail([](Pass& p, auto&) { p.colors[0]->backing.range.bytes = 8192; }, E::InvalidSurface, "missing later layers");
    fail([](Pass& p, auto&) { p.colors[0]->backing.layer_stride = UINT64_MAX; }, E::InvalidSurface, "layer stride overflow");
    fail([](Pass& p, auto&) { p.stencil->backing.layer_stride = 1u << 30; }, E::InvalidSurface, "S8 array pitch field");
    fail([](Pass& p, auto&) { p.depth->backing.tiled = false; }, E::InvalidSurface, "linear D32");
    fail([](Pass& p, auto&) { p.stencil->backing.tiled = false; }, E::InvalidSurface, "linear S8");
    fail([](Pass& p, auto&) { p.stencil->backing = {}; }, E::InvalidSurface, "memoryless attachment");
    fail([](Pass&, auto& r) { r.color_flags[0] = *r.color_flags[3]; }, E::InvalidSurface, "flags on linear MRT");
    fail([](Pass&, auto& r) { r.color_flags[3]->row_pitch = 65; }, E::InvalidSurface, "flag pitch units");
    fail([](Pass&, auto& r) { r.color_flags[3]->row_pitch = 0; }, E::InvalidSurface, "short flag row");
    fail([](Pass&, auto& r) { r.color_flags[3]->row_pitch = 131072; }, E::InvalidSurface, "color flag pitch field");
    fail([](Pass&, auto& r) { r.depth_flags->row_pitch = 8192; }, E::InvalidSurface, "depth flag pitch field");
    fail([](Pass&, auto& r) { r.color_flags[3]->range.iova += 64; }, E::InvalidSurface, "flag base alignment");
    fail([](Pass&, auto& r) { r.color_flags[3]->range.iova = va_limit; }, E::InvalidSurface, "flag base above VA");
    fail([](Pass&, auto& r) { r.color_flags[3]->range.bytes = 4096; }, E::InvalidSurface, "missing later flag layers");
    fail([](Pass&, auto& r) { r.color_flags[3]->layer_stride = 0; }, E::InvalidSurface, "zero flag stride for layers");
    fail([](Pass&, auto& r) { r.depth_flags->layer_stride = 1u << 26; }, E::InvalidSurface, "flag array pitch field");
    fail([](Pass& p, auto&) { p.colors[0]->backing.range.iova = p.colors[3]->backing.range.iova; },
         E::Aliasing, "MRT write/write alias");
    fail([](Pass& p, auto&) {
        p.colors[0]->store = StoreAction::DontCare;
        p.colors[0]->load = LoadAction::DontCare;
        p.colors[0]->backing.range.iova = p.depth->backing.range.iova;
    }, E::Aliasing, "DontCare attachment may still be drawn");
    fail([](Pass&, auto& r) { r.depth_flags->range.iova = r.color_flags[3]->range.iova; },
         E::Aliasing, "shared flag backing");
    fail([](Pass& p, auto& r) { r.color_flags[3]->range.iova = p.colors[3]->backing.range.iova; },
         E::Aliasing, "flag aliases color pixels");
    fail([](Pass& p, auto& r) { r.draw_ib.iova = p.depth->backing.range.iova + p.depth->backing.layer_stride; },
         E::Aliasing, "draw IB aliases a later depth layer");
    fail([](Pass&, auto& r) { r.draw_ib.iova = r.depth_flags->range.iova; },
         E::Aliasing, "draw IB aliases flags");

    auto input = good;
    const auto count = simulate(input).size();
    input.resources.max_ib_words = uint32_t(count);
    accepted(input, "exact IB1 budget");
    --input.resources.max_ib_words;
    rejected(input, E::CommandTooLarge, "IB1 budget off by one");
    input.resources.max_ib_words = sysmem::max_pm4_ib_words;
    input.resources.draw_ib.bytes = sysmem::max_pm4_ib_words * 4;
    accepted(input, "maximal draw IB");
    input.resources.draw_ib = {va_limit - 20, 20};
    simulate(input);

    input = scanout();
    input.resources.gmem_capacity = carve(true).bytes;
    input.pass.colors[0]->backing.range.iova = va_limit - input.pass.colors[0]->backing.range.bytes;
    simulate(input);

    input = scanout();
    input.pass.render_area = Rect{input.pass.width, 0, 0, input.pass.height};
    const auto empty = built_sysmem(input.pass, input.resources);
    check(empty.error == E::None && empty.words.empty(), "empty clear is a no-op");
    (void)decode(empty.words, true);
    input = scanout();
    input.pass.colors[0]->load = LoadAction::Load;
    input.pass.height = 11;
    input.pass.colors[0]->backing.range.bytes = 320 * 11;
    simulate(input);

    input = good;
    input.pass.colors[3] = input.pass.colors[0];
    input.resources.color_flags[3].reset();
    input.pass.colors[0]->backing.layer_stride = 0x10000;
    auto& second = input.pass.colors[3]->backing;
    second.range.iova += 0x8000;
    second.range.bytes = 0x30000;
    second.layer_stride = 0x10000;
    input.pass.colors[0]->backing.range.bytes = 0x30000;
    simulate(input);

    input = good;
    input.resources.draw_ib = {};
    input.pass.colors[0]->load = LoadAction::Load;
    input.pass.colors[0]->backing.range.iova = input.pass.colors[3]->backing.range.iova;
    accepted(input, "idle attachment in a clear-only pass");

    input = scanout();
    input.pass.width = 1;
    input.pass.height = 1;
    input.pass.layers = 2048;
    input.pass.colors[0]->backing = {{data_base, 256 * 2048}, 64, 256};
    simulate(input);

    input = scanout();
    input.pass.width = max_extent;
    input.pass.height = 1;
    input.pass.render_area = Rect{max_extent - 1, 0, 1, 1};
    input.pass.colors[0]->backing = {{data_base, 4 * max_extent * 4}, 4 * max_extent};
    simulate(input);
}

void scanout_draw()
{
    auto fixture = scanout();
    const auto draw = draw_fixture();
    fixture.resources.draw_ib = {draw_base, sizeof(draw)};
    auto stream = built_sysmem(fixture.pass, fixture.resources);
    check(stream.error == sysmem::BuildError::None, "draw into linear scanout");
    Simulator model(fixture.pass, fixture.resources, draw);
    model.run(stream.words, true);
    check(model.pixel(0, 0, 0)[0] == 0x80506070, "draw writes BGRA bytes at the framebuffer origin");
    check(model.pixel(0, 1, 0)[0] == 0xff112233, "draw preserves the neighboring BGRA clear");
}

size_t reg_word(std::span<const AdrenoPM4Packet> packets, uint32_t reg);

void all_mrts()
{
    Pass integers{.width = 64, .height = 32};
    for (uint32_t i = 0; i < 2; ++i)
        integers.colors[i] = Attachment{.format = color_format(13 + i), .store = StoreAction::Store,
            .backing = {{data_base + 4096 * i, 2048}, 64}};
    const auto stream = built_sysmem(integers, {});
    check(stream.error == sysmem::BuildError::None, "integer SYSMEM stream");
    const auto packets = decode(stream.words);
    for (uint32_t i = 0; i < 2; ++i)
        check(stream.words.at(reg_word(packets, REG_A6XX_SP_PS_MRT_REG(i))) == (i ? 0x106 : 0x205),
              "signed and unsigned SYSMEM exports");

    using F = piano::a830::tiler::Format;
    auto input = layered();
    auto& [pass, resources] = input;
    for (uint32_t id : {1, 2, 4, 5, 6}) {
        const auto iova = data_base + (id + 8) * 0x100000;
        pass.colors[id] = image_attachment(pass, F::RGBA32Float, tex::Format::rgba32_float, tex::LayoutMode::tiled,
            iova, resources.color_flags[id], {0x3e800000, 0x3f000000, 0x3f400000, 0x3f800000});
    }
    // Import a color flag pitch using the high bits available to MRTs.
    auto& meta = *resources.color_flags[3];
    meta = {{data_base + 0x2000000, 131072 * pass.layers}, 8192, 131072};
    simulate(input);
}

size_t reg_word(std::span<const AdrenoPM4Packet> packets, uint32_t reg)
{
    for (const auto& packet : packets)
        if (packet.type == 4 && reg >= packet.identifier && reg - packet.identifier < packet.payload_words)
            return packet.header_word + 1 + reg - packet.identifier;
    throw std::runtime_error("register mutation target missing");
}

size_t op_word(std::span<const AdrenoPM4Packet> packets, uint32_t opcode, bool last = false)
{
    std::optional<size_t> at;
    for (const auto& packet : packets) {
        if (packet.type == 7 && packet.identifier == opcode) {
            at = packet.header_word;
            if (!last)
                break;
        }
    }
    require(at.has_value(), "opcode mutation target missing");
    return *at;
}

void mutate_stream()
{
    const auto fixture = layered();
    const auto& [pass, resources] = fixture;
    const auto draw = draw_fixture();
    const auto original = simulate(fixture);
    const auto packets = decode(original);
    const auto reject = [&](auto mutate, std::string_view name) {
        auto words = original;
        mutate(words);
        bool failed = false;
        try {
            Simulator(pass, resources, draw).run(words);
        } catch (const std::runtime_error&) {
            failed = true;
        }
        check(failed, name);
        ++mutations;
    };
    const auto flip = [&](size_t at, uint32_t mask, std::string_view name) {
        reject([&](auto& words) { words.at(at) ^= mask; }, name);
    };
    const auto flip_reg = [&](uint32_t address, uint32_t mask, std::string_view name) {
        flip(reg_word(packets, address), mask, name);
    };
    flip(0, 1u << 23, "type-7 parity corruption");
    flip(reg_word(packets, 0x88e5) - 1, 1u << 27, "type-4 parity corruption");
    reject([](auto& words) { words.pop_back(); }, "truncated cleanup");
    reject([&](auto& words) { words.push_back(original.front()); }, "trailing partial packet");
    flip(op_word(packets, CP_THREAD_CONTROL) + 1, 3, "BV instead of BR");
    flip(op_word(packets, CP_REG_TEST) + 3, 4, "CB predicate set");
    flip(op_word(packets, CP_SET_MARKER) + 1, 1, "wrong direct render marker");
    flip(op_word(packets, CP_SKIP_IB2_ENABLE_LOCAL) + 1, 1, "unexpected local IB2 skip");
    flip(op_word(packets, CP_SET_VISIBILITY_OVERRIDE) + 1, 1, "visibility override missing");
    flip(op_word(packets, CP_SET_MODE) + 1, 1, "binning mode enabled");
    flip(op_word(packets, CP_EVENT_WRITE7) + 1, 1, "wrong initial cache event");
    flip_reg(0x88e5, 1u << 14, "wrong CCU fraction");
    flip_reg(0x88e5, 1, "wrong CCU offset");
    flip_reg(0x9315, 4096, "wrong attribute offset");
    flip_reg(0x9b17, 4096, "wrong PC position size");
    flip_reg(REG_A8XX_GRAS_SC_BIN_CNTL, 1u << 11, "wrong GRAS render mode");
    flip_reg(0x8800, 1u << 31, "LRZ write protection lost");
    flip_reg(0x8812, 1u << 9, "RT7 directed to GMEM");
    flip_reg(0x88e4, 1, "GMEM clear selected");
    flip_reg(REG_A6XX_VFD_RENDER_MODE, 1, "VFD binning mode");
    flip_reg(REG_A8XX_GRAS_SC_WINDOW_SCISSOR_TL, 1, "draw clip corrupted");
    flip_reg(REG_A6XX_RB_WINDOW_OFFSET, 1, "draw window shifted");
    flip_reg(REG_A8XX_GRAS_CL_ARRAY_SIZE, 1, "draw layer count corrupted");
    flip_reg(REG_A6XX_RB_DEST_MSAA_CNTL, 1, "wrong raster sample count");
    flip_reg(REG_A6XX_RB_MRT_PITCH(3) + 3, 1, "MRT IOVA high word truncated");
    flip_reg(REG_A6XX_RB_MRT_PITCH(7) + 1, 1, "array pitch corrupted");
    flip_reg(REG_A6XX_RB_MRT_PITCH(3) - 1, 1u << 11, "UBWC disabled on color target");
    flip_reg(REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(3) + 2, 1u << 11, "flag layer stride corrupted");
    flip_reg(REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE + 1, 1, "depth flag address corrupted");
    flip_reg(REG_A6XX_RB_STENCIL_BUFFER_PITCH, 1, "stencil pitch corrupted");
    flip_reg(REG_A6XX_RB_RESOLVE_OPERATION, 1, "clear converted to load");
    flip_reg(REG_A6XX_RB_RESOLVE_CNTL_2, 1, "clear bottom-right corrupted");
    flip_reg(REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE, 64, "clear base shifted");
    flip_reg(REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0, 1, "clear value corrupted");
    flip(op_word(packets, CP_INDIRECT_BUFFER) + 2, 1, "draw IB address corrupted");
    flip(op_word(packets, CP_INDIRECT_BUFFER) + 3, 1, "draw IB size corrupted");
    flip(op_word(packets, CP_EVENT_WRITE7, true) + 1, 1u << 24, "cleanup writes to RAM");
    flip(op_word(packets, CP_EVENT_WRITE7, true) + 2, 1, "wrong on-chip cleanup address");
    reject([&](auto& words) {
        const size_t start = op_word(packets, CP_WAIT_FOR_IDLE, true);
        words.erase(words.begin() + start);
    }, "post-pass WFI removed");
}

} // namespace

int main()
{
    try {
        simulate(scanout());
        scanout_draw();
        simulate(layered());
        auto stencil_only = layered();
        stencil_only.pass.depth.reset();
        stencil_only.resources.depth_flags.reset();
        simulate(stencil_only);
        simulate(layered(2, false));
        simulate(layered(4));
        all_mrts();
        routes();
        resolves();
        bounds();
        mutate_stream();
        std::cout << checks << " checks, " << mutations << " rejected PM4 mutations, "
                  << validated_words << " PM4 words across " << valid_streams << " streams\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL after " << checks << " checks: " << error.what() << '\n';
        return 1;
    }
}
