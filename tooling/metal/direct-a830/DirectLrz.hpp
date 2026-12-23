// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace piano::a830::lrz {

struct Layout {
    uint32_t pitch; // Bytes.
    uint32_t slice_pitch, layer_pitch, buffer_bytes;
    uint32_t fc_slice_pitch, fc_layer_pitch, fc_full_bytes, fc_bytes;
    uint32_t total_bytes;

    uint32_t first_uncovered(uint32_t layer) const
    {
        const auto offset = layer * fc_layer_pitch;
        if (offset >= fc_bytes)
            return 0;
        return std::min((fc_bytes - offset) / fc_slice_pitch * slice_pitch, layer_pitch);
    }
};

inline constexpr uint32_t a830_slices = 3;
inline constexpr uint32_t fc_ram_bytes = 2048;
inline constexpr uint32_t fc_storage_bytes = 6 * fc_ram_bytes + 4096 + 2 * 8096;

// Mesa tu_pack_float32_for_unorm_depth, specialized for the Z16 backing.
// The caller has already checked that depth is in [0, 1].
inline uint16_t uncovered_clear_code(float depth)
{
    return uint16_t(double(depth) * 65535.0 + 0.5 + 1.0 / 65536.0);
}

// Mesa fdl6_lrz_layout_init<A8XX>, using the A830 row of the block table
// and an allocation that starts at offset zero and backs only this view.
inline std::optional<Layout> layout(uint32_t width, uint32_t height, uint32_t samples, uint32_t layers)
{
    const auto div_up = [](uint64_t n, uint32_t d) { return (n + d - 1) / d; };
    const auto align = [&](uint64_t n, uint32_t a) { return div_up(n, a) * a; };
    if (!width || !height || !layers || layers >= (1u << 11) ||
        (samples != 1 && samples != 2 && samples != 4 && samples != 8))
        return {};
    const uint32_t block_width = samples < 4 ? 192 : 96;
    const uint32_t block_height = 128 / (samples == 4 ? 2 : samples >= 8 ? 4 : samples);
    const auto pitch = align(div_up(width, block_width) * 8, 32) * 2;
    const auto rows = div_up(height, block_height) * 16;
    if (pitch / 64 >= (1u << 8) || rows * a830_slices * layers > (1u << 14))
        return {};
    const auto slice = pitch * rows;
    const auto layer = slice * a830_slices;
    const auto buffer = layer * layers;
    const auto total = 2 * buffer + fc_storage_bytes;
    if (layer / 256 >= (1u << 19) || total > UINT32_MAX)
        return {};
    const auto fc_slice = align(slice * 2 / 256, 256) / 8;
    const auto fc_layer = align(fc_slice * a830_slices, 64);
    const auto fc_full = fc_layer * layers;
    return Layout{uint32_t(pitch), uint32_t(slice), uint32_t(layer), uint32_t(buffer),
                  uint32_t(fc_slice), uint32_t(fc_layer), uint32_t(fc_full),
                  uint32_t(std::min<uint64_t>(fc_full, fc_ram_bytes)), uint32_t(total)};
}

struct Patch {
    size_t word;
    uint32_t disabled;
};

} // namespace piano::a830::lrz
