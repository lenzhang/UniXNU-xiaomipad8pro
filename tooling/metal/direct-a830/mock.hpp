/* SPDX-License-Identifier: MIT */
#pragma once

#include "transport.hpp"
#include "fd6_hw.h"
#include "a8xx_descriptors.xml.h"

#include <algorithm>
#include <optional>

namespace piano::a830::detail {

struct MockAddress {
    uint64_t handle, offset;
};

inline MockLayout copy_layout(DMLayout layout, uint64_t submission = 0,
                              MockStage stage = MockStage::compute, uint32_t set = UINT32_MAX,
                              uint32_t bind = UINT32_MAX, uint64_t generation = 0)
{
    const uint32_t target_set = set == UINT32_MAX ? layout.root : set;
    MockLayout copy{
        .key = {submission, generation, bind, stage, target_set, layout.root},
        .sentinel = stage != MockStage::compute || target_set == 0,
    };
    if (layout.count && layout.kinds)
        copy.kinds.assign(layout.kinds, layout.kinds + layout.count);
    return copy;
}

inline const MockLayout* find_mock_layout(std::span<const MockLayout> layouts,
                                         MockStage stage, uint32_t set, uint32_t bind)
{
    const MockLayout* fallback = nullptr;
    for (const auto& layout : layouts) {
        if (layout.key.stage != stage || layout.key.set != set)
            continue;
        if (layout.key.bind == bind)
            return &layout;
        if (layout.key.bind == UINT32_MAX)
            fallback = &layout;
    }
    return fallback;
}

inline bool observed_mock_layout(const MockLayout& layout, std::span<const MockLayoutResult> results)
{
    return std::ranges::any_of(results, [&](const auto& result) {
        const auto& observed = result.key;
        const auto& expected = layout.key;
        return observed.submission == expected.submission && observed.generation == expected.generation &&
               observed.stage == expected.stage && observed.set == expected.set && observed.root == expected.root &&
               (expected.bind == UINT32_MAX || expected.bind == observed.bind);
    });
}

// Locate checks residency and permissions and returns a BO-relative address.
// Both mocks use the same word validation against their own live BO tables.
template<class Locate>
bool check_mock_layout(const MockLayout& layout, uint64_t heap, uint32_t bind,
                       std::span<const uint32_t> words, Locate locate, MockLayoutResult& out)
{
    constexpr size_t stride = 16;
    const auto count = layout.kinds.size();
    if (words.size() % stride || words.size() / stride != count + layout.sentinel)
        return false;
    const auto zero = [](std::span<const uint32_t> slot) {
        return std::ranges::all_of(slot, [](uint32_t word) { return word == 0; });
    };
    if (layout.sentinel && !zero(words.last(stride)))
        return false;

    MockLayoutResult result{.key = layout.key, .address = heap};
    result.key.bind = bind;
    for (size_t i = 0; i < count; ++i) {
        MockLayoutSlot slot{.index = uint32_t(i), .kind = layout.kinds[i]};
        const auto d = words.subspan(i * stride, stride);
        std::ranges::copy(d, slot.words.begin());
        if (slot.kind == 0) {
            if (!zero(d))
                return false;
        } else if (slot.kind == 3) {
            constexpr auto mip = A8XX_TEX_SAMP_0_MIPFILTER_LINEAR_NEAR | A8XX_TEX_SAMP_0_MIPMAPING_DIS;
            const auto min_lod = (d[1] & A8XX_TEX_SAMP_1_MIN_LOD__MASK) >> A8XX_TEX_SAMP_1_MIN_LOD__SHIFT;
            const auto aniso = (d[0] & A8XX_TEX_SAMP_0_ANISO__MASK) >> A8XX_TEX_SAMP_0_ANISO__SHIFT;
            const auto wrap_s = (d[0] & A8XX_TEX_SAMP_0_WRAP_S__MASK) >> A8XX_TEX_SAMP_0_WRAP_S__SHIFT;
            const auto wrap_t = (d[0] & A8XX_TEX_SAMP_0_WRAP_T__MASK) >> A8XX_TEX_SAMP_0_WRAP_T__SHIFT;
            const auto wrap_r = (d[0] & A8XX_TEX_SAMP_0_WRAP_R__MASK) >> A8XX_TEX_SAMP_0_WRAP_R__SHIFT;
            const auto reduction = (d[1] & A8XX_TEX_SAMP_1_REDUCTION_MODE__MASK) >>
                                   A8XX_TEX_SAMP_1_REDUCTION_MODE__SHIFT;
            const bool fast_border = (d[2] & A8XX_TEX_SAMP_2_FASTBORDERCOLOREN) != 0;
            if ((d[0] & mip) == mip || min_lod > (d[1] & A8XX_TEX_SAMP_1_MAX_LOD__MASK) ||
                (d[0] & A8XX_TEX_SAMP_0_MSAA_BOX_FILTERING) || aniso > A6XX_TEX_ANISO_16 ||
                wrap_s > A6XX_TEX_MIRROR_CLAMP || wrap_t > A6XX_TEX_MIRROR_CLAMP || wrap_r > A6XX_TEX_MIRROR_CLAMP ||
                reduction > A6XX_REDUCTION_MODE_MAX || (d[2] & 0x78u) ||
                (fast_border ? (d[2] & A8XX_TEX_SAMP_2_BCOLOR__MASK) != 0
                             : (d[2] & A8XX_TEX_SAMP_2_FASTBORDERCOLOR__MASK) != 0) ||
                !zero(d.subspan(3)))
                return false;
        } else if (slot.kind == 1 || slot.kind == 2 || slot.kind == 4) {
            const auto type = (d[1] & A8XX_TEX_MEMOBJ_1_TYPE__MASK) >> A8XX_TEX_MEMOBJ_1_TYPE__SHIFT;
            const auto depth = d[1] >> A8XX_TEX_MEMOBJ_1_DEPTH__SHIFT;
            const auto format = d[3] & A8XX_TEX_MEMOBJ_3_FMT__MASK;
            if (!depth || (d[3] >> 22) || !zero(d.subspan(10)) ||
                ((type == A6XX_TEX_BUFFER) != (slot.kind == 4)))
                return false;
            for (unsigned shift : {10, 13, 16, 19})
                if (((d[3] >> shift) & 7) > A8XX_SWIZ_W)
                    return false;
            slot.data_address = d[0] | (uint64_t(d[1] & A8XX_TEX_MEMOBJ_1_BASE_HI__MASK) << 32);
            unsigned alignment = 64;
            if (slot.kind == 4) {
                unsigned texel_bytes;
                switch (format) {
                case FMT6_A8_UNORM: case FMT6_8_UNORM: case FMT6_8_SNORM:
                case FMT6_8_UINT: case FMT6_8_SINT:
                    texel_bytes = 1; break;
                case FMT6_8_8_UNORM: case FMT6_8_8_SNORM: case FMT6_8_8_UINT: case FMT6_8_8_SINT:
                case FMT6_16_UNORM: case FMT6_16_SNORM: case FMT6_16_FLOAT:
                case FMT6_16_UINT: case FMT6_16_SINT:
                    texel_bytes = 2; break;
                case FMT6_8_8_8_8_UNORM: case FMT6_8_8_8_8_SNORM:
                case FMT6_8_8_8_8_UINT: case FMT6_8_8_8_8_SINT:
                case FMT6_10_10_10_2_UNORM: case FMT6_10_10_10_2_UINT: case FMT6_11_11_10_FLOAT:
                case FMT6_16_16_UNORM: case FMT6_16_16_SNORM: case FMT6_16_16_FLOAT:
                case FMT6_16_16_UINT: case FMT6_16_16_SINT:
                case FMT6_32_FLOAT: case FMT6_32_UINT: case FMT6_32_SINT:
                    texel_bytes = 4; break;
                case FMT6_16_16_16_16_UNORM: case FMT6_16_16_16_16_SNORM:
                case FMT6_16_16_16_16_FLOAT: case FMT6_16_16_16_16_UINT: case FMT6_16_16_16_16_SINT:
                case FMT6_32_32_FLOAT: case FMT6_32_32_UINT: case FMT6_32_32_SINT:
                    texel_bytes = 8; break;
                case FMT6_32_32_32_32_FLOAT: case FMT6_32_32_32_32_UINT: case FMT6_32_32_32_32_SINT:
                    texel_bytes = 16; break;
                default: return false;
                }
                if (!d[2] || d[2] >= (1u << 29) || (d[4] & ~A8XX_TEX_MEMOBJ_4_SRGB) || !zero(d.subspan(5)))
                    return false;
                alignment = std::min(texel_bytes, 4u);
                slot.data_bytes = uint64_t(d[2]) * texel_bytes;
            } else {
                const auto width = d[2] & A8XX_TEX_MEMOBJ_2_WIDTH__MASK;
                const auto height = (d[2] & A8XX_TEX_MEMOBJ_2_HEIGHT__MASK) >> A8XX_TEX_MEMOBJ_2_HEIGHT__SHIFT;
                const auto pitch_bits = d[6] & A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET__MASK;
                const auto tile = d[4] & A8XX_TEX_MEMOBJ_4_TILE_MODE__MASK;
                const uint64_t layer_stride = uint64_t(d[7] & A8XX_TEX_MEMOBJ_7_ARRAY_SLICE_OFFSET__MASK) << 12;
                const uint64_t layers = type == A6XX_TEX_CUBE ? uint64_t(depth) * 6 : depth;
                const auto rows = uint64_t(height) * (pitch_bits / 8);
                if (!width || !height || (d[2] >> 30) == 3 || pitch_bits % 8 || pitch_bits / 8 < width ||
                    (tile != TILE6_LINEAR && tile != TILE6_2 && tile != TILE6_3) ||
                    type > A6XX_TEX_3D || (layers > 1 && layer_stride < rows) ||
                    (d[7] & ~(A8XX_TEX_MEMOBJ_7_ARRAY_SLICE_OFFSET__MASK | A8XX_TEX_MEMOBJ_7_MIN_ARRAY_SLIZE_OFFSET__MASK)) ||
                    (d[9] & ~A8XX_TEX_MEMOBJ_9_MIN_LOD_CLAMP__MASK) || (d[4] & A8XX_TEX_MEMOBJ_4_PRT_EN))
                    return false;
                slot.data_bytes = rows + layer_stride * (layers - 1);
                if (d[4] & A8XX_TEX_MEMOBJ_4_FLAG) {
                    const auto flag_pitch = (d[5] & A8XX_TEX_MEMOBJ_5_FLAG_BUFFER_PITCH__MASK) >>
                                            A8XX_TEX_MEMOBJ_5_FLAG_BUFFER_PITCH__SHIFT;
                    const auto flag_height = d[8] >> A8XX_TEX_MEMOBJ_8_FLAG_BUFFER_LOGH__SHIFT;
                    const uint64_t flag_stride = uint64_t(d[8] & A8XX_TEX_MEMOBJ_8_FLAG_ARRAY_PITCH__MASK) << 12;
                    slot.flag_address = (d[4] & A8XX_TEX_MEMOBJ_4_FLAG_LO__MASK) |
                                        (uint64_t(d[5] & A8XX_TEX_MEMOBJ_5_FLAG_HI__MASK) << 32);
                    const uint64_t min_flag_height = flag_height ? ((UINT64_C(1) << (flag_height - 1)) + 1) : UINT64_C(1);
                    const uint64_t flag_rows = (uint64_t(flag_pitch) << 6) * min_flag_height;
                    if (tile == TILE6_LINEAR || !flag_rows || (layers > 1 && flag_stride < flag_rows) ||
                        (d[5] & ~(A8XX_TEX_MEMOBJ_5_FLAG_HI__MASK | A8XX_TEX_MEMOBJ_5_FLAG_BUFFER_PITCH__MASK |
                                  A8XX_TEX_MEMOBJ_5_MUTABLEEN | A8XX_TEX_MEMOBJ_5_ALL_SAMPLES_CENTER)) ||
                        (d[8] & ~(A8XX_TEX_MEMOBJ_8_FLAG_ARRAY_PITCH__MASK | A8XX_TEX_MEMOBJ_8_FLAG_BUFFER_LOGW__MASK |
                                  A8XX_TEX_MEMOBJ_8_FLAG_BUFFER_LOGH__MASK)))
                        return false;
                    slot.flag_bytes = flag_rows + flag_stride * (layers - 1);
                    const auto flags = locate(slot.flag_address, slot.flag_bytes, 64, slot.kind == 2);
                    if (!flags)
                        return false;
                    slot.flag_handle = flags->handle;
                    slot.flag_offset = flags->offset;
                } else if ((d[4] & A8XX_TEX_MEMOBJ_4_FLAG_LO__MASK) || d[8] ||
                           (d[5] & ~(A8XX_TEX_MEMOBJ_5_MUTABLEEN | A8XX_TEX_MEMOBJ_5_ALL_SAMPLES_CENTER))) {
                    return false;
                }
            }
            const auto data = locate(slot.data_address, slot.data_bytes, alignment, slot.kind == 2);
            if (!data)
                return false;
            slot.data_handle = data->handle;
            slot.data_offset = data->offset;
            if (slot.flag_bytes && slot.flag_handle == slot.data_handle &&
                (slot.flag_offset <= slot.data_offset ? slot.flag_bytes > slot.data_offset - slot.flag_offset :
                                                       slot.data_bytes > slot.flag_offset - slot.data_offset))
                return false;
        } else {
            return false;
        }
        result.slots.push_back(slot);
    }
    out = std::move(result);
    return true;
}

// Barrier counts cover the primary stream inside the Metal endpoint wrapper.
// Capture and dwords cover the submitted primary. Nested IBs and retention NOPs are excluded.
// The final timestamp clean is distinct from a plain CACHE_CLEAN event.
struct MockPm4Stats {
    std::vector<uint32_t>* capture = nullptr;
    uint64_t unretained_slabs = 0;
    uint64_t ibs = 0, dwords = 0, clean = 0, invalidate = 0, cche = 0;
    uint64_t idle = 0, me = 0, flush = 0, timestamps = 0, counter_reads = 0;
    uint64_t timestamp_queries = 0;
    uint64_t walked = 0; // submissions StreamWalk.hpp followed to their end
};

// The caller owns the counters for the lifetime of the transport.
std::shared_ptr<Transport> make_counting_mock(MockOptions options, MockPm4Stats& stats);

} // namespace piano::a830::detail
