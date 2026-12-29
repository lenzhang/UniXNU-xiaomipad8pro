// SPDX-License-Identifier: MIT
#include "DirectGmemTiler.hpp"
#include "GmemPass.hpp"
#include "../pm4.hpp"

#include "fd6_hw.h"
#include "freedreno_pm4.h"

#include <algorithm>
#include <array>
#include <bit>
#include <iostream>
#include <map>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

using namespace piano::a830::tiler;
using piano::a830::detail::Packet;
using piano::a830::detail::read_packet;

namespace {

constexpr uint64_t base = 0x1234000000;
unsigned checks = 0;

void check(bool condition, std::string_view message)
{
    ++checks;
    if (!condition)
        throw std::runtime_error(std::string(message));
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

Resources resources()
{
    return {.binning_ib = {base + 0x1000, 64}, .draw_ib = {base + 0x2000, 128},
            .vsc = {base + 0x10000, 0x200000}, .vsc_overflow = {base + 0x100, vsc_overflow_bytes}};
}

Surface surface(uint32_t layer_count, uint32_t pitch, uint32_t rows, uint64_t iova, bool tiled = false)
{
    const uint64_t layer_bytes = uint64_t(pitch) * rows;
    return {{iova, layer_bytes * layer_count}, pitch, layer_count > 1 ? layer_bytes : 0, tiled};
}

Pass fixture()
{
    Pass pass{.width = 240, .height = 96, .layers = 2, .samples = 4};
    pass.binning = Binning::Enabled;
    pass.max_tile_width = 96;
    pass.max_tile_height = 64;
    pass.render_area = Rect{16, 4, 224, 88};
    pass.colors[1] = Attachment{
        .format = Format::BGRA8, .load = LoadAction::Load,
        .store = StoreAction::StoreAndMultisampleResolve,
        .backing = surface(pass.layers, 3840, 96, base + 0x400000),
        .resolve = surface(pass.layers, 960, 96, base + 0x500000),
    };
    pass.colors[6] = Attachment{
        .format = Format::RGBA8, .load = LoadAction::Load, .store = StoreAction::Store,
        .backing = surface(pass.layers, 3840, 96, base + 0x600000), .allow_empty_tile_skip = true,
    };
    pass.depth = Attachment{
        .format = Format::Depth32Float, .load = LoadAction::Clear, .store = StoreAction::MultisampleResolve,
        .resolve = surface(pass.layers, 1024, 96, base + 0x700000, true), .clear = {0x3f000000},
    };
    pass.stencil = Attachment{.format = Format::Stencil8, .load = LoadAction::Clear, .clear = {0x7f}};
    return pass;
}

void check_plan(const Pass& pass, const Plan& p)
{
    check(p.tile_width && p.tile_width % 96 == 0 && p.tile_height && p.tile_height % 32 == 0,
          "Gen8 tile alignment");
    check(p.tile_width <= pass.max_tile_width && p.tile_height <= pass.max_tile_height, "tile maximum");
    check((p.tiles_x - 1) * p.tile_width < pass.width && p.tiles_x * p.tile_width >= pass.width &&
          (p.tiles_y - 1) * p.tile_height < pass.height && p.tiles_y * p.tile_height >= pass.height,
          "grid covers the framebuffer");
    check(p.tiles_x * p.tiles_y <= 1024 || (pass.samples > 1 && !p.hw_binning),
          "total tile limit (only an unbinned multisample pass exceeds the VSC bins)");
    uint32_t end = 0;
    for (const auto& plane : p.planes) {
        if (!plane.bytes)
            continue;
        check(plane.offset >= end && plane.offset % 4096 == 0, "nonoverlapping raw GMEM planes");
        check(plane.layer_stride == p.tile_width * p.tile_height * plane.bytes_per_pixel &&
              uint64_t(plane.layer_stride) * pass.layers <= plane.bytes, "layer layout fits allocation");
        check(pass.layers == 1 || plane.layer_stride % 4096 == 0, "layer offsets are page aligned");
        end = plane.offset + plane.bytes;
    }
    check(end <= 835584, "attachments stay below the depth CCU carve");
    if (!p.hw_binning)
        return;

    const auto pipes = p.pipes_x * p.pipes_y;
    check(pipes > 0 && pipes <= 32 && p.pipe_w * p.pipe_h <= 32, "VSC pipe and mask limits");
    std::vector<unsigned> seen(p.tiles_x * p.tiles_y);
    for (uint32_t i = 0; i < pipes; ++i) {
        const auto pipe = p.pipes[i];
        check(pipe.width && pipe.height && pipe.width * pipe.height <= 32 &&
              pipe.x + pipe.width <= p.tiles_x && pipe.y + pipe.height <= p.tiles_y, "VSC pipe fit");
        for (uint32_t y = pipe.y; y < pipe.y + pipe.height; ++y)
            for (uint32_t x = pipe.x; x < pipe.x + pipe.width; ++x)
                ++seen[y * p.tiles_x + x];
    }
    check(std::ranges::all_of(seen, [](unsigned n) { return n == 1; }), "VSC covers each tile once");
}

void planner()
{
    constexpr auto g = carve(), s = carve(true);
    static_assert(g.bytes == 3145728 && g.depth == 835584 && g.color == 2408448 &&
                  g.pos == 2506752 && g.attr == 2654208 && g.bv_pos == 2949120);
    static_assert(s.bytes == 3735552 && s.depth == 0 && s.color == 1572864 &&
                  s.pos == 2359296 && s.attr == 2752512 && s.bv_pos == 3538944);
    const auto vsc = vsc_layout();
    check(vsc && vsc->prim_offset == 0 && vsc->draw_offset == 526336 &&
          vsc->draw_size_offset == 659456 && vsc->visibility_offset == 659584 &&
          vsc->bytes == 659712, "VSC stream and table carve");
    const auto growth = grow_vsc(*vsc, 4160, 16448);
    check(growth && growth->draw_pitch == 8256 && growth->prim_pitch == 32832, "VSC overflow doubles usable bytes");
    check(!vsc_layout(64, 16448) && !vsc_layout(4160, UINT32_MAX), "VSC pitch validation");

    const auto sample = fixture();
    const auto expected = plan(sample);
    check(expected && !expected->use_sysmem && expected->hw_binning, "MSAA GMEM plan");
    check_plan(sample, *expected);

    Pass exact{.width = 96 * 32, .height = 32 * 32, .binning = Binning::Enabled,
               .max_tile_width = 96, .max_tile_height = 32};
    const auto maximum = plan(exact);
    check(maximum && !maximum->use_sysmem && maximum->tiles_x * maximum->tiles_y == 1024, "1024 tile boundary");
    check_plan(exact, *maximum);
    ++exact.width;
    check(plan(exact)->fallback == Fallback::Visibility, "over 1024 tiles");
    check(built(exact, resources()).words.empty(), "fallback emits no partial commands");

    // 8x MSAA (W-158): tile pixels come from the GMEM budget with the doubled
    // bytes per pixel. 6144x4096 is the largest hardware-binned target at the
    // full tile budget (32x32 tiles of 192x128); its extent is budget-derived.
    Pass max8{.width = 6144, .height = 4096, .samples = 8, .binning = Binning::Enabled};
    max8.colors[0] = Attachment{.format = Format::RGBA8, .load = LoadAction::Clear,
                                .store = StoreAction::MultisampleResolve};
    const auto layout8 = plan(max8);
    check(layout8 && !layout8->use_sysmem && layout8->hw_binning &&
          layout8->tiles_x * layout8->tiles_y == 1024, "8x at the largest render target plans GMEM");
    check_plan(max8, *layout8);
    constexpr uint32_t block_bytes = 8 * tile_align_w * tile_align_h;
    const uint32_t budget_blocks = carve().depth / block_bytes;
    const uint32_t cpp8 = 4 * 8, align8 = std::max(1u, cpp8 >> 3);
    const uint32_t blocks8 = std::max((budget_blocks * cpp8 / cpp8) & ~(align8 - 1), align8);
    const uint32_t pixels8 = blocks8 * block_bytes / cpp8;
    const auto& plane8 = layout8->planes[0];
    check(plane8.bytes_per_pixel == 32 && plane8.bytes == blocks8 * block_bytes &&
          layout8->tile_width * layout8->tile_height == pixels8 &&
          uint64_t(layout8->tile_width) * layout8->tile_height * plane8.bytes_per_pixel <= plane8.bytes,
          "8x tile extent is bounded by the hardware GMEM budget");
    Pass max4 = max8;
    max4.samples = 4;
    const auto layout4 = plan(max4);
    check(layout4 && !layout4->use_sysmem && layout4->planes[0].bytes_per_pixel == 16 &&
          layout4->tile_width * layout4->tile_height == 49152 &&
          layout8->tile_width * layout8->tile_height * 2 == layout4->tile_width * layout4->tile_height,
          "8x doubles cpp and halves the budgeted tile pixels against 4x");
    // Two 8x attachments share the budget: RGBA16Float colour and Depth32Float.
    Pass paired{.width = 512, .height = 512, .samples = 8, .binning = Binning::Disabled};
    paired.colors[0] = Attachment{.format = Format::RGBA16Float, .load = LoadAction::Clear,
                                  .store = StoreAction::Store};
    paired.depth = Attachment{.format = Format::Depth32Float, .load = LoadAction::Clear,
                             .store = StoreAction::MultisampleResolve};
    const auto pair = plan(paired);
    check(pair && !pair->use_sysmem && pair->planes[0].bytes_per_pixel == 64 &&
          pair->planes[8].bytes_per_pixel == 32 && pair->planes[0].offset == 0 &&
          pair->planes[8].offset >= pair->planes[0].bytes &&
          pair->planes[0].bytes + pair->planes[8].bytes <= carve().depth &&
          pair->tile_width * pair->tile_height * 64 <= pair->planes[0].bytes &&
          pair->tile_width * pair->tile_height * 32 <= pair->planes[8].bytes &&
          pair->tile_width * pair->tile_height == 6144,
          "8x colour and depth planes split the GMEM budget");
    check_plan(paired, *pair);

    // More 8x bins than the 32 VSC pipes carry: a multisample pass has no
    // SYSMEM path, so it renders GMEM tiles without hardware binning
    // (tu_util.cc binning_possible). The panel (3200x2136) with two
    // RGBA16Float colours and Depth32Float + Stencil8 at 8x needs 168 bytes
    // per pixel; the largest Metal target (16384x16384) needs 10923 bins.
    Pass panel{.width = 3200, .height = 2136, .samples = 8};
    for (uint32_t i : {0u, 1u})
        panel.colors[i] = Attachment{.format = Format::RGBA16Float, .load = LoadAction::Clear,
                                     .store = StoreAction::MultisampleResolve,
                                     .resolve = surface(1, 3200 * 8, 2136, base + 0x10000000 * (i + 1))};
    panel.depth = Attachment{.format = Format::Depth32Float, .load = LoadAction::Clear};
    panel.stencil = Attachment{.format = Format::Stencil8, .load = LoadAction::Clear};
    const auto unbinned = plan(panel);
    check(unbinned && !unbinned->use_sysmem && !unbinned->hw_binning &&
          unbinned->tiles_x * unbinned->tiles_y > 1024 &&
          unbinned->planes[0].bytes_per_pixel == 64 && unbinned->planes[8].bytes_per_pixel == 32 &&
          unbinned->planes[9].bytes_per_pixel == 8,
          "8x panel pass beyond the VSC bins plans unbinned GMEM");
    check_plan(panel, *unbinned);
    for (const auto& plane : unbinned->planes)
        check(uint64_t(unbinned->tile_width) * unbinned->tile_height * plane.bytes_per_pixel <= plane.bytes,
              "unbinned 8x tile fits each budgeted plane");
    const auto panel_stream = built(panel, resources());
    check(panel_stream.error == BuildError::None && !panel_stream.words.empty() &&
          !panel_stream.layout.hw_binning, "unbinned 8x panel pass builds");
    Pass largest{.width = 16384, .height = 16384, .samples = 8};
    largest.colors[0] = Attachment{.format = Format::RGBA8, .load = LoadAction::Clear,
                                   .store = StoreAction::MultisampleResolve};
    const auto huge = plan(largest);
    check(huge && !huge->use_sysmem && !huge->hw_binning && huge->tiles_x * huge->tiles_y > 10000 &&
          uint64_t(huge->tile_width) * huge->tile_height * 32 <= huge->planes[0].bytes,
          "8x at the largest Metal target sizes its tiles from the GMEM budget");
    check_plan(largest, *huge);
    Pass required = panel;
    required.binning = Binning::Enabled;
    check(plan(required)->fallback == Fallback::Visibility, "8x pass that requires binning keeps the bin limit");
    required = panel;
    required.primitive_query = true;
    check(plan(required)->fallback == Fallback::Visibility, "8x primitive query keeps the bin limit");
    Pass single = largest;
    single.samples = 1;
    single.colors[0]->store = StoreAction::Store;
    const auto single_plan = plan(single);
    check(single_plan && single_plan->use_sysmem && single_plan->fallback == Fallback::Visibility,
          "a single-sample pass over 1024 bins keeps its SYSMEM fallback");
    for (Format wide : {Format::RGBA32Float}) {
        Pass p8{.width = 64, .height = 64, .samples = 8};
        p8.colors[0] = Attachment{.format = wide, .load = LoadAction::Clear};
        check(!plan(p8), "128-bit colour has no 8x GMEM layout");
        p8.samples = 4;
        check(plan(p8).has_value(), "128-bit colour keeps 4x");
    }

    Pass stencil{.width = 137, .height = 91};
    stencil.stencil = Attachment{.format = Format::Stencil8};
    check(plan(stencil)->tile_width % 192 == 0, "single-byte stencil doubles tile width alignment");

    Pass tuned{.width = 128, .height = 64, .samples = 4, .tune_bandwidth = true, .draw_count = 2};
    tuned.colors[0] = Attachment{.load = LoadAction::Clear, .store = StoreAction::MultisampleResolve};
    check(!plan(tuned)->use_sysmem, "small pass with enough transfer savings uses GMEM");
    tuned.draw_bytes = UINT64_MAX;
    check(plan(tuned)->fallback == Fallback::Bandwidth, "small pass with expensive draws stays in sysmem");
    tuned.reads_own_attachments = true;
    check(!plan(tuned)->use_sysmem, "framebuffer-local reads retain GMEM");

    std::mt19937 random(830);
    size_t tiled = 0;
    for (unsigned trial = 0; trial < 512; ++trial) {
        const uint32_t extent = trial % 2 ? 640 : 8000;
        Pass pass{.width = uint32_t(random() % extent + 1), .height = uint32_t(random() % extent + 1),
                  .layers = uint32_t(random() % 8 + 1), .samples = 1u << (random() % 3)};
        pass.tile_divisor = uint32_t(random() % 6 + 1);
        const auto colors = random() % 8;
        for (size_t i = 0; i < colors; ++i)
            pass.colors[i] = Attachment{.format = Format(random() % 5)};
        if (trial % 3 == 0)
            pass.depth = Attachment{.format = Format::Depth32Float};
        if (trial % 4 == 0)
            pass.stencil = Attachment{.format = Format::Stencil8};
        const auto layout = plan(pass);
        check(layout.has_value(), "valid randomized pass");
        if (!layout->use_sysmem) {
            check_plan(pass, *layout);
            ++tiled;
        }
    }
    check(tiled > 200, "randomized test exercises feasible GMEM layouts");
}

struct Transfer {
    uint32_t type, id, offset, gmem_samples, sys_samples, pitch, clear;
    uint64_t address;
    bool sample_zero;
    bool operator==(const Transfer&) const = default;
};

struct Tile {
    uint32_t x, y, scissor_top_left, scissor_bottom_right;
    std::vector<Transfer> before_draw, after_draw;
    bool operator==(const Tile&) const = default;
};

// Interpret only the outer IB. The two indirect buffers are external shader
// command streams and are represented by callbacks in the simulation.
struct Execution {
    std::vector<Tile> tiles;
    uint32_t bin_selects = 0, conditional_blocks = 0;
    uint32_t waits = 0, events = 0;
};

// Decode the packet stream independently of the writer, validating all
// address-bearing tiler packets and tracking tile / resolve-group state.
Execution decode(std::span<const uint32_t> words, const Plan& plan,
                 const Resources& r, bool visible = true, uint32_t overflow = 0)
{
    Execution result;
    std::map<uint32_t, uint32_t> reg;
    const auto vsc = *vsc_layout(r.draw_pitch, r.prim_pitch);
    const uint64_t vsc_vis = r.vsc.iova + vsc.visibility_offset;
    const auto qword = [](std::span<const uint32_t> data) { return uint64_t(data[0]) | (uint64_t(data[1]) << 32); };
    bool in_tile = false, drew = false, resolve_pending = false, closed = false;
    bool saw_binning_start = false, saw_binning_end = false, saw_bv = false, saw_wait = false;
    bool scratch_ready = false, cb_disabled = false, render_cleanup = false, override = false;
    bool all_visible = visible;
    uint32_t thread = 0, scratch_pipe = 0, scratch_slot = 0, condition = 0;
    uint32_t pipe_count = 0, predicates = 0, scratch_count = 0;
    uint32_t expected_pipe = 0, expected_slot = 0;
    while (!words.empty()) {
        const auto size_before = words.size();
        const bool inside_condition = condition != 0;
        Packet p{};
        check(read_packet(words, p) && !closed, "canonical Type4/7 packet in live stream");
        const auto data = p.payload;
        if (inside_condition) {
            const auto count = size_before - words.size();
            check(count <= condition, "conditional block ends on a packet boundary");
            condition -= uint32_t(count);
        }
        if (p.register_write) {
            for (uint32_t i = 0; i < data.size(); ++i)
                reg[p.id + i] = data[i];
            continue;
        }

        switch (p.id) {
        case CP_THREAD_CONTROL:
            check(data.size() == 1 && !(data[0] & ~0x08000003u), "engine uses only inner BR/BV controls");
            thread = data[0] & 3;
            break;
        case CP_SET_MARKER:
            check(data.size() == 1, "marker size");
            switch (data[0]) {
            case 2:
                check(!in_tile && thread == 1 && cb_disabled && !saw_binning_start, "binning marker on BR");
                break;
            case 15:
                check(thread == 2 && saw_bv && !in_tile, "BV end marker follows count increment");
                break;
            case 0x84:
                check(!in_tile && thread == 1 && cb_disabled && (!plan.hw_binning || (saw_wait && scratch_ready)),
                      "GMEM tile starts after the BR wait");
                in_tile = true;
                drew = false;
                override = false;
                result.tiles.push_back({});
                break;
            case 0x85:
                check(plan.hw_binning && !overflow && in_tile && drew, "binned draw ends on the active tile");
                break;
            case 7:
                check(in_tile && !resolve_pending, "tile ends after all groups close");
                in_tile = false;
                break;
            default: throw std::runtime_error("unknown or kernel-owned marker");
            }
            break;
        case CP_SET_PSEUDO_REG:
            check(data.size() == 9 && thread == 1 &&
                  data[0] == VSC_PIPE_DATA_DRAW_BASE && qword(data.subspan(1, 2)) == r.vsc.iova + vsc.draw_offset &&
                  data[3] == VSC_SIZE_BASE && qword(data.subspan(4, 2)) == r.vsc.iova + vsc.draw_size_offset &&
                  data[6] == VSC_PIPE_DATA_PRIM_BASE && qword(data.subspan(7, 2)) == r.vsc.iova, "VSC pseudo-register addresses");
            break;
        case CP_COND_WRITE5: {
            check(data.size() == 8 && saw_binning_end && data[0] == (WRITE_GE | (1u << 8)),
                  "overflow test order, operation and length");
            const uint32_t pipe = pipe_count / 2;
            const bool prim = pipe_count % 2 != 0;
            const uint32_t stride = prim ? r.prim_pitch : r.draw_pitch;
            check(pipe < plan.pipes_x * plan.pipes_y &&
                  data[1] == (prim ? REG_A6XX_VSC_PIPE_DATA_PRIM_SIZE(pipe) : REG_A6XX_VSC_PIPE_DATA_DRAW_SIZE(pipe)) &&
                  data[2] == 0 && data[3] == stride - 64 && data[4] == UINT32_MAX &&
                  qword(data.subspan(5, 2)) == r.vsc_overflow.iova + (prim ? 4 : 0) &&
                  data[7] == (stride | 1u),
                  "bounded per-pipe overflow write");
            ++pipe_count;
            break;
        }
        case CP_REG_TO_MEM:
            check(data.size() == 3 && qword(data.subspan(1, 2)) == vsc_vis &&
                  data[0] == (REG_A6XX_VSC_CHANNEL_VISIBILITY(0) | (32u << 18)), "visibility capture address");
            break;
        case CP_MEM_TO_SCRATCH_MEM: {
            check(data.size() == 4 && saw_wait && data[1] == 0, "BR loads visibility scratch");
            const auto address = qword(data.subspan(2, 2));
            if (!scratch_count) {
                check(data[0] == 2 && address == r.vsc_overflow.iova, "read two overflow status words");
            } else if (scratch_count == 1) {
                check(data[0] == 32 && address == vsc_vis, "copy 32 visibility masks into scratch");
                scratch_ready = true;
            } else {
                check(overflow && scratch_count == 2 && data[0] == 32 &&
                      address == r.vsc_overflow.iova + 8, "overflow installs all-visible masks");
                all_visible = true;
            }
            ++scratch_count;
            break;
        }
        case CP_BV_BR_COUNT_OPS:
            check(data.size() == 1 && data[0] == PIPE_BR_WAIT_FOR_BV && saw_bv && thread == 1, "BR waits for BV");
            saw_wait = true;
            break;
        case CP_SET_BIN_DATA5_OFFSET: {
            check(data.size() == 5 && in_tile && scratch_ready && !overflow, "Gen8 absolute-mask bin selection");
            const uint32_t xy = reg.at(REG_A6XX_RB_WINDOW_OFFSET);
            const uint32_t x = (xy & 0x7fff) / plan.tile_width, y = (xy >> 16) / plan.tile_height;
            check(x < plan.tiles_x && y < plan.tiles_y, "selected tile inside the grid");
            const auto index = std::ranges::find_if(plan.pipes, [x, y](Pipe pipe) {
                return x >= pipe.x && x < pipe.x + pipe.width && y >= pipe.y && y < pipe.y + pipe.height;
            });
            check(index != plan.pipes.end(), "select a tile covered by a pipe");
            expected_pipe = uint32_t(index - plan.pipes.begin());
            expected_slot = (y - index->y) * index->width + x - index->x;
            const uint32_t size = index->width * index->height;
            check(data[0] == (0x10000001 | (size << 16) | (expected_slot << 22)) &&
                  data[1] == (1u << expected_slot) && data[2] == expected_pipe * r.draw_pitch &&
                  data[3] == expected_pipe * 4 && data[4] == expected_pipe * r.prim_pitch,
                  "bin ID, mask and all three VSC offsets");
            ++result.bin_selects;
            break;
        }
        case CP_REG_TEST:
            if (data.size() == 3) {
                check(!in_tile && thread == 1 && data[0] == 0x80000000, "update BR predicates");
                if (data[1] == 4 && data[2] == 0)
                    cb_disabled = true;
                else
                    check(saw_wait && data[1] == 0xc0 && (data[2] == 0x40 || data[2] == 0x80),
                          "select healthy stream or fallback");
                predicates = (predicates & ~data[1]) | (data[2] & data[1]);
                break;
            }
            check(data.size() == 1 && plan.hw_binning && scratch_count, "test uses populated scratch");
            scratch_pipe = data[0] & 0x3f;
            scratch_slot = (data[0] >> 20) & 31;
            if (!in_tile) {
                check(!scratch_ready && scratch_slot == 0 && scratch_pipe < 2, "test each tagged overflow word");
                predicates = (predicates & ~1u) | ((overflow >> scratch_pipe) & 1u);
            } else {
                check(scratch_ready && (overflow || (scratch_pipe == expected_pipe && scratch_slot == expected_slot)) &&
                      (data[0] & A6XX_CP_REG_TEST_0_SKIP_WAIT_FOR_ME), "test this tile's visibility");
                predicates = (predicates & ~1u) | uint32_t(all_visible);
            }
            break;
        case CP_COND_REG_EXEC: {
            check(data.size() == 2 && !inside_condition && (data[0] >> 28) == 1 &&
                  data[1] && data[1] < words.size(), "bounded predicate block");
            const auto predicate = (data[0] >> 18) & 31u;
            if (in_tile && predicate == 0)
                ++result.conditional_blocks;
            if (predicates & (1u << predicate))
                condition = data[1];
            else
                words = words.subspan(data[1]);
            break;
        }
        case CP_INDIRECT_BUFFER: {
            check(data.size() == 3, "IB2 packet size");
            const auto expected = in_tile ? r.draw_ib : r.binning_ib;
            check(thread == 1 && qword(data) == expected.iova && data[2] * 4 == expected.bytes,
                  "IB call stays within supplied BO");
            if (in_tile) {
                check(!drew && !resolve_pending && override == (!plan.hw_binning || bool(overflow)),
                      "each tile draws once with completed loads and safe visibility");
                drew = true;
            } else {
                check(saw_binning_start && !saw_binning_end, "binning IB between VSC events");
            }
            break;
        }
        case CP_EVENT_WRITE7:
            check(!data.empty(), "event has an opcode");
            ++result.events;
            switch (data[0] & 255) {
            case VSC_BINNING_START: {
                const auto dims = reg.at(0x0c02);
                check(plan.hw_binning && data.size() == 1 && !saw_binning_start &&
                      ((dims & 1023) * 32 == plan.tile_width) && ((dims >> 16) * 16 == plan.tile_height) &&
                      reg.at(0x0c06) == ((plan.tiles_x << 1) | (plan.tiles_y << 11)), "VSC grid programmed before binning");
                for (uint32_t i = 0; i < 32; ++i) {
                    const auto pipe = plan.pipes[i];
                    check(reg.at(0x0c10 + i) ==
                          (pipe.x | (pipe.y << 10) | (pipe.width << 20) | (pipe.height << 26)), "VSC pipe record");
                }
                saw_binning_start = true;
                break;
            }
            case VSC_BINNING_END:
                check(data.size() == 1 && saw_binning_start && !saw_binning_end, "VSC end after start");
                saw_binning_end = true;
                break;
            case DUMMY_EVENT:
                if (data.size() == 1) {
                    check(data[0] == 0x10001 && thread == 2 && saw_binning_end && !saw_bv, "BV count event");
                    saw_bv = true;
                } else {
                    check(data.size() == 4 && !in_tile && thread == 1 && data[1] == 5 &&
                          data[2] == 0 && data[3] == 0 &&
                          data[0] == (0x09040001 | (plan.hw_binning ? 0x20000 : 0)), "render resource cleanup");
                    render_cleanup = true;
                }
                break;
            case CCU_RESOLVE: {
                check(in_tile && data.size() == 1 && !resolve_pending, "one event per resolve group");
                const uint32_t operation = reg.at(0x88e3), info = reg.at(0x88d7);
                const uint32_t id = (operation >> 12) & 15, offset = reg.at(0x88d6);
                const uint32_t type = operation & 3;
                check(id < 10 && offset < 3u * 1024 * 1024 && offset % 4096 == 0 &&
                      offset >= plan.planes[id].offset &&
                      offset < plan.planes[id].offset + plan.planes[id].bytes, "raw GMEM transfer offset");
                check(type == 0 || type == 2 || type == 3, "known event operation");
                check(type != 2 || ((operation >> 4) & 15) == 15, "generic clear all components");
                check(((operation & 8) != 0) == (id >= 8), "depth/stencil event selection");
                auto& tile = result.tiles.back();
                const uint32_t xy = reg.at(REG_A6XX_RB_WINDOW_OFFSET);
                tile.x = xy & 0x7fff;
                tile.y = xy >> 16;
                tile.scissor_top_left = reg.at(0x8235);
                tile.scissor_bottom_right = reg.at(0x8236);
                const uint64_t address = reg.at(0x88d8) | (uint64_t(reg.at(0x88d9)) << 32);
                check((type != 2 || !address) && reg.at(0x88dc) == 0 &&
                      reg.at(0x88dd) == 0 && reg.at(0x88de) == 0, "memoryless clear and uncompressed flag state");
                Transfer entry{type, id, offset, 1u << ((reg.at(0x88d5) >> 3) & 3),
                               1u << ((info >> 3) & 3), reg.at(0x88da) * 64,
                               type == 2 ? reg.at(0x88df) : 0, address, bool(operation & 4)};
                check(!r.draw_ib.bytes || (drew ? type == 0 : type != 0), "load and clear before draw, stores after draw");
                (type == 0 ? tile.after_draw : tile.before_draw).push_back(entry);
                resolve_pending = true;
                break;
            }
            case CCU_END_RESOLVE_GROUP:
                check(resolve_pending && data.size() == 1, "close active resolve group");
                resolve_pending = false;
                break;
            case CCU_RESOLVE_CLEAN:
                check(!resolve_pending && data.size() == 1, "clean resolve cache after group close");
                closed = words.empty() && render_cleanup;
                break;
            case CACHE_CLEAN: case CACHE_INVALIDATE7:
            case CCU_CLEAN_COLOR: case CCU_CLEAN_DEPTH:
            case CCU_INVALIDATE_COLOR: case CCU_INVALIDATE_DEPTH:
                check(data.size() == 1, "Gen8 event uses no seqno payload");
                break;
            default: throw std::runtime_error("unexpected event");
            }
            break;
        case CP_SET_DRAW_STATE:
            check(data.size() == 3 && !in_tile && data[0] == ((1u << 17) | (10u << 24)) &&
                  data[1] == 0 && data[2] == 0, "binning constant state cleared");
            break;
        case CP_SET_VISIBILITY_OVERRIDE:
            check(data.size() == 1 && data[0] <= 1, "visibility override");
            override = data[0];
            break;
        case CP_SET_MODE:
        case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_SKIP_IB2_ENABLE_LOCAL:
            check(data.size() == 1 && data[0] <= 1, "mode packet");
            break;
        case CP_WAIT_FOR_IDLE: case CP_WAIT_FOR_ME: case CP_WAIT_MEM_WRITES:
            check(data.empty(), "wait packet");
            ++result.waits;
            break;
        default: throw std::runtime_error("unexpected tiler opcode");
        }
    }
    check(closed && !in_tile && !resolve_pending && !condition, "closed GMEM stream");
    check(!plan.hw_binning || (saw_bv && saw_wait && pipe_count == plan.pipes_x * plan.pipes_y * 2 &&
                              result.bin_selects == (overflow ? 0 : result.tiles.size())), "complete binned lifecycle");
    check(reg.at(0x88e5) == 0x00ccc24cu, "CCU raw-offset encoding");
    check(reg.at(0x9315) == 2654208 && reg.at(0x9317) == 2506752 && reg.at(0x9319) == 2949120,
          "raw VPC offsets inside 3 MiB GMEM");
    for (uint32_t i = 0; i < 8; ++i)
        check(reg.at(0x8827 + i * 8) == plan.planes[i].offset, "MRT raw offset");
    check(reg.at(0x8877) == plan.planes[8].offset && reg.at(0x8886) == plan.planes[9].offset,
          "depth and stencil raw offsets");
    return result;
}

void verify_transfers(const Pass& pass, const Plan& plan, const Execution& execution, bool visible)
{
    check(execution.tiles.size() == 6 && execution.conditional_blocks == 12, "fixture exercises six clipped tiles");
    for (size_t i = 0; i < execution.tiles.size(); ++i) {
        const auto& tile = execution.tiles[i];
        const uint32_t x = uint32_t(i % 3) * 96, y = uint32_t(i / 3) * 64;
        check(tile.x == x && tile.y == y, "one execution per tile in raster order");
        check(tile.scissor_top_left == (std::max(x, 16u) | (std::max(y, 4u) << 16)) &&
              tile.scissor_bottom_right == ((std::min(x + 96, 240u) - 1) |
                                            ((std::min(y + 64, 92u) - 1) << 16)), "edge scissor clips to the render area");
        std::vector<Transfer> before, after;
        for (uint32_t id : {1u, 6u, 8u, 9u}) {
            if (id == 6 && !visible)
                continue;
            const Attachment& att = id == 8 ? *pass.depth : id == 9 ? *pass.stencil : *pass.colors[id];
            for (uint32_t layer = 0; layer < pass.layers; ++layer) {
                const auto offset = plan.planes[id].offset + layer * plan.planes[id].layer_stride;
                const auto add = [&](auto& transfers, uint32_t type, const Surface& surf, uint32_t samples, uint32_t value = 0) {
                    transfers.push_back({type, id, offset, 4, samples, surf.row_pitch, value,
                                         surf.range.iova + layer * surf.layer_stride, id >= 8});
                };
                if (att.load == LoadAction::Load)
                    add(before, 3, att.backing, 4);
                else
                    add(before, 2, {}, 4, att.clear[0]);
                if (id == 1 || id == 8)
                    add(after, 0, att.resolve, 1);
                if (id == 1 || id == 6)
                    add(after, 0, att.backing, 4);
            }
        }
        check(tile.before_draw == before && tile.after_draw == after, "exact per-layer load, clear, store and resolve contract");
    }
}

void packets()
{
    Pass integers{.width = 64, .height = 32};
    integers.colors[0] = Attachment{.format = color_format(13)};
    integers.colors[1] = Attachment{.format = color_format(14)};
    const auto exports = built(integers, {});
    std::span<const uint32_t> mrt_words(exports.words);
    Packet mrt;
    unsigned seen = 0;
    while (!mrt_words.empty()) {
        check(read_packet(mrt_words, mrt), "decode integer targets");
        if (!mrt.register_write) continue;
        for (unsigned i = 0; i < 2; ++i) {
            if (mrt.id != REG_A6XX_SP_PS_MRT_REG(i)) continue;
            check(mrt.payload[0] == (i ? 0x106 : 0x205), "signed and unsigned GMEM exports");
            seen |= 1u << i;
        }
    }
    check(seen == 3, "both integer GMEM exports programmed");

    for (uint32_t format : {10u, 13u, 14u}) {
        Pass resolve{.width = 64, .height = 32, .samples = 4};
        resolve.colors[0] = Attachment{.format = color_format(format), .load = LoadAction::Clear,
            .store = StoreAction::MultisampleResolve, .resolve = surface(1, 64, 32, base)};
        const auto stream = built(resolve, {});
        check(stream.error == BuildError::None && !stream.words.empty(), "R8 resolve encoded");
        const auto events = decode(stream.words, stream.layout, {});
        const auto& store = events.tiles.at(0).after_draw.at(0);
        check(store.gmem_samples == 4 && store.sys_samples == 1 &&
              store.sample_zero == (format != 10), "only integer R8 selects sample zero");
    }

    for (auto [metal, bytes, integer] : {std::tuple{12u, 1u, false}, {25u, 2u, false}, {65u, 4u, false},
                                        {110u, 8u, false}, {30u, 2u, false}, {34u, 2u, true},
                                        {53u, 4u, true}, {115u, 8u, false}, {125u, 16u, false}}) {
        Pass p{.width = 64, .height = 32, .samples = 4};
        p.colors[0] = Attachment{.format = color_format(metal), .load = LoadAction::Clear,
            .store = StoreAction::StoreAndMultisampleResolve,
            .backing = surface(1, 256 * bytes, 32, base + 0x100000),
            .resolve = surface(1, 64 * bytes, 32, base)};
        const auto stream = built(p, {});
        check(!stream.words.empty(), "mandatory resolve has a GMEM path");
        std::span<const uint32_t> words(stream.words);
        std::map<uint32_t, uint32_t> regs;
        unsigned blits = 0, stores = 0;
        Packet packet;
        while (!words.empty()) {
            check(read_packet(words, packet), "decode color resolve");
            if (packet.register_write) {
                for (unsigned i = 0; i < packet.payload.size(); ++i) regs[packet.id + i] = packet.payload[i];
            } else if (packet.id == CP_BLIT) {
                ++blits;
                const auto src = regs.at(0xb2c0);
                check(bool(src & (1u << 18)) == !integer && regs.at(0xb2c2) == stream.layout.planes[0].offset,
                      "format-aware sample selection from raw GMEM");
                check(regs.at(REG_A6XX_RB_A2D_DEST_BUFFER_BASE) == uint32_t(base), "resolve destination");
            } else if (packet.id == CP_EVENT_WRITE7 && packet.payload[0] == CCU_RESOLVE &&
                       (regs.at(0x88e3) & 3) == 0) {
                check(regs.at(0x88d8) == uint32_t(base + 0x100000) &&
                      (regs.at(0x88d7) & 24) == 16, "backing keeps all four samples");
                ++stores;
            }
        }
        check(blits == 1 && stores == 1, "2D resolve and original multisample store");
    }

    // The CCU event averages the stored bytes: right for a UNORM byte channel, wrong for sRGB codes and for channels that
    // end inside a byte (cap.family.fmt.* on the tablet, 2026-12-27). Those take the 2D unit: {Metal format, bytes,
    // source format, destination format, intermediate, output format, sRGB}.
    struct Convert { uint32_t metal, bytes, source, target; a6xx_2d_ifmt between; uint32_t output; bool srgb; };
    for (const auto& c : {Convert{11, 1, 0x03, 0x03, R2D_UNORM8_SRGB, 0x03, true}, {31, 2, 0x0f, 0x0f, R2D_UNORM8_SRGB, 0x0f, true},
                          {71, 4, 0x30, 0x30, R2D_UNORM8_SRGB, 0x30, true}, {81, 4, 0x30, 0x30, R2D_UNORM8_SRGB, 0x30, true},
                          {40, 2, 0x0e, 0x0e, R2D_UNORM8, 0x0e, false}, {41, 2, 0x0a, 0x0a, R2D_UNORM8, 0x0a, false},
                          {42, 2, 0x08, 0x08, R2D_UNORM8, 0x08, false}, {43, 2, 0x0a, 0x0a, R2D_UNORM8, 0x0a, false},
                          {90, 4, 0x36, 0x37, R2D_FLOAT16, FMT6_16_16_16_16_FLOAT, false},
                          {94, 4, 0x36, 0x37, R2D_FLOAT16, FMT6_16_16_16_16_FLOAT, false}}) {
        const auto name = "resolve of MTL " + std::to_string(c.metal);
        Pass p{.width = 64, .height = 32, .samples = 4};
        p.colors[0] = Attachment{.format = color_format(c.metal), .load = LoadAction::Clear,
            .store = StoreAction::MultisampleResolve, .resolve = surface(1, 64 * c.bytes, 32, base)};
        const auto stream = built(p, {});
        check(!stream.words.empty(), name + " has a GMEM path");
        std::span<const uint32_t> words(stream.words);
        std::map<uint32_t, uint32_t> regs;
        unsigned blits = 0, events = 0;
        Packet packet;
        while (!words.empty()) {
            check(read_packet(words, packet), name + " decodes");
            if (packet.register_write) {
                for (unsigned i = 0; i < packet.payload.size(); ++i) regs[packet.id + i] = packet.payload[i];
            } else if (packet.id == CP_BLIT) {
                ++blits;
                const auto src = regs.at(0xb2c0), dst = regs.at(REG_A6XX_RB_A2D_DEST_BUFFER_INFO);
                const auto control = regs.at(REG_A6XX_RB_A2D_BLT_CNTL), output = regs.at(0xa9bf /* SP_A2D_OUTPUT_INFO */);
                check((src & 0xff) == c.source && (dst & 0xff) == c.target, name + ": formats");
                check(bool(src & A6XX_TPL1_A2D_SRC_TEXTURE_INFO_SRGB) == c.srgb && bool(dst & A6XX_RB_A2D_DEST_BUFFER_INFO_SRGB) == c.srgb &&
                      bool(output & A6XX_SP_A2D_OUTPUT_INFO_SRGB) == c.srgb, name + ": averages linear light");
                check(bool(src & A6XX_TPL1_A2D_SRC_TEXTURE_INFO_SAMPLES_AVERAGE), name + ": averages the samples");
                check((control & A6XX_RB_A2D_BLT_CNTL_IFMT__MASK) == A6XX_RB_A2D_BLT_CNTL_IFMT(c.between), name + ": intermediate");
                check((output & A6XX_SP_A2D_OUTPUT_INFO_COLOR_FORMAT__MASK) ==
                      A6XX_SP_A2D_OUTPUT_INFO_COLOR_FORMAT(a6xx_format(c.output)), name + ": output");
            } else if (packet.id == CP_EVENT_WRITE7 && packet.payload[0] == CCU_RESOLVE && (regs.at(0x88e3) & 3) == 0) {
                ++events;
            }
        }
        check(blits == 1 && !events, name + " runs on the 2D unit");
    }

    // 8x MSAA resolve fields: MSAA_EIGHT (3) in the GMEM info, the backing
    // system buffer info and the A2D source descriptor.
    {
        Pass p{.width = 16, .height = 16, .samples = 8, .binning = Binning::Disabled};
        p.colors[0] = Attachment{.format = Format::RGBA8, .load = LoadAction::Clear,
            .store = StoreAction::StoreAndMultisampleResolve,
            .backing = surface(1, 2048, 16, base + 0x100000, true),
            .resolve = surface(1, 64, 16, base)};
        const auto stream = built(p, {});
        check(stream.error == BuildError::None && !stream.words.empty(), "8x event resolve builds");
        std::span<const uint32_t> words(stream.words);
        std::map<uint32_t, uint32_t> regs;
        unsigned resolves = 0, backings = 0;
        Packet packet;
        while (!words.empty()) {
            check(read_packet(words, packet), "decode 8x event resolve");
            if (packet.register_write) {
                for (unsigned i = 0; i < packet.payload.size(); ++i) regs[packet.id + i] = packet.payload[i];
            } else if (packet.id == CP_EVENT_WRITE7 && packet.payload[0] == CCU_RESOLVE &&
                       (regs.at(0x88e3) & 3) == 0) {
                check((regs.at(0x88d5) & 24) == 24, "8x GMEM resolve SAMPLES is MSAA_EIGHT");
                if ((regs.at(0x88d7) & 24) == 0) {
                    check((regs.at(0x88e3) & 4) == 0, "float-unorm 8x resolve averages samples");
                    ++resolves;
                } else {
                    check((regs.at(0x88d7) & 24) == 24, "8x backing store keeps all eight samples");
                    ++backings;
                }
            }
        }
        check(resolves == 1 && backings == 1, "8x resolve and backing transfer events");
    }
    {
        Pass p{.width = 16, .height = 16, .samples = 8, .binning = Binning::Disabled};
        p.colors[0] = Attachment{.format = Format::RGBA16Float, .load = LoadAction::Clear,
            .store = StoreAction::StoreAndMultisampleResolve,
            .backing = surface(1, 4096, 16, base + 0x200000, true),
            .resolve = surface(1, 128, 16, base)};
        const auto stream = built(p, {});
        check(stream.error == BuildError::None && !stream.words.empty(), "8x 2D resolve builds");
        std::span<const uint32_t> words(stream.words);
        std::map<uint32_t, uint32_t> regs;
        unsigned blits = 0;
        Packet packet;
        while (!words.empty()) {
            check(read_packet(words, packet), "decode 8x 2D resolve");
            if (packet.register_write) {
                for (unsigned i = 0; i < packet.payload.size(); ++i) regs[packet.id + i] = packet.payload[i];
            } else if (packet.id == CP_BLIT) {
                const auto src = regs.at(0xb2c0);
                check(((src >> 14) & 3) == 3 && (src & (1u << 18)) != 0,
                      "8x A2D source descriptor carries MSAA_EIGHT and averaging");
                check((regs.at(0x88d5) & 24) == 24 && regs.at(0xb2c2) == stream.layout.planes[0].offset,
                      "8x A2D reads the GMEM plane");
                ++blits;
            }
        }
        check(blits == 1, "8x RGBA16F hardware 2D resolve");
    }

    // A masked generic clear into GMEM must restore the untouched aspect first.
    for (uint8_t mask : {1, 2, 3}) {
        Pass packed{.width = 64, .height = 32};
        packed.depth = Attachment{.format = Format::Depth24Stencil8, .load = LoadAction::Clear,
            .store = StoreAction::Store, .backing = {{base, 8192}, 256, 8192, true},
            .clear = {0x6a800000}, .clear_mask = mask};
        const auto encoded = built(packed, {});
        check(encoded.error == BuildError::None, "build combined depth/stencil clear");
        std::span<const uint32_t> words(encoded.words);
        Packet packet;
        unsigned loads = 0, clears = 0, stores = 0;
        while (!words.empty()) {
            check(read_packet(words, packet), "decode packed depth clear");
            if (!packet.register_write || packet.id != REG_A6XX_RB_RESOLVE_OPERATION) continue;
            const uint32_t word = packet.payload[0];
            const auto op = word & A6XX_RB_RESOLVE_OPERATION_TYPE__MASK;
            if (op == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_LOAD)) ++loads;
            if (op == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_STORE)) ++stores;
            if (op == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_CLEAR)) {
                check(loads == unsigned(mask != 3) && !stores, "load before partial clear only");
                check((word & A6XX_RB_RESOLVE_OPERATION_CLEAR_MASK__MASK) ==
                       A6XX_RB_RESOLVE_OPERATION_CLEAR_MASK(mask), "packed depth/stencil mask");
                ++clears;
            }
        }
        check(clears == 1 && stores == 1, "clear then store packed depth/stencil");
    }
    const auto pass = fixture();
    const auto bindings = resources();
    const auto stream = built(pass, bindings);
    check(stream.error == BuildError::None && !stream.words.empty(), "build a binned 4x MSAA pass");
    for (bool visible : {true, false})
        verify_transfers(pass, stream.layout, decode(stream.words, stream.layout, bindings, visible), visible);

    Pass short_pass{.width = 12, .height = 7};
    short_pass.colors[0] = Attachment{.load = LoadAction::Clear, .clear = {0xa1b2c3d4}};
    const auto clear_only = built(short_pass, {});
    check(!clear_only.words.empty() && !clear_only.layout.hw_binning, "unbinned clear without draw IBs or VSC scratch");
    Pass wide_clear = short_pass;
    wide_clear.width = 4800;
    wide_clear.height = 400;
    check(plan(wide_clear)->hw_binning && !built(wide_clear, {}).layout.hw_binning,
          "automatic clear-only passes need no visibility scratch");
    const auto execution = decode(clear_only.words, clear_only.layout, {});
    check(execution.tiles.size() == 1 && execution.tiles[0].before_draw.size() == 1 &&
          execution.tiles[0].before_draw[0].clear == 0xa1b2c3d4, "clear value reaches the native payload");

    for (const auto grid : {std::array{32u, 32u}, std::array{31u, 17u}}) {
        Pass large{.width = 96 * grid[0], .height = 32 * grid[1], .binning = Binning::Enabled,
                   .max_tile_width = 96, .max_tile_height = 32};
        const auto binned = built(large, bindings);
        check(binned.error == BuildError::None && binned.layout.hw_binning, "large VSC grid can be emitted");
        const auto decoded = decode(binned.words, binned.layout, bindings);
        check(decoded.bin_selects == grid[0] * grid[1], "select every tile including edge pipes");
        if (grid[0] * grid[1] == 1024) {
            std::span<const uint32_t> words(binned.words);
            bool top_bit_used = false;
            while (!words.empty()) {
                Packet packet;
                check(read_packet(words, packet), "read maximum grid packet");
                if (!packet.register_write && packet.id == CP_SET_BIN_DATA5_OFFSET)
                    top_bit_used |= packet.payload[1] == 0x80000000;
            }
            check(top_bit_used, "absolute mask supports bin slot 31");
        }
    }
}

