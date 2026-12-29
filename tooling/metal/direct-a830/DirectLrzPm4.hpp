// SPDX-License-Identifier: MIT
#pragma once

#include "DirectLrz.hpp"
#include "RegisterPack.hpp"
#include "tiler/GmemPass.hpp"

#include <bit>

namespace piano::a830::lrz {

template<class Writer>
void disable(Writer& out)
{
    out.reg(GRAS_LRZ_CNTL(A8XX, 0));
    out.reg(GRAS_LRZ_CNTL2(A8XX, 0));
    out.reg(A6XX_RB_LRZ_CNTL(0));
    out.reg(RB_LRZ_CNTL2(A8XX, 0)); // A830's A8XX initialization table.
    // Turnip's null-image state, including the two 64-bit bases.
    out.registers(__GRAS_LRZ_BUFFER_BASE<A8XX>({}).reg, {0, 0, 0, 0, 0});
    out.reg(GRAS_LRZ_DEPTH_BUFFER_INFO(A8XX));
    out.reg(GRAS_LRZ_CB_CNTL(A8XX));
    out.reg(GRAS_LRZ_BUFFER_SLICE_PITCH(A8XX));
    out.reg(A6XX_GRAS_LRZ_VIEW_INFO(0));
}

inline float clear_depth(const tiler::Attachment& depth)
{
    if (depth.format == tiler::Format::Depth16)
        return float(depth.clear[0] & 0xffff) / 65535.0f;
    if (depth.format == tiler::Format::Depth24Stencil8)
        return float(depth.clear[0] & 0xffffff) / 16777215.0f;
    return std::bit_cast<float>(depth.clear[0]);
}

inline bool can_clear(const tiler::Attachment& depth)
{
    const auto clear = clear_depth(depth);
    return depth.load == tiler::LoadAction::Clear && (depth.clear_mask & 1) &&
           clear >= 0.0f && clear <= 1.0f;
}

// write: the draw writes depth. feed: and what it writes may reject the draws in front of it.
inline uint32_t draw_control(uint8_t compare, bool write, bool feed = true)
{
    const bool greater = compare == uint8_t(FUNC_GREATER) || compare == uint8_t(FUNC_GEQUAL);
    return uint32_t(GRAS_LRZ_CNTL(A8XX, .enable = true, .lrz_write = write && feed, .greater = greater,
                                  .z_write_enable = write, .dir = greater ? LRZ_DIR_GE : LRZ_DIR_LE,
                                  .dir_write = write, .z_func = adreno_compare_func(compare)).value);
}

template<class Writer>
void buffer(Writer& out, const tiler::Pass& pass, uint64_t base, const Layout& layout)
{
    const auto format = pass.depth->format;
    const auto depth_format = format == tiler::Format::Depth16 ? DEPTH6_16 :
        format == tiler::Format::Depth24Stencil8 ? DEPTH6_24_8 : DEPTH6_32;
    const auto fc = base + 2ull * layout.buffer_bytes;
    out.registers(__GRAS_LRZ_BUFFER_BASE<A8XX>({}).reg, {uint32_t(base), uint32_t(base >> 32),
                  uint32_t(fc), uint32_t(fc >> 32)});
    out.reg(GRAS_LRZ_BUFFER_PITCH(A8XX, .pitch = layout.pitch, .array_pitch = layout.layer_pitch));
    out.reg(GRAS_LRZ_DEPTH_BUFFER_INFO(A8XX, .depth_format = depth_format));
    out.reg(GRAS_LRZ_CB_CNTL(A8XX, .double_buffer_pitch = layout.buffer_bytes));
    out.reg(GRAS_LRZ_BUFFER_SLICE_PITCH(A8XX, layout.slice_pitch));
    out.reg(A6XX_GRAS_LRZ_VIEW_INFO(.layer_count = pass.layers));
}

template<class Writer>
void controls_for_event(Writer& out)
{
    out.reg(GRAS_LRZ_CNTL(A8XX, .enable = true));
    out.reg(GRAS_LRZ_CNTL2(A8XX, .disable_on_wrong_dir = true, .fc_enable = true));
}

template<class Writer>
void clear(Writer& out, const tiler::Pass& pass, uint64_t base, const Layout& layout)
{
    // As at Turnip context init. Each pass may get a recycled BO or run
    // after a discarded job, so no LRZ cache contents are carried forward.
    out.event(LRZ_CACHE_INVALIDATE);
    buffer(out, pass, base, layout);
    controls_for_event(out);
    out.reg(GRAS_LRZ_DEPTH_CLEAR(A8XX, clear_depth(*pass.depth)));
    out.event(LRZ_CLEAR);
    out.packet(CP_WAIT_FOR_IDLE);
}

template<class Writer>
void flush(Writer& out, const tiler::Pass& pass, uint64_t base, const Layout& layout)
{
    buffer(out, pass, base, layout);
    controls_for_event(out);
    out.event(LRZ_CACHE_FLUSH);
    out.packet(CP_WAIT_FOR_IDLE);
    disable(out);
}

// Each optional PM4 section occupies the same space when invalidated before
// submission. Replacing its first header bypasses the entire section.
inline void skip_when_disabled(std::vector<Patch>& patches, size_t start, size_t end)
{
    if (end > start + 1)
        patches.push_back({start, pm4_pkt7_hdr(CP_NOP, end - start - 1)});
}

template<class Writer>
void mode_register(Writer& out, std::vector<Patch>& patches, bool enabled,
                   fd_reg_pair disabled, fd_reg_pair active)
{
    if (enabled)
        patches.push_back({out.size() + 1, uint32_t(disabled.value)});
    out.reg(enabled ? active : disabled);
}

} // namespace piano::a830::lrz
