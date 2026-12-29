// SPDX-License-Identifier: MIT
#pragma once

#include "DirectRenderEngine.hpp"

namespace piano::a830::render::detail {

struct LrzDraw {
    rop::CompareFunction compare;
    bool depth_write;
    bool stencil_write, stencil_may_kill;
    bool depth_export, coverage, side_effects, attachment_feedback;
    bool color_write, partial_color_write;
    bool depth_bounds = false; // Direct's ROP has no depth-bounds state.
};

// A binning pass may reject work using depth written by later draws. Only
// keep the optimization when those writes represent the real render pass.
//
// A draw that writes depth but not all of the colors needs what is behind it:
// from it on no draw may feed LRZ, while the draws in front of it still do and
// all of them are still tested. Turnip's tu_lrz_disable_write_for_rp.
struct LrzDraws {
    bool writes = true; // the last added draw, and those after it, may feed LRZ

    LrzReason add(const LrzDraw& draw)
    {
        using C = rop::CompareFunction;
        const bool less = draw.compare == C::Less || draw.compare == C::LessEqual;
        const bool greater = draw.compare == C::Greater || draw.compare == C::GreaterEqual;
        if (!less && !greater)
            return LrzReason::Compare;
        if (direction && *direction != greater)
            return LrzReason::Direction;
        direction = greater;
        if (draw.stencil_write)
            return LrzReason::StencilWrite;
        if (draw.depth_export)
            return LrzReason::DepthExport;
        if (draw.depth_bounds)
            return LrzReason::DepthBounds;
        if (draw.side_effects)
            return LrzReason::ShaderSideEffects;
        if (draw.attachment_feedback)
            return LrzReason::AttachmentFeedback;
        stencil_kill |= draw.stencil_may_kill;
        if (draw.depth_write && writes) {
            if (stencil_kill)
                return LrzReason::StencilTest;
            if (draw.coverage)
                return LrzReason::Coverage;
            if (draw.partial_color_write || (color_written && !draw.color_write)) {
                if (!fed) // LRZ would hold no more than the clear.
                    return LrzReason::ColorWrites;
                writes = false;
            }
            fed = true;
        }
        color_written |= draw.color_write;
        return LrzReason::On;
    }

private:
    std::optional<bool> direction;
    bool color_written = false;
    bool fed = false;
    bool stencil_kill = false;
};

} // namespace piano::a830::render::detail