void simulation()
{
    const auto pass = fixture();
    const auto bindings = resources();
    const auto stream = built(pass, bindings);
    const auto execution = decode(stream.words, stream.layout, bindings);
    const auto fallback = decode(stream.words, stream.layout, bindings, false, 3);
    check(fallback.tiles == execution.tiles && fallback.events == execution.events &&
          fallback.bin_selects == 0 && execution.waits == fallback.waits + execution.bin_selects,
          "overflow ignores invalid visibility and executes the same ordered tile loads, draws and stores");
    const auto transfers = [](const Execution& run) {
        return std::accumulate(run.tiles.begin(), run.tiles.end(), size_t{0}, [](size_t n, const Tile& tile) {
            return n + tile.before_draw.size() + tile.after_draw.size();
        });
    };
    std::cout << "VSC fallback, normal -> overflow: tiles " << execution.tiles.size() << " -> " << fallback.tiles.size()
              << ", bin selects " << execution.bin_selects << " -> " << fallback.bin_selects
              << ", waits " << execution.waits << " -> " << fallback.waits
              << ", events " << execution.events << " -> " << fallback.events
              << ", transfers " << transfers(execution) << " -> " << transfers(fallback) << '\n';
    using Pixel = std::array<uint32_t, 4>;
    using PixelAddress = std::array<uint64_t, 3>; // surface/layer address, tile X and tile Y
    std::map<PixelAddress, Pixel> memory;
    for (const auto& tile : fallback.tiles) {
        std::map<uint32_t, Pixel> gmem;
        for (const auto& op : tile.before_draw) {
            Pixel color{};
            color.fill(op.type == 2 ? op.clear : 11u);
            memory[{op.address, tile.x, tile.y}] = color;
            gmem[op.offset] = color;
        }
        // The render IB is represented by four distinct sample values for
        // MRT 1. The other planes retain the load or clear values.
        for (uint32_t layer = 0; layer < pass.layers; ++layer)
            gmem[stream.layout.planes[1].offset + layer * stream.layout.planes[1].layer_stride] =
                {12u + layer, 20u + layer, 28u + layer, 36u + layer};
        for (const auto& op : tile.after_draw) {
            auto pixel = gmem.at(op.offset);
            if (op.sys_samples == 1 && op.gmem_samples > 1) {
                const uint32_t resolved = op.sample_zero ? pixel[0] :
                    std::accumulate(pixel.begin(), pixel.end(), 0u) / op.gmem_samples;
                pixel = {resolved, 0, 0, 0};
            }
            memory[{op.address, tile.x, tile.y}] = pixel;
        }
        for (uint32_t layer = 0; layer < pass.layers; ++layer) {
            const auto read = [&](const Surface& s) {
                return memory.at({s.range.iova + s.layer_stride * layer, tile.x, tile.y});
            };
            check(read(pass.colors[1]->resolve) == Pixel{24u + layer, 0, 0, 0}, "4x average color resolve");
            check(read(pass.colors[1]->backing) == Pixel{12u + layer, 20u + layer, 28u + layer, 36u + layer},
                  "store retains original samples after resolve");
            check(read(pass.depth->resolve) == Pixel{0x3f000000, 0, 0, 0}, "depth selects sample zero");
            check(read(pass.colors[6]->backing) == Pixel{11, 11, 11, 11}, "load/store preserves backing");
        }
    }
}

