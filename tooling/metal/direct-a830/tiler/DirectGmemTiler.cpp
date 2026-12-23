// SPDX-License-Identifier: MIT
#include "GmemPass.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <utility>

namespace piano::a830::tiler {
namespace {

using namespace pass_detail;

constexpr uint32_t grid_max_w = 16416, grid_max_h = 16384;
constexpr uint32_t blit_align_w = 16, blit_align_h = 4;

constexpr uint32_t div_up(uint32_t value, uint32_t divisor)
{
    return value / divisor + uint32_t(value % divisor != 0);
}

constexpr uint32_t align_up(uint32_t value, uint32_t alignment)
{
    return div_up(value, alignment) * alignment;
}

bool valid_pass(const Pass& pass)
{
    const Rect r = area(pass);
    if (pass.width > max_extent || pass.height > max_extent || !pass.layers ||
        pass.layers > 2048 || (pass.samples != 1 && pass.samples != 2 && pass.samples != 4 &&
                               pass.samples != 8) ||
        r.x > pass.width || r.y > pass.height ||
        r.width > pass.width - r.x || r.height > pass.height - r.y)
        return false;
    for (uint32_t id = 0; id <= stencil_id; ++id) {
        const auto& att = attachment(pass, id);
        if (!att)
            continue;
        const uint32_t format_id = (att->format == Format::Depth32Float || att->format == Format::Depth16 ||
                                    att->format == Format::Depth24Stencil8) ? depth_id :
                                   att->format == Format::Stencil8 ? stencil_id : 0;
        if ((id < depth_id ? format_id != 0 : format_id != id) ||
            !format_info(att->format).cpp || att->load > LoadAction::Clear ||
            att->store > StoreAction::StoreAndMultisampleResolve ||
            (resolves(att->store) && pass.samples == 1) ||
            // tu_formats.cc: 8x stops at 64 bits per sample (128-bit formats have no 8x mode).
            (pass.samples == 8 && format_info(att->format).cpp > 8))
            return false;
    }
    return true;
}

Plan fallback(Fallback reason)
{
    Plan result;
    result.use_sysmem = true;
    result.fallback = reason;
    return result;
}

// tu_render_pass_gmem_config and tu_tiling_config_update_tile_layout.
// On A830 the pinned usable_gmem_size_gmem already excludes both CCUs.
// Reserving both keeps the event path and all cache addresses disjoint.
uint32_t allocate_planes(const Pass& pass, Plan& p, uint32_t& align_w, uint32_t& align_h)
{
    uint32_t total_cpp = 0;
    uint32_t min_cpp = std::numeric_limits<uint32_t>::max();
    for (uint32_t id = 0; id < p.planes.size(); ++id) {
        if (const auto& att = attachment(pass, id)) {
            auto& plane = p.planes[id];
            plane.bytes_per_pixel = format_info(att->format).cpp * pass.samples;
            total_cpp += plane.bytes_per_pixel;
            min_cpp = std::min(min_cpp, plane.bytes_per_pixel);
        }
    }
    if (!total_cpp)
        return 1024 * 1024;

    const uint32_t block_shift = min_cpp == 1 ? 2 : 3;
    if (min_cpp == 1)
        align_w *= 2;
    if (pass.layers > 1) {
        const uint32_t low_bit = uint32_t(std::countr_zero(align_w * align_h * min_cpp));
        if (low_bit < 12)
            align_h <<= 12 - low_bit;
    }

    uint32_t budget = carve().depth / gmem_block_bytes;
    uint32_t offset = 0;
    uint32_t pixels = std::numeric_limits<uint32_t>::max();
    for (auto& plane : p.planes) {
        const uint32_t cpp = plane.bytes_per_pixel;
        if (!cpp)
            continue;
        const uint32_t alignment = std::max(1u, cpp >> block_shift);
        const uint32_t blocks = std::max((budget * cpp / total_cpp) & ~(alignment - 1), alignment);
        if (blocks > budget)
            return 0;
        budget -= blocks;
        total_cpp -= cpp;
        plane.offset = offset;
        plane.bytes = blocks * gmem_block_bytes;
        offset += plane.bytes;
        pixels = std::min(pixels, plane.bytes / cpp);
    }
    return pixels;
}

void choose_tiles(const Pass& pass, Plan& p, uint32_t align_w, uint32_t align_h, uint32_t pixels)
{
    const uint32_t max_w = std::min({grid_max_w, pass.max_tile_width, align_up(pass.width, align_w)});
    const uint32_t max_h = std::min({grid_max_h, pass.max_tile_height, align_up(pass.height, align_h)});
    uint32_t best_count = std::numeric_limits<uint32_t>::max();
    uint32_t best_aspect = best_count;
    for (uint32_t w = align_w; w <= max_w; w += align_w) {
        uint32_t h = std::min(max_h, pixels / (w * pass.layers));
        h -= h % align_h;
        if (!h)
            continue;
        const uint32_t count_x = div_up(pass.width, w);
        const uint32_t count_y = div_up(pass.height, h);
        h = align_up(div_up(pass.height, count_y), align_h);
        const uint32_t count = count_x * count_y;
        const uint32_t aspect = std::max(w, h) - std::min(w, h);
        if (count < best_count || (count == best_count && aspect < best_aspect)) {
            best_count = count;
            best_aspect = aspect;
            p.tile_width = w;
            p.tile_height = h;
            p.tiles_x = count_x;
            p.tiles_y = count_y;
        }
    }
}

// Gen8 has 32 VSC pipes and a 32-bit absolute visibility mask per pipe.
bool choose_pipes(Plan& p)
{
    constexpr uint32_t bins_per_pipe = 32;
    if (p.tiles_x * p.tiles_y > num_vsc_pipes * bins_per_pipe)
        return false;

    uint32_t best_area = bins_per_pipe + 1;
    uint32_t best_aspect = bins_per_pipe;
    for (uint32_t w = 1; w <= std::min(bins_per_pipe, p.tiles_x); ++w) {
        for (uint32_t h = 1; h <= std::min(bins_per_pipe / w, p.tiles_y); ++h) {
            const uint32_t nx = div_up(p.tiles_x, w), ny = div_up(p.tiles_y, h);
            const uint32_t aspect = std::max(w, h) - std::min(w, h);
            if (nx * ny > num_vsc_pipes || w * h > best_area ||
                (w * h == best_area && aspect >= best_aspect))
                continue;
            best_area = w * h;
            best_aspect = aspect;
            p.pipe_w = w;
            p.pipe_h = h;
            p.pipes_x = nx;
            p.pipes_y = ny;
        }
    }
    if (!p.pipe_w)
        return false;

    for (uint32_t y = 0; y < p.pipes_y; ++y) {
        for (uint32_t x = 0; x < p.pipes_x; ++x) {
            const uint32_t start_x = x * p.pipe_w;
            const uint32_t start_y = y * p.pipe_h;
            p.pipes[y * p.pipes_x + x] = {start_x, start_y, std::min(p.pipe_w, p.tiles_x - start_x),
                                                           std::min(p.pipe_h, p.tiles_y - start_y)};
        }
    }
    return true;
}

bool transfer_needs_fallback(const Pass& pass, Rect r)
{
    const bool unaligned_store = r.x % blit_align_w || r.y % blit_align_h ||
        ((r.x + r.width) % blit_align_w && r.x + r.width != pass.width) ||
        ((r.y + r.height) % blit_align_h && r.y + r.height != pass.height);
    for (uint32_t id = 0; id <= stencil_id; ++id) {
        const auto& att = attachment(pass, id);
        if (!att || att->store == StoreAction::DontCare)
            continue;
        if (unaligned_store || (resolves(att->store) && resolve_2d(att->format) &&
            att->resolve.row_pitch < pass.width * format_info(att->format).cpp))
            return true;
    }
    return false;
}

bool bandwidth_prefers_sysmem(const Pass& pass, Rect r)
{
    if (!pass.tune_bandwidth || pass.reads_own_attachments || pass.sysmem_single_primitive ||
        pass.multisampled_render_to_single_sampled || pass.latency_sensitive)
        return false;

    uint64_t gmem = 0, sysmem = 0;
    for (uint32_t id = 0; id <= stencil_id; ++id) {
        const auto& att = attachment(pass, id);
        if (!att)
            continue;
        if (!att->backing.range.iova && !uses_backing(*att) && !resolves(att->store))
            return false;
        const uint32_t cpp = format_info(att->format).cpp;
        if (att->load == LoadAction::Load || preserve_aspect(*att))
            gmem += cpp * pass.samples;
        if (stores(att->store))
            gmem += cpp * pass.samples;
        if (resolves(att->store)) {
            gmem += cpp;
            sysmem += cpp * (pass.samples + 1);
        }
        if (att->load == LoadAction::Clear)
            sysmem += cpp * pass.samples;
    }

    const uint64_t pixels = uint64_t(r.width) * r.height;
    // Cancel the bandwidth model's common draw term before multiplying it.
    // The result favors SYSMEM on ties and cannot overflow on large draw estimates.
    if (sysmem * pixels * 10 <= gmem * pixels * 11)
        return true;
    if (pass.draw_count >= 5)
        return false;
    return pass.draw_count == 0 ||
           pass.draw_bytes >= (sysmem * pixels * 10 - gmem * pixels * 11 + 8) / 9;
}

} // namespace

std::optional<VscLayout> vsc_layout(uint32_t draw_pitch, uint32_t prim_pitch)
{
    constexpr uint32_t table_bytes = num_vsc_pipes * sizeof(uint32_t);
    const uint64_t draw_offset = uint64_t(prim_pitch) * num_vsc_pipes;
    const uint64_t draw_size_offset = draw_offset + uint64_t(draw_pitch) * num_vsc_pipes;
    const uint64_t visibility_offset = draw_size_offset + table_bytes;
    const uint64_t bytes = visibility_offset + table_bytes;
    if (draw_pitch <= vsc_pad || prim_pitch <= vsc_pad ||
        draw_pitch % vsc_pad || prim_pitch % vsc_pad || bytes > UINT32_MAX)
        return {};
    return VscLayout{draw_pitch, prim_pitch, uint32_t(bytes), 0, uint32_t(draw_offset),
                     uint32_t(draw_size_offset), uint32_t(visibility_offset)};
}

std::optional<VscLayout> grow_vsc(const VscLayout& previous, uint32_t draw_overflow,
                                  uint32_t prim_overflow)
{
    if (!vsc_layout(previous.draw_pitch, previous.prim_pitch))
        return {};
    const auto grow = [](uint32_t pitch, uint32_t overflow) -> uint32_t {
        return overflow >= pitch ? 2 * (pitch - vsc_pad) + vsc_pad : pitch;
    };
    return vsc_layout(grow(previous.draw_pitch, draw_overflow),
                      grow(previous.prim_pitch, prim_overflow));
}

std::optional<Plan> plan(const Pass& pass)
{
    if (!valid_pass(pass))
        return {};
    const Rect r = area(pass);
    if (!r.width || !r.height)
        return fallback(Fallback::Empty);
    if (pass.force_sysmem)
        return fallback(Fallback::Requested);
    if (pass.texture_feedback || pass.dynamic_feedback)
        return fallback(Fallback::Feedback);
    if (pass.non_framebuffer_barrier)
        return fallback(Fallback::Barrier);
    if (pass.tessellation)
        return fallback(Fallback::Tessellation);

    Plan p;
    uint32_t align_w = tile_align_w, align_h = tile_align_h;
    const uint32_t pixels = allocate_planes(pass, p, align_w, align_h);
    choose_tiles(pass, p, align_w, align_h, pixels);
    if (!p.tile_width)
        return fallback(Fallback::Capacity);
    const bool requires_binning = pass.transform_feedback || pass.primitive_query;
    // More bins than the VSC pipes carry cannot be binned (tu_util.cc
    // binning_possible). A multisampled pass renders those bins unbinned as
    // Turnip does: SYSMEM would move every sample through memory and resolve
    // in a second step. A single-sample pass keeps the SYSMEM fallback.
    const bool unbinned_msaa = pass.samples > 1 && !requires_binning && pass.binning != Binning::Enabled;
    if (p.tiles_x * p.tiles_y > num_vsc_pipes * 32 && !unbinned_msaa)
        return fallback(Fallback::Visibility);

    const auto configure_binning = [&](Plan& candidate) {
        const bool possible = choose_pipes(candidate);
        candidate.hw_binning = possible && pass.binning != Binning::Disabled &&
            (candidate.tiles_x * candidate.tiles_y > 2 || requires_binning || pass.binning == Binning::Enabled);
        return (possible || candidate.tiles_x * candidate.tiles_y <= 2 ||
                pass.binning == Binning::Disabled || unbinned_msaa) &&
               (!(requires_binning || pass.binning == Binning::Enabled) || candidate.hw_binning);
    };
    if (!configure_binning(p))
        return fallback(Fallback::Visibility);

    if (pass.tile_divisor > 1 && !pass.reads_own_attachments) {
        Plan divided = p;
        divided.tile_width = std::max(align_w, p.tile_width / pass.tile_divisor / align_w * align_w);
        divided.tile_height = std::max(align_h, p.tile_height / pass.tile_divisor / align_h * align_h);
        divided.tiles_x = div_up(pass.width, divided.tile_width);
        divided.tiles_y = div_up(pass.height, divided.tile_height);
        divided.pipe_w = divided.pipe_h = divided.pipes_x = divided.pipes_y = 0;
        divided.pipes = {};
        if (divided.tiles_x * divided.tiles_y <= 100 && configure_binning(divided))
            p = divided;
    }
    for (auto& plane : p.planes)
        plane.layer_stride = p.tile_width * p.tile_height * plane.bytes_per_pixel;

    if (transfer_needs_fallback(pass, r))
        return fallback(Fallback::Transfer);
    if (bandwidth_prefers_sysmem(pass, r))
        return fallback(Fallback::Bandwidth);
    return p;
}

} // namespace piano::a830::tiler