// An unbinned pass whose tiles outgrow one IB1 continues in further streams
// of whole tiles (W-158 review P1-3): the memoryless 16000x16000 RGBA8 8x
// clear + resolve has 10,500 tiles of about 100 words each.
void partial()
{
    Pass pass{.width = 16000, .height = 16000, .samples = 8};
    pass.colors[0] = Attachment{.format = Format::RGBA8, .load = LoadAction::Clear,
                                .store = StoreAction::MultisampleResolve,
                                .resolve = surface(1, 16000 * 4, 16000, base + 0x100000000), .clear = {1, 2, 3, 4}};
    const auto layout = plan(pass);
    check(layout && !layout->use_sysmem && !layout->hw_binning, "16000x16000 8x plans unbinned GMEM");
    const uint32_t total = layout->tiles_x * layout->tiles_y;
    const auto whole = built(pass, {});
    check(whole.error == BuildError::CommandTooLarge && whole.words.empty(), "one IB1 cannot hold every 8x tile");

    const auto cover = [&](const Pass& p, const Plan& l, Resources r, uint32_t limit) {
        std::vector<unsigned> seen(l.tiles_x * l.tiles_y);
        uint32_t streams = 0;
        do {
            const auto stream = built(p, r);
            check(stream.error == BuildError::None && !stream.words.empty() && stream.words.size() <= limit,
                  "each partial stream is a whole pass within the IB budget");
            check(!stream.next_tile || stream.next_tile > r.first_tile, "a partial stream emits at least one tile");
            const auto run = decode(stream.words, stream.layout, r);
            for (const auto& tile : run.tiles) {
                const uint32_t index = tile.y / l.tile_height * l.tiles_x + tile.x / l.tile_width;
                check(index >= r.first_tile && (!stream.next_tile || index < stream.next_tile),
                      "a stream covers exactly its tile range");
                ++seen[index];
                check(tile.before_draw.size() == 1 && tile.before_draw[0].type == 2 &&
                      tile.after_draw.size() == 1 && tile.after_draw[0].gmem_samples == 8 &&
                      tile.after_draw[0].sys_samples == 1 &&
                      tile.after_draw[0].address == p.colors[0]->resolve.range.iova,
                      "every tile clears and resolves its eight samples once");
            }
            r.first_tile = stream.next_tile;
            ++streams;
        } while (r.first_tile);
        check(std::ranges::all_of(seen, [](unsigned n) { return n == 1; }), "the streams cover each tile once");
        return streams;
    };
    const uint32_t streams = cover(pass, *layout, {.partial_tiles = true}, 0xfffff);
    check(streams == 2, "10,500 clear + resolve tiles need two IB1 streams");
    // A smaller budget partitions the same way; a binned pass stays one stream.
    Pass panel = pass;
    panel.width = 3200;
    panel.height = 2136;
    const auto panel_plan = plan(panel);
    check(cover(panel, *panel_plan, {.partial_tiles = true, .max_words = 4096}, 4096) > 1,
          "a caller budget below the IB1 limit splits the tiles");
    Resources binned = resources();
    binned.partial_tiles = true;
    binned.first_tile = 1;
    check(built(fixture(), binned).error == BuildError::InvalidPass, "a binned stream cannot start mid-pass");
    binned.first_tile = 0;
    const auto one = built(fixture(), binned);
    check(one.error == BuildError::None && one.next_tile == 0, "a binned stream covers every tile");
    Resources beyond{.partial_tiles = true, .first_tile = total};
    check(built(pass, beyond).error == BuildError::InvalidPass, "a first tile past the last is refused");
    std::cout << "partial: " << total << " tiles in " << streams << " streams\n";
}

void invalid()
{
    const auto initial = fixture();
    const auto bindings = resources();
    auto pass = initial;
    pass.samples = 3;
    check(built(pass, bindings).error == BuildError::InvalidPass, "unsupported A830 sample count");
    pass = initial;
    pass.force_sysmem = true;
    check(built(pass, {}).layout.fallback == Fallback::Requested, "explicit sysmem");
    pass = initial;
    pass.texture_feedback = true;
    check(built(pass, {}).layout.fallback == Fallback::Feedback, "texture feedback fallback");
    pass = initial;
    pass.tessellation = true;
    check(built(pass, {}).layout.fallback == Fallback::Tessellation, "tessellation fallback");
    pass = initial;
    pass.render_area = Rect{1, 1, 100, 92};
    check(built(pass, {}).layout.fallback == Fallback::Transfer, "unsafe unaligned store uses fallback");
    pass = initial;
    pass.colors[1]->format = Format::RGBA16Float;
    check(built(pass, {}).layout.fallback == Fallback::Transfer, "unsupported float resolve uses fallback");
    pass = initial;
    --pass.colors[1]->backing.range.bytes;
    check(built(pass, bindings).error == BuildError::InvalidSurface, "truncated layer backing");
    pass = initial;
    pass.depth->resolve.tiled = false;
    check(built(pass, bindings).error == BuildError::InvalidSurface, "depth needs tiled backing");
    pass = initial;
    pass.colors[1]->resolve.range.iova = pass.colors[1]->backing.range.iova;
    check(built(pass, bindings).error == BuildError::Aliasing, "resolve cannot overwrite multisample source");
    pass = initial;
    pass.colors[1]->backing.layer_stride = UINT64_MAX - 63;
    check(built(pass, bindings).error == BuildError::InvalidSurface, "layer address cannot wrap");
    auto invalid_bindings = bindings;
    invalid_bindings.vsc.bytes = 659711;
    check(built(initial, invalid_bindings).error == BuildError::InvalidVsc, "short VSC scratch");
    invalid_bindings = bindings;
    invalid_bindings.vsc_overflow.bytes = vsc_overflow_bytes - 4;
    check(built(initial, invalid_bindings).error == BuildError::InvalidVsc, "short overflow mask backing");
    invalid_bindings = bindings;
    invalid_bindings.vsc_overflow.iova = bindings.vsc.iova;
    check(built(initial, invalid_bindings).error == BuildError::Aliasing, "overflow words cannot alias VSC data");
    invalid_bindings = bindings;
    invalid_bindings.binning_ib = {0x10fffffffc, 8};
    check(built(initial, invalid_bindings).error == BuildError::InvalidIb, "IB fetch cannot cross a 4 GiB boundary");
    invalid_bindings = bindings;
    invalid_bindings.binning_ib = {};
    check(built(initial, invalid_bindings).error == BuildError::InvalidIb, "matched binning and render IBs");

    Pass too_many_words{.width = 192 * 32, .height = 64 * 32, .layers = 68,
                        .binning = Binning::Disabled, .max_tile_width = 192, .max_tile_height = 64};
    too_many_words.stencil = Attachment{.format = Format::Stencil8, .load = LoadAction::Clear};
    const auto oversized = built(too_many_words, {});
    check(oversized.error == BuildError::CommandTooLarge && oversized.words.empty(),
          "an oversized IB cannot return a partial command stream");
}

// A preemption between two tiles of a GMEM pass (CP_SET_MARKER(RM6_BIN_RENDER_END), the level-1 CP switch) keeps the render
// state the CP saves but not the bin-preamble registers (Mesa tu_emit_bin_preamble): another program's SYSMEM pass leaves
// RB_BUFFER_CNTL.rt*_sysmem, its CCU carve and its VPC/PC GMEM buffers behind, and the resumed tile's draws address the GMEM
// MRT base (0) as sysmem: the CCU then writes at IOVA 0. Every tile has to state the GMEM ones again before it draws.
void preempt()
{
    Pass pass{.width = 192, .height = 64};
    pass.binning = Binning::Enabled;
    pass.max_tile_width = 96;
    pass.max_tile_height = 64;
    pass.draw_count = 1;
    pass.colors[0] = Attachment{.format = Format::BGRA8, .load = LoadAction::Clear, .store = StoreAction::Store,
                                .backing = surface(1, 192 * 4, 64, base + 0x400000)};
    const auto stream = built(pass, resources());
    check(stream.error == BuildError::None && stream.layout.tiles_x == 2 && stream.layout.tiles_y == 1,
          "a pass of two tiles");
    check(decode(stream.words, stream.layout, resources()).tiles.size() == 2, "two decoded tiles");

    constexpr auto c = carve();
    constexpr auto ccu = RB_CCU_CACHE_CNTL(A8XX, .depth_offset = c.depth,
                                           .color_cache_size = CCU_CACHE_SIZE_EIGHTH, .color_offset = c.color);
    constexpr auto attr_size = VPC_ATTR_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[3]);
    constexpr auto attr_base = VPC_ATTR_BUF_GMEM_BASE(A8XX, c.attr);
    constexpr auto pc_attr = PC_ATTR_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[3]);
    constexpr auto pos_size = VPC_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[2]);
    constexpr auto pos_base = VPC_POS_BUF_GMEM_BASE(A8XX, c.pos);
    constexpr auto pc_pos = PC_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[2]);
    constexpr auto bv_base = VPC_BV_POS_BUF_GMEM_BASE(A8XX, c.bv_pos);
    constexpr auto bv_size = VPC_BV_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[4]);
    constexpr auto pc_bv = PC_BV_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[4]);
    constexpr auto buffer_cntl = RB_BUFFER_CNTL(A8XX, 0);
    constexpr auto clear_target = RB_CLEAR_TARGET(A8XX, .clear_mode = CLEAR_MODE_GMEM);
    struct ModeRegister { uint32_t reg; uint32_t value; };
    const std::array<ModeRegister, 12> mode{{
        {ccu.reg, uint32_t(ccu.value)}, {attr_size.reg, uint32_t(attr_size.value)},
        {attr_base.reg, uint32_t(attr_base.value)}, {pc_attr.reg, uint32_t(pc_attr.value)},
        {pos_size.reg, uint32_t(pos_size.value)}, {pos_base.reg, uint32_t(pos_base.value)},
        {pc_pos.reg, uint32_t(pc_pos.value)}, {bv_base.reg, uint32_t(bv_base.value)},
        {bv_size.reg, uint32_t(bv_size.value)}, {pc_bv.reg, uint32_t(pc_bv.value)},
        {buffer_cntl.reg, uint32_t(buffer_cntl.value)}, {clear_target.reg, uint32_t(clear_target.value)},
    }};
    // The bound MRT slot, the depth/stencil tail and the colour-mode registers, as set_attachments writes them. Values are
    // taken from the pass start: the tile has to restore the same registers with the same values after another program's
    // pass changed them.
    struct Span { uint32_t reg; uint32_t width; };
    const std::array<Span, 20> attach_spans{{
        {REG_A6XX_RB_SRGB_CNTL, 1}, {REG_A6XX_SP_SRGB_CNTL, 1},
        {REG_A6XX_RB_DITHER_CNTL, 1}, {SP_DITHER_CNTL(A8XX).reg, 1}, {GRAS_CL_ARRAY_SIZE(A8XX).reg, 1},
        {RB_MRT_BUF_INFO(A8XX, 0, .dword = 0).reg, 1},
        {REG_A6XX_RB_MRT_PITCH(0), 5}, {REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(0), 3},
        {A6XX_SP_PS_MRT_REG(0, .dword = 0).reg, 1},
        {RB_MRT_GMEM_DIMENSION_REG(A8XX, 0, .dword = 0).reg, 1},
        {GRAS_LRZ_MRT_BUFFER_INFO_0(A8XX, .dword = 0).reg, 1},
        {RB_DEPTH_BUFFER_INFO(A8XX, .dword = 0).reg, 1},
        {GRAS_SU_DEPTH_BUFFER_INFO(A8XX, .dword = 0).reg, 1},
        {REG_A6XX_RB_DEPTH_BUFFER_PITCH, 5}, {REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, 3},
        {RB_DEPTH_GMEM_DIMENSION(A8XX, .dword = 0).reg, 1},
        {RB_STENCIL_BUFFER_INFO(A8XX, .dword = 0).reg, 1},
        {REG_A6XX_RB_STENCIL_BUFFER_PITCH, 5},
        {RB_STENCIL_GMEM_DIMENSION(A8XX, .dword = 0).reg, 1},
        {RB_RESOLVE_GMEM_DIMENSION(A8XX, .dword = 0).reg, 1},
    }};
    std::vector<uint32_t> attach_addrs;
    for (const auto& span : attach_spans)
        for (uint32_t i = 0; i < span.width; ++i)
            attach_addrs.push_back(span.reg + i);
    const auto is_attach = [&](uint32_t address) {
        return std::ranges::find(attach_addrs, address) != attach_addrs.end();
    };
    std::array<bool, mode.size()> seen{};
    std::array<bool, mode.size()> tile_seen{};
    std::map<uint32_t, uint32_t> expected_attach, tile_attach;
    size_t tiles = 0;
    bool before_draw = true;
    std::span<const uint32_t> words(stream.words);
    Packet packet{};
    while (!words.empty()) {
        check(read_packet(words, packet), "read tiled pass packet");
        if (packet.register_write) {
            for (uint32_t i = 0; i < packet.payload.size(); ++i) {
                const uint32_t address = packet.id + i, value = packet.payload[i];
                for (size_t k = 0; k < mode.size(); ++k)
                    if (address == mode[k].reg && value == mode[k].value) {
                        if (!tiles)
                            seen[k] = true;
                        else if (before_draw)
                            tile_seen[k] = true;
                    }
                if (is_attach(address)) {
                    expected_attach.try_emplace(address, value);
                    if (tiles && before_draw)
                        tile_attach[address] = value;
                }
            }
            continue;
        }
        if (packet.id == CP_SET_MARKER && packet.payload.size() == 1 && packet.payload[0] == 0x84u) {
            ++tiles;
            before_draw = true;
            tile_seen.fill(false);
            tile_attach.clear();
            continue;
        }
        if (packet.id == CP_SET_MARKER && packet.payload.size() == 1 && packet.payload[0] == 7u) {
            check(std::ranges::all_of(tile_seen, [](bool v) { return v; }),
                  "every tile restates the GMEM state the CP does not save across a preemption");
            for (uint32_t address : attach_addrs) {
                const auto want = expected_attach.find(address), got = tile_attach.find(address);
                check(want != expected_attach.end() && got != tile_attach.end() && got->second == want->second,
                      "every tile restates the GMEM attachments the CP does not save across a preemption");
            }
            continue;
        }
        if (before_draw && (packet.id == CP_INDIRECT_BUFFER || packet.id == CP_BLIT))
            before_draw = false;
    }
    check(tiles == 2 && std::ranges::all_of(seen, [](bool v) { return v; }),
          "both tiles checked after the pass states the GMEM mode");
    check(expected_attach.size() == attach_addrs.size(), "the pass states every attachment register once");
}

void mutations()
{
    const auto pass = fixture();
    const auto bindings = resources();
    const auto stream = built(pass, bindings);
    verify_transfers(pass, stream.layout, decode(stream.words, stream.layout, bindings), true);
    const auto mutate = [&](bool reg, uint32_t id, size_t index, uint32_t delta, auto matches) {
        // Every occurrence: a register a tile states again would hide a change of its first write alone.
        auto changed = stream.words;
        bool found = false;
        std::span<const uint32_t> words(stream.words);
        Packet p;
        while (!words.empty()) {
            check(read_packet(words, p), "read fixture packet");
            if (p.register_write != reg || p.id != id || !matches(p.payload))
                continue;
            found = true;
            changed.at(size_t(p.payload.data() - stream.words.data()) + index) ^= delta;
        }
        check(found, "mutation packet missing from fixture");
        try {
            verify_transfers(pass, stream.layout, decode(changed, stream.layout, bindings), true);
        } catch (const std::exception&) {
            return;
        }
        throw std::runtime_error("verifier accepted mutated PM4 id=" + std::to_string(id) + " reg=" + std::to_string(reg) +
                                 " index=" + std::to_string(index) + " delta=" + std::to_string(delta));
    };
    const auto any = [](auto) { return true; };
    mutate(true, 0x88d6, 0, 0x10000000, any); // IOVA contamination of a raw GMEM offset
    mutate(true, 0x88d6, 0, 0x1000, any); // wrong plane/layer even if inside 3 MiB
    mutate(true, 0x9315, 0, 0x800000, any);
    mutate(true, 0x8235, 0, 1, [](auto data) { return data[0] != 0; });
    mutate(true, 0x88d7, 2, 1, any); // high word of sysmem base
    mutate(true, 0x88d7, 0, 8, any); // destination sample count
    mutate(false, CP_SET_BIN_DATA5_OFFSET, 1, 2, any);
    mutate(false, CP_SET_BIN_DATA5_OFFSET, 2, 0x1000, any);
    mutate(false, CP_COND_WRITE5, 5, 4, any);
    mutate(false, CP_THREAD_CONTROL, 0, 0x80000000, any); // kernel's sync bit
    mutate(false, CP_COND_REG_EXEC, 1, 1, any);
    mutate(false, CP_EVENT_WRITE7, 0, 1u << 16, [](auto data) { return data[0] == 0x10001; });
    mutate(false, CP_EVENT_WRITE7, 0, 1, [](auto data) { return data[0] == CCU_END_RESOLVE_GROUP; });
    auto truncated = stream.words;
    truncated.pop_back();
    try {
        decode(truncated, stream.layout, bindings);
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("verifier accepted truncated packet");
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc != 2)
            throw std::runtime_error("expected a GMEM test scenario");
        const std::string_view name = argv[1];
        if (name == "planner") planner();
        else if (name == "packets") packets();
        else if (name == "simulation") simulation();
        else if (name == "invalid") invalid();
        else if (name == "partial") partial();
        else if (name == "preempt") preempt();
        else if (name == "mutations") mutations();
        else throw std::runtime_error("unknown GMEM test scenario");
        std::cout << name << ": " << checks << " checks passed\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
