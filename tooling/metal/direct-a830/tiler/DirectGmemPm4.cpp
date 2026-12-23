// SPDX-License-Identifier: MIT
#include "GmemPass.hpp"
#include "../DirectLrzPm4.hpp"

#include <algorithm>
#include <bit>
#include <initializer_list>

namespace piano::a830::tiler {
namespace {

using namespace pass_detail;
constexpr uint64_t va_limit = uint64_t{1} << 48;
constexpr uint32_t max_ib_words = 0xfffff;
constexpr uint32_t draw_group_const = 10;
constexpr uint32_t resource_overflow_register = 5;
constexpr uint32_t concurrent_binning_predicate = 1u << 2;
// Turnip's fast-store pair uses these two predicate slots. The direct tiler
// has no fast-store predicates, and keeps slot zero for attachment visibility.
constexpr uint32_t vsc_valid_bit = 6;
constexpr uint32_t vsc_fallback_bit = 7;
constexpr uint32_t vsc_predicates = (1u << vsc_valid_bit) | (1u << vsc_fallback_bit);

uint32_t lo(uint64_t value) { return uint32_t(value); }
uint32_t hi(uint64_t value) { return uint32_t(value >> 32); }

class Writer {
public:
    explicit Writer(std::vector<uint32_t>& words) : words(words) {}

    void packet(uint32_t opcode, std::initializer_list<uint32_t> values = {})
    {
        words.push_back(pm4_pkt7_hdr(opcode, values.size()));
        words.insert(words.end(), values);
    }

    void registers(uint32_t first, std::span<const uint32_t> values)
    {
        words.push_back(pm4_pkt4_hdr(first, values.size()));
        words.insert(words.end(), values.begin(), values.end());
    }

    void registers(uint32_t first, std::initializer_list<uint32_t> values)
    {
        registers(first, std::span(values));
    }

    void reg(fd_reg_pair pair)
    {
        const std::array values{lo(pair.value), hi(pair.value)};
        registers(pair.reg, std::span(values).first(pair.is_address ? 2 : 1));
    }

    void marker(a6xx_marker mode, bool gmem = false)
    {
        packet(CP_SET_MARKER, {A8XX_CP_SET_MARKER_0_MODE(mode) |
                               (gmem ? A8XX_CP_SET_MARKER_0_USES_GMEM : 0u)});
    }

    void event(vgt_event_type event)
    {
        packet(CP_EVENT_WRITE7, {CP_EVENT_WRITE7_0_EVENT(event)});
    }

    void call(GpuRange ib)
    {
        if (ib.bytes)
            packet(CP_INDIRECT_BUFFER, {lo(ib.iova), hi(ib.iova), uint32_t(ib.bytes / 4)});
    }

    size_t begin_visibility_test(uint32_t bit = 0)
    {
        const uint32_t select = bit ? CP_COND_REG_EXEC_0_PRED_BIT(bit) | CP_COND_REG_EXEC_0_SKIP_WAIT_FOR_ME : 0;
        packet(CP_COND_REG_EXEC, {CP_COND_REG_EXEC_0_MODE(PRED_TEST) | select, 0});
        return words.size() - 1;
    }

    void end_visibility_test(size_t count_word)
    {
        words[count_word] = uint32_t(words.size() - count_word - 1);
    }

    size_t size() const { return words.size(); }

private:
    std::vector<uint32_t>& words;
};

bool valid_range(GpuRange range, uint32_t alignment)
{
    return range.iova && range.iova < va_limit && !(range.iova % alignment) &&
           range.bytes && range.bytes <= va_limit - range.iova;
}

bool valid_ib(GpuRange ib)
{
    if (!ib.iova && !ib.bytes)
        return true;
    return valid_range(ib, 4) && ib.bytes % 4 == 0 && ib.bytes / 4 <= max_ib_words &&
           hi(ib.iova) == hi(ib.iova + ib.bytes - 1);
}

bool overlaps(GpuRange left, GpuRange right)
{
    return left.bytes && right.bytes && left.iova < right.iova + right.bytes &&
           right.iova < left.iova + left.bytes;
}

uint32_t align_up(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1) / alignment * alignment;
}

std::optional<GpuRange> surface_access(const Surface& surface, const Pass& pass, uint32_t cpp,
                                       uint32_t samples)
{
    const uint32_t pixel_bytes = cpp * samples;
    // fdl6_layout_image and tu6_emit_blit_scissor. An event can touch
    // padding up to the end of the last 16x4 block (or a depth tile).
    const uint32_t tile_width = surface.tiled ? (pixel_bytes <= 2 ? 128 : 64) : 16;
    const uint32_t tile_height = surface.tiled ? (pixel_bytes == 1 ? 32 : 16) : 4;
    const uint32_t row_alignment = std::max(64u, tile_width * pixel_bytes);
    if (!valid_range(surface.range, surface.tiled ? 4096 : 64) ||
        surface.row_pitch % row_alignment || surface.row_pitch / 64 > 0xffff ||
        surface.row_pitch < align_up(pass.width, tile_width) * pixel_bytes)
        return {};
    const uint64_t layer_bytes = uint64_t(surface.row_pitch) * align_up(pass.height, tile_height);
    const uint64_t stride = surface.layer_stride;
    const uint32_t stride_alignment = surface.tiled ? 4096 : 64;
    if (layer_bytes > surface.range.bytes || stride % stride_alignment ||
        (pass.layers > 1 && (stride < layer_bytes ||
                            stride > (surface.range.bytes - layer_bytes) / (pass.layers - 1))))
        return {};
    return GpuRange{surface.range.iova, stride * (pass.layers - 1) + layer_bytes};
}

BuildError validate_resources(const Pass& pass, const Plan& plan, const Resources& resources,
                              const std::optional<VscLayout>& vsc)
{
    const auto draw = resources.draw_ib;
    const auto binning = resources.binning_ib;
    if (!valid_ib(draw) || (plan.hw_binning && (!valid_ib(binning) ||
        bool(draw.bytes) != bool(binning.bytes))))
        return BuildError::InvalidIb;

    struct Access { GpuRange range; bool write; };
    std::vector<Access> accesses;
    accesses.reserve(44);
    accesses.push_back({draw, false});
    if (plan.hw_binning) {
        accesses.push_back({binning, false});
        if (!vsc || !valid_range(resources.vsc, 64) || resources.vsc.bytes < vsc->bytes ||
            !valid_range(resources.vsc_overflow, 4) || resources.vsc_overflow.bytes < vsc_overflow_bytes)
            return BuildError::InvalidVsc;
        accesses.push_back({{resources.vsc.iova, vsc->bytes}, true});
        accesses.push_back({{resources.vsc_overflow.iova, vsc_overflow_bytes}, true});
    }
    if (resources.lrz.bytes)
        accesses.push_back({resources.lrz, true});
    for (uint32_t id = 0; id < plan.planes.size(); ++id) {
        const auto& att = attachment(pass, id);
        if (!att)
            continue;
        const auto cpp = format_info(att->format).cpp;
        const auto add_flags = [&](const Surface& surface, uint32_t samples, bool write) {
            if (!surface.flags)
                return true;
            const auto& flags = *surface.flags;
            const auto pixel_bytes = cpp * samples;
            const auto block_width = pixel_bytes <= 4 ? 16u : std::max(4u, 64u / pixel_bytes);
            const auto block_height = pixel_bytes == 32 ? 2u : 4u;
            const uint64_t bytes = align_up(flags.row_pitch *
                align_up(align_up(pass.height, block_height) / block_height, 16), 4096);
            if (id >= depth_id || pixel_bytes > 32 || !surface.tiled ||
                !valid_range(flags.range, 4096) || flags.row_pitch % 64 ||
                flags.row_pitch / 64 > 0x7ff || flags.row_pitch < align_up(pass.width, block_width) / block_width ||
                bytes > flags.range.bytes || flags.layer_stride % 4096 ||
                (pass.layers > 1 && (flags.layer_stride < bytes ||
                    flags.layer_stride > (flags.range.bytes - bytes) / (pass.layers - 1))))
                return false;
            accesses.push_back({{flags.range.iova, flags.layer_stride * (pass.layers - 1) + bytes}, write});
            return true;
        };
        if (uses_backing(*att)) {
            const auto range = surface_access(att->backing, pass, cpp, pass.samples);
            if (!range || (id >= depth_id && !att->backing.tiled))
                return BuildError::InvalidSurface;
            if (pass.stencil && id >= depth_id) {
                const unsigned pitch_bits = id == stencil_id ? 12 : 14;
                const unsigned stride_bits = id == stencil_id ? 24 : 28;
                if (att->backing.row_pitch / 64 >= (1u << pitch_bits) ||
                    att->backing.layer_stride / 64 >= (1u << stride_bits))
                    return BuildError::InvalidSurface;
            }
            accesses.push_back({*range, stores(att->store)});
            if (!add_flags(att->backing, pass.samples, stores(att->store)))
                return BuildError::InvalidSurface;
        }
        if (resolves(att->store)) {
            const auto range = surface_access(att->resolve, pass, cpp, 1);
            if (!range || (id >= depth_id && !att->resolve.tiled))
                return BuildError::InvalidSurface;
            accesses.push_back({*range, true});
            if (!add_flags(att->resolve, 1, true))
                return BuildError::InvalidSurface;
        }
    }
    for (size_t i = 0; i < accesses.size(); ++i)
        for (size_t j = 0; j < i; ++j)
            if ((accesses[i].write || accesses[j].write) && overlaps(accesses[i].range, accesses[j].range))
                return BuildError::Aliasing;
    return BuildError::None;
}

// tu_emit_cache_flush_ccu and emit_vpc_attr_buf. These registers all use
// offsets in the Gen8 GMEM window, including the byte-aligned BASE fields.
void begin_pass(Writer& out)
{
    out.event(CCU_CLEAN_DEPTH);
    out.event(CCU_CLEAN_COLOR);
    out.event(CCU_INVALIDATE_DEPTH);
    out.event(CCU_INVALIDATE_COLOR);
    out.event(CACHE_CLEAN);
    out.event(CACHE_INVALIDATE7);
    out.packet(CP_WAIT_FOR_IDLE);

    constexpr auto c = carve();
    out.reg(RB_CCU_CACHE_CNTL(A8XX, .depth_offset = c.depth,
                              .color_cache_size = CCU_CACHE_SIZE_EIGHTH, .color_offset = c.color));
    out.packet(CP_THREAD_CONTROL, {CP_SET_THREAD_BOTH});
    out.reg(VPC_ATTR_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[3]));
    out.reg(VPC_ATTR_BUF_GMEM_BASE(A8XX, c.attr));
    out.reg(PC_ATTR_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[3]));
    out.reg(VPC_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[2]));
    out.reg(VPC_POS_BUF_GMEM_BASE(A8XX, c.pos));
    out.reg(PC_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[2]));
    out.reg(VPC_BV_POS_BUF_GMEM_BASE(A8XX, c.bv_pos));
    out.reg(VPC_BV_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[4]));
    out.reg(PC_BV_POS_BUF_GMEM_SIZE(A8XX, c.bytes_per_ccu[4]));
    out.packet(CP_THREAD_CONTROL, {CP_SET_THREAD_BR | CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE});
    out.packet(CP_REG_TEST, {A6XX_CP_REG_TEST_0_PRED_UPDATE, concurrent_binning_predicate, 0});
    out.reg(RB_BUFFER_CNTL(A8XX, 0));
    out.reg(RB_CLEAR_TARGET(A8XX, .clear_mode = CLEAR_MODE_GMEM));
    out.reg(GRAS_BIN_FOVEAT(A8XX, 0));
    out.reg(RB_BIN_FOVEAT(A8XX, 0));
    out.packet(CP_SKIP_IB2_ENABLE_GLOBAL, {0});
    out.packet(CP_SKIP_IB2_ENABLE_LOCAL, {0});
}

// tu6_emit_bin_size, tu6_emit_zs and tu6_emit_mrt. The draw IB owns
// shader, sample-mask and raster state, while these registers define GMEM.
void set_bin_mode(Writer& out, const Plan& plan, a6xx_render_mode mode,
                  bool use_lrz, std::vector<lrz::Patch>& patches)
{
    const auto w = plan.tile_width, h = plan.tile_height;
    const auto mask = mode == RENDERING_PASS && plan.hw_binning ?
        LRZ_FEEDBACK_EARLY_Z_OR_EARLY_Z_LATE_Z : LRZ_FEEDBACK_EARLY_Z_LATE_Z;
    const auto gras = GRAS_SC_BIN_CNTL(A8XX, .binw = w, .binh = h, .render_mode = mode,
                                      .force_lrz_write_dis = true, .buffers_location = BUFFERS_IN_GMEM,
                                      .force_lrz_dis = true);
    const auto rb = RB_CNTL(A8XX, .binw = w, .binh = h, .render_mode = mode,
                           .force_lrz_write_dis = true, .buffers_location = BUFFERS_IN_GMEM);
    lrz::mode_register(out, patches, use_lrz, gras,
                      GRAS_SC_BIN_CNTL(A8XX, .binw = w, .binh = h, .render_mode = mode,
                                      .buffers_location = BUFFERS_IN_GMEM, .lrz_feedback_zmode_mask = mask));
    lrz::mode_register(out, patches, use_lrz, rb,
                      RB_CNTL(A8XX, .binw = w, .binh = h, .render_mode = mode,
                              .buffers_location = BUFFERS_IN_GMEM, .lrz_feedback_zmode_mask = mask));
    out.reg(TPL1_BIN_SIZE(A8XX, .binw = w, .binh = h));
    out.reg(TPL1_A2D_BIN_SIZE(A8XX, .binw = w, .binh = h));
    out.reg(SP_BIN_SIZE(A8XX, .binw = w, .binh = h));
    out.reg(RB_RESOLVE_CNTL_3(A8XX, .binw = w, .binh = h));
}

void set_attachments(Writer& out, const Pass& pass, const Plan& plan)
{
    const auto w = plan.tile_width, h = plan.tile_height;
    for (uint32_t i = 0; i < pass.colors.size(); ++i) {
        const auto info = pass.colors[i] ? format_info(pass.colors[i]->format) : FormatInfo{0, FMT6_NONE, WZYX};
        out.reg(RB_MRT_BUF_INFO(A8XX, i, .color_format = a6xx_format(info.rb),
                                .color_tile_mode = TILE6_3, .color_swap = WZYX));
        // Every draw is GMEM-backed. Transfers use the separate RESOLVE
        // registers. Clear the sysmem bases and UBWC state from earlier passes.
        out.registers(REG_A6XX_RB_MRT_PITCH(i), {0, 0, 0, 0, plan.planes[i].offset});
        out.registers(REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(i), {0, 0, 0});
        out.reg(A6XX_SP_PS_MRT_REG(i, .color_format = a6xx_format(info.rb),
                                    .color_sint = info.numeric == tex::Numeric::Sint,
                                    .color_uint = info.numeric == tex::Numeric::Uint));
        out.reg(RB_MRT_GMEM_DIMENSION_REG(A8XX, i, .width = w, .height = h));
        if (i == 0)
            out.reg(GRAS_LRZ_MRT_BUFFER_INFO_0(A8XX, .color_format = a6xx_format(info.rb)));
    }
    const auto depth_format = !pass.depth ? (pass.stencil ? DEPTH6_32 : DEPTH6_NONE) :
        pass.depth->format == Format::Depth16 ? DEPTH6_16 :
        pass.depth->format == Format::Depth24Stencil8 ? DEPTH6_24_8 : DEPTH6_32;
    out.reg(RB_DEPTH_BUFFER_INFO(A8XX, .depth_format = depth_format,
                                 .tilemode = depth_format != DEPTH6_NONE ? TILE6_3 : TILE6_LINEAR));
    out.reg(GRAS_SU_DEPTH_BUFFER_INFO(A8XX, .depth_format = depth_format));
    const auto surface = [](const std::optional<Attachment>& att) {
        return att && uses_backing(*att) ? att->backing : Surface{};
    };
    const auto stencil = surface(pass.stencil);
    const auto depth = pass.stencil ? (pass.depth ? surface(pass.depth) : stencil) : Surface{};
    const auto depth_plane = pass.stencil && !pass.depth ? stencil_id : depth_id;
    out.registers(REG_A6XX_RB_DEPTH_BUFFER_PITCH, {depth.row_pitch / 64, uint32_t(depth.layer_stride / 64),
                  lo(depth.range.iova), hi(depth.range.iova), plan.planes[depth_plane].offset});
    out.registers(REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, {0, 0, 0});
    out.reg(RB_DEPTH_GMEM_DIMENSION(A8XX, .width = w, .height = h));
    out.reg(RB_STENCIL_BUFFER_INFO(A8XX, .separate_stencil = pass.stencil.has_value(),
                                   .tilemode = pass.stencil ? TILE6_3 : TILE6_LINEAR));
    out.registers(REG_A6XX_RB_STENCIL_BUFFER_PITCH, {stencil.row_pitch / 64, uint32_t(stencil.layer_stride / 64),
                  lo(stencil.range.iova), hi(stencil.range.iova), plan.planes[stencil_id].offset});
    out.reg(RB_STENCIL_GMEM_DIMENSION(A8XX, .width = w, .height = h));
    out.reg(RB_RESOLVE_GMEM_DIMENSION(A8XX, .width = w, .height = h));
}

void set_scissor(Writer& out, Rect rect)
{
    const auto x2 = rect.x + rect.width - 1, y2 = rect.y + rect.height - 1;
    out.reg(GRAS_SC_WINDOW_SCISSOR_TL(A8XX, .x = rect.x, .y = rect.y));
    out.reg(GRAS_SC_WINDOW_SCISSOR_BR(A8XX, .x = x2, .y = y2));
    out.reg(GRAS_A2D_SCISSOR_TL(A8XX, .x = rect.x, .y = rect.y));
    out.reg(GRAS_A2D_SCISSOR_BR(A8XX, .x = x2, .y = y2));
}

void set_window(Writer& out, uint32_t x, uint32_t y)
{
    out.reg(A6XX_RB_WINDOW_OFFSET(.x = x, .y = y));
    out.reg(A6XX_RB_RESOLVE_WINDOW_OFFSET(.x = x, .y = y));
    out.reg(SP_WINDOW_OFFSET(A8XX, .x = x, .y = y));
    out.reg(A6XX_TPL1_WINDOW_OFFSET(.x = x, .y = y));
    out.reg(TPL1_A2D_WINDOW_OFFSET(A8XX, .x = x, .y = y));
}

void vsc_bases(Writer& out, uint64_t base, const VscLayout& vsc)
{
    const uint64_t draw = base + vsc.draw_offset, size = base + vsc.draw_size_offset;
    out.packet(CP_SET_PSEUDO_REG, {
        A6XX_CP_SET_PSEUDO_REG__0_PSEUDO_REG(VSC_PIPE_DATA_DRAW_BASE), lo(draw), hi(draw),
        A6XX_CP_SET_PSEUDO_REG__0_PSEUDO_REG(VSC_SIZE_BASE), lo(size), hi(size),
        A6XX_CP_SET_PSEUDO_REG__0_PSEUDO_REG(VSC_PIPE_DATA_PRIM_BASE), lo(base), hi(base),
    });
}

void overflow_test(Writer& out, uint32_t reg, uint32_t pitch, uint64_t address)
{
    out.packet(CP_COND_WRITE5, {CP_COND_WRITE5_0_FUNCTION(WRITE_GE) | CP_COND_WRITE5_0_WRITE_MEMORY,
                               reg, 0, pitch - vsc_pad, UINT32_MAX, lo(address), hi(address),
                               pitch | vsc_overflow_flag});
}

void load_scratch(Writer& out, uint32_t count, uint64_t address)
{
    out.packet(CP_MEM_TO_SCRATCH_MEM, {count, 0, lo(address), hi(address)});
}

void test_visibility(Writer& out, uint32_t pipe, uint32_t slot, bool skip_wait = true)
{
    out.packet(CP_REG_TEST, {A6XX_CP_REG_TEST_0_SCRATCH_MEM_OFFSET(pipe) |
                             A6XX_CP_REG_TEST_0_SOURCE(SOURCE_SCRATCH_MEM) |
                             A6XX_CP_REG_TEST_0_BIT(slot) |
                             (skip_wait ? A6XX_CP_REG_TEST_0_SKIP_WAIT_FOR_ME : 0u)});
}

// Turnip grows the pitch after fence retirement. For this submission use the
// freedreno visibility-override path before any tile consumes the bad stream.
// Keep the transfer predicates enabled with all-visible masks on that path.
void select_visibility_stream(Writer& out, uint64_t overflow, uint64_t visibility)
{
    load_scratch(out, vsc_overflow_status_bytes / sizeof(uint32_t), overflow);
    out.packet(CP_REG_TEST, {A6XX_CP_REG_TEST_0_PRED_UPDATE, vsc_predicates, 1u << vsc_valid_bit});
    for (uint32_t stream = 0; stream < 2; ++stream) {
        test_visibility(out, stream, 0, false);
        const auto condition = out.begin_visibility_test();
        out.packet(CP_REG_TEST, {A6XX_CP_REG_TEST_0_PRED_UPDATE, vsc_predicates, 1u << vsc_fallback_bit});
        out.end_visibility_test(condition);
    }
    load_scratch(out, num_vsc_pipes, visibility);
    const auto fallback = out.begin_visibility_test(vsc_fallback_bit);
    load_scratch(out, num_vsc_pipes, overflow + vsc_overflow_status_bytes);
    out.end_visibility_test(fallback);
}

// tu6_emit_binning_pass and tu6_tile_render_begin, with concurrent binning
// disabled. BV still advances its count before BR reads visibility.
void binning_pass(Writer& out, const Pass& pass, const Plan& plan,
                  const Resources& resources, const VscLayout& vsc, std::vector<lrz::Patch>& patches)
{
    vsc_bases(out, resources.vsc.iova, vsc);
    set_bin_mode(out, plan, BINNING_PASS, resources.lrz.bytes != 0, patches);
    set_scissor(out, {0, 0, pass.width, pass.height});
    out.marker(RM6_BIN_VISIBILITY);
    out.packet(CP_SET_VISIBILITY_OVERRIDE, {1});
    out.packet(CP_SET_MODE, {1});
    out.packet(CP_WAIT_FOR_IDLE);
    out.reg(A6XX_VFD_RENDER_MODE(.render_mode = BINNING_PASS));
    out.reg(VSC_BIN_SIZE(A8XX, .binw = plan.tile_width, .binh = plan.tile_height));
    out.reg(A6XX_VSC_EXPANDED_BIN_CNTL(.nx = plan.tiles_x, .ny = plan.tiles_y));

    std::array<uint32_t, num_vsc_pipes> records{};
    for (uint32_t i = 0; i < records.size(); ++i) {
        const auto& pipe = plan.pipes[i];
        records[i] = lo(A6XX_VSC_PIPE_CONFIG_REG(i, .x = pipe.x, .y = pipe.y,
                                                .w = pipe.width, .h = pipe.height).value);
    }
    out.registers(REG_A6XX_VSC_PIPE_CONFIG_REG(0), records);
    out.reg(A6XX_VSC_PIPE_DATA_PRIM_STRIDE(vsc.prim_pitch));
    out.reg(A6XX_VSC_PIPE_DATA_PRIM_LENGTH(vsc.prim_pitch - vsc_pad));
    out.reg(A6XX_VSC_PIPE_DATA_DRAW_STRIDE(vsc.draw_pitch));
    out.reg(A6XX_VSC_PIPE_DATA_DRAW_LENGTH(vsc.draw_pitch - vsc_pad));
    out.reg(VSC_UNKNOWN_0D08(A8XX, 0));
    out.event(VSC_BINNING_START);
    set_window(out, 0, 0);
    out.call(resources.binning_ib);
    out.packet(CP_SET_DRAW_STATE, {CP_SET_DRAW_STATE__0_DISABLE |
                                   CP_SET_DRAW_STATE__0_GROUP_ID(draw_group_const), 0, 0});
    out.event(VSC_BINNING_END);
    out.event(CACHE_CLEAN);
    out.packet(CP_WAIT_FOR_IDLE);
    out.packet(CP_WAIT_FOR_ME);
    const auto overflow = resources.vsc_overflow.iova;
    for (uint32_t i = 0; i < plan.pipes_x * plan.pipes_y; ++i) {
        overflow_test(out, REG_A6XX_VSC_PIPE_DATA_DRAW_SIZE(i), vsc.draw_pitch, overflow);
        overflow_test(out, REG_A6XX_VSC_PIPE_DATA_PRIM_SIZE(i), vsc.prim_pitch, overflow + 4);
    }
    out.packet(CP_WAIT_MEM_WRITES);
    out.packet(CP_SET_VISIBILITY_OVERRIDE, {0});
    out.packet(CP_SET_MODE, {0});

    const auto visibility = resources.vsc.iova + vsc.visibility_offset;
    out.packet(CP_REG_TO_MEM, {CP_REG_TO_MEM_0_REG(REG_A6XX_VSC_CHANNEL_VISIBILITY(0)) |
                               CP_REG_TO_MEM_0_CNT(num_vsc_pipes), lo(visibility), hi(visibility)});
    out.packet(CP_WAIT_MEM_WRITES);
    out.packet(CP_WAIT_FOR_ME);
    out.packet(CP_THREAD_CONTROL, {CP_SET_THREAD_BV});
    out.packet(CP_EVENT_WRITE7, {CP_EVENT_WRITE7_0_EVENT(DUMMY_EVENT) | CP_EVENT_WRITE7_0_INC_BV_COUNT});
    out.marker(RM7_BIN_VISIBILITY_END);
    out.packet(CP_THREAD_CONTROL, {CP_SET_THREAD_BR});
    out.packet(CP_BV_BR_COUNT_OPS, {CP_BV_BR_COUNT_OPS_0_OP(PIPE_BR_WAIT_FOR_BV)});
    vsc_bases(out, resources.vsc.iova, vsc);
    select_visibility_stream(out, overflow, visibility);
}

// tu6_emit_tile_select. Edge-pipe rows use the edge pipe's actual width.
void select_tile(Writer& out, const Plan& plan, Rect tile, uint32_t tile_x, uint32_t tile_y,
                 const VscLayout* vsc, uint32_t& pipe, uint32_t& slot,
                 bool use_lrz, std::vector<lrz::Patch>& patches)
{
    out.marker(RM6_BIN_RENDER_START, true);
    set_bin_mode(out, plan, RENDERING_PASS, use_lrz, patches);
    out.reg(A6XX_VFD_RENDER_MODE(.render_mode = RENDERING_PASS));
    set_scissor(out, tile);
    set_window(out, tile_x * plan.tile_width, tile_y * plan.tile_height);
    // The unbinned sequence sets override at each new tile. A valid VSC
    // stream replaces it after selecting a bin.
    out.packet(CP_SET_VISIBILITY_OVERRIDE, {1});
    if (vsc) {
        pipe = tile_y / plan.pipe_h * plan.pipes_x + tile_x / plan.pipe_w;
        const auto p = plan.pipes[pipe];
        slot = (tile_y - p.y) * p.width + tile_x - p.x;
        const auto valid = out.begin_visibility_test(vsc_valid_bit);
        out.packet(CP_WAIT_FOR_ME);
        out.packet(CP_SET_MODE, {0});
        out.packet(CP_SET_BIN_DATA5_OFFSET, {
            CP_SET_BIN_DATA5_0_VSC_SIZE(p.width * p.height) | CP_SET_BIN_DATA5_0_VSC_N(slot) |
            CP_SET_BIN_DATA5_0_VSC_MASK(1) | CP_SET_BIN_DATA5_0_ABS_MASK(ABS_MASK),
            uint32_t{1} << slot, pipe * vsc->draw_pitch, pipe * 4, pipe * vsc->prim_pitch,
        });
        out.packet(CP_SET_VISIBILITY_OVERRIDE, {0});
        out.end_visibility_test(valid);
    }
    out.packet(CP_SET_MODE, {0});
}

void blit_window(Writer& out, Rect rect, bool align)
{
    const uint32_t x2 = rect.x + rect.width, y2 = rect.y + rect.height;
    out.reg(A6XX_RB_RESOLVE_CNTL_1(.x = align ? rect.x / 16 * 16 : rect.x,
                                 .y = align ? rect.y / 4 * 4 : rect.y));
    out.reg(A6XX_RB_RESOLVE_CNTL_2(.x = (align ? align_up(x2, 16) : x2) - 1,
                                 .y = (align ? align_up(y2, 4) : y2) - 1));
}

a3xx_msaa_samples msaa(uint32_t samples)
{
    return a3xx_msaa_samples(std::countr_zero(samples));
}

void blit_flags(Writer& out, uint32_t reg, const Surface& surface, uint32_t layer)
{
    const auto& flags = surface.flags;
    const uint64_t base = flags ? flags->range.iova + layer * flags->layer_stride : 0;
    out.registers(reg, {lo(base), hi(base), flags ? flags->row_pitch / 64 : 0});
}

// event_blit_setup/run, tu7_generic_layer_clear and tu_emit_resolve_group.
// Close each group before reusing BUFFER_ID (including on another layer).
void transfer(Writer& out, const Attachment& att, uint32_t id, const Plane& plane,
              uint32_t layer, uint32_t samples, a6xx_blit_event_type type,
              const Surface& surface, uint32_t surface_samples)
{
    const auto info = format_info(att.format);
    const bool depth_stencil = id >= depth_id;
    const bool integer = info.numeric == tex::Numeric::Uint || info.numeric == tex::Numeric::Sint;
    const auto swap = surface.tiled ? WZYX : a3xx_color_swap(info.swap);
    if (type == BLIT_EVENT_CLEAR)
        out.registers(REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0, att.clear);
    out.reg(A6XX_RB_RESOLVE_GMEM_BUFFER_INFO(msaa(samples)));
    out.reg(A6XX_RB_RESOLVE_CNTL_0(0));
    out.reg(A6XX_RB_RESOLVE_OPERATION(.type = type, .sample_0 = depth_stencil || integer, .depth = depth_stencil,
                                    .clear_mask = type == BLIT_EVENT_CLEAR ? att.clear_mask : 0u, .buffer_id = id));
    // The event uses sysmem format metadata even for a GMEM-only clear.
    const auto sys_info = A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO(
        .tile_mode = surface.tiled ? TILE6_3 : TILE6_LINEAR, .flags = surface.flags.has_value(), .samples = msaa(surface_samples),
        .color_swap = swap, .color_format = a6xx_format(info.rb));
    const uint64_t base = surface.range.iova + surface.layer_stride * layer;
    out.registers(sys_info.reg, {lo(sys_info.value), lo(base), hi(base), surface.row_pitch / 64});
    blit_flags(out, REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE, surface, layer);

    // No ABI GMEM IOVA participates in this sum on CHIP.A8XX.
    const uint32_t offset = plane.offset + layer * plane.layer_stride;
    out.reg(A6XX_RB_RESOLVE_GMEM_BUFFER_BASE(offset));
    out.event(CCU_RESOLVE);
    out.event(CCU_END_RESOLVE_GROUP);
}

// A830 store_cp_blit (tu_clear_blit.cc). Read the on-chip samples directly
// so memoryless and store-and-resolve attachments need no second pass.
void resolve_color(Writer& out, const tex::FormatInfo& f, const Surface& dst,
                   const Pass& pass, const Plan& plan, const Plane& plane, uint32_t layer)
{
    const auto fmt = a6xx_format(f.rb());
    const bool srgb = f.numeric == tex::Numeric::Srgb;
    const bool half = f.numeric == tex::Numeric::Float &&
                      (f.bytes == 2 * f.channels || f.format == tex::Format::rg11b10_float);
    const bool narrow = f.bytes == f.channels;
    const auto ifmt = f.integer() ? (narrow ? R2D_INT8 : f.bytes == 2 * f.channels ? R2D_INT16 : R2D_INT32) :
        srgb ? R2D_UNORM8_SRGB : narrow ? R2D_UNORM8 :
        half || f.format == tex::Format::rgb9e5_float ? R2D_FLOAT16 : R2D_FLOAT32;
    const auto type = f.numeric == tex::Numeric::Sint ? OUTPUT_IFMT_2D_SINT :
                      f.numeric == tex::Numeric::Uint ? OUTPUT_IFMT_2D_UINT : OUTPUT_IFMT_2D_FLOAT;
    const auto r = area(pass);
    out.reg(GRAS_A2D_DEST_TL(A8XX, .x = r.x, .y = r.y));
    out.reg(GRAS_A2D_DEST_BR(A8XX, .x = r.x + r.width - 1, .y = r.y + r.height - 1));
    out.reg(GRAS_A2D_SRC_XMIN(A8XX, int32_t(r.x)));
    out.reg(GRAS_A2D_SRC_XMAX(A8XX, int32_t(r.x + r.width - 1)));
    out.reg(GRAS_A2D_SRC_YMIN(A8XX, int32_t(r.y)));
    out.reg(GRAS_A2D_SRC_YMAX(A8XX, int32_t(r.y + r.height - 1)));
    out.reg(A6XX_RB_A2D_PIXEL_CNTL(.pixel_op = PIXEL_OP_DISABLED,
        .color_src_factor = FACTOR_ZERO, .color_dst_factor = FACTOR_ZERO,
        .alpha_src_factor = FACTOR_ZERO, .alpha_dst_factor = FACTOR_ZERO));
    out.reg(A6XX_RB_A2D_BLT_CNTL(.color_format = fmt, .scissor = true, .mask = 15, .ifmt = ifmt));
    out.reg(GRAS_A2D_BLT_CNTL(A8XX, .color_format = fmt, .scissor = true, .mask = 15, .ifmt = ifmt));
    out.reg(TPL1_A2D_BLT_CNTL(A8XX, .type = A6XX_TEX_2D));
    out.reg(SP_A2D_OUTPUT_INFO(A8XX, .half_precision = half, .ifmt_type = type,
                               .color_format = fmt, .srgb = srgb, .mask = 15));
    out.reg(A6XX_RB_A2D_DEST_BUFFER_INFO(.color_format = fmt, .tile_mode = dst.tiled ? TILE6_3 : TILE6_LINEAR,
                                        .color_swap = dst.tiled ? WZYX : a3xx_color_swap(f.rb_swap()),
                                        .flags = dst.flags.has_value(), .srgb = srgb));
    const auto address = dst.range.iova + layer * dst.layer_stride;
    out.registers(REG_A6XX_RB_A2D_DEST_BUFFER_BASE, {lo(address), hi(address), dst.row_pitch / 64});
    blit_flags(out, REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, dst, layer);
    out.reg(TPL1_A2D_SRC_TEXTURE_INFO(A8XX, .color_format = a6xx_format(f.hw_format),
        .tile_mode = TILE6_2, .color_swap = WZYX, .srgb = srgb, .samples = msaa(pass.samples),
        .samples_average = !f.integer(), .unk20 = true, .unk22 = true));
    out.reg(TPL1_A2D_SRC_TEXTURE_SIZE(A8XX, .width = pass.width, .height = pass.height));
    out.registers(__TPL1_A2D_SRC_TEXTURE_BASE<A8XX>({}).reg, {plane.offset + layer * plane.layer_stride, 0});
    out.reg(TPL1_A2D_SRC_TEXTURE_PITCH(A8XX, .pitch = plan.tile_width * plane.bytes_per_pixel));
    out.event(CACHE_INVALIDATE7);
    out.event(CCU_RESOLVE_CLEAN);
    out.packet(CP_WAIT_FOR_IDLE);
    out.packet(CP_BLIT, {CP_BLIT_0_OP(BLIT_OP_SCALE)});
    out.event(CCU_CLEAN_COLOR);
}

enum class TilePhase { Load, Store };

uint32_t transfer_tile(Writer& out, const Pass& pass, const Plan& plan, Rect region, TilePhase phase,
                       bool drawless, bool binned, uint32_t pipe, uint32_t slot, CommandStream& stats)
{
    uint32_t conditional_transfers = 0;
    for (uint32_t id = 0; id < plan.planes.size(); ++id) {
        const auto& att = attachment(pass, id);
        const bool load = phase == TilePhase::Load;
        if (!att || (load ? att->load == LoadAction::DontCare : att->store == StoreAction::DontCare))
            continue;

        const bool unchanged_if_empty = att->allow_empty_tile_skip &&
            att->load == LoadAction::Load && att->store == StoreAction::Store;
        if (drawless && unchanged_if_empty)
            continue;
        const bool gated = binned && unchanged_if_empty;
        size_t condition = 0;
        if (gated) {
            test_visibility(out, pipe, slot);
            condition = out.begin_visibility_test();
        }
        blit_window(out, region, !load || att->load == LoadAction::Load);
        const uint64_t pixels = uint64_t(region.width) * region.height;
        for (uint32_t layer = 0; layer < pass.layers; ++layer) {
            const auto& plane = plan.planes[id];
            const uint64_t multisample_bytes = pixels * plane.bytes_per_pixel;
            const auto count_transfer = [&](uint64_t bytes) {
                ++stats.transfer_events;
                stats.transfer_bytes += bytes;
            };
            if (load) {
                const bool clear = att->load == LoadAction::Clear;
                if (preserve_aspect(*att)) {
                    blit_window(out, region, true);
                    transfer(out, *att, id, plane, layer, pass.samples, BLIT_EVENT_LOAD, att->backing, pass.samples);
                    count_transfer(multisample_bytes);
                    blit_window(out, region, false);
                }
                Surface clear_surface{};
                clear_surface.tiled = id >= depth_id;
                transfer(out, *att, id, plane, layer, pass.samples,
                         clear ? BLIT_EVENT_CLEAR : BLIT_EVENT_LOAD,
                         clear ? clear_surface : att->backing, pass.samples);
                if (!clear)
                    count_transfer(multisample_bytes);
            } else {
                if (resolves(att->store)) {
                    if (const auto* format = resolve_2d(att->format))
                        resolve_color(out, *format, att->resolve, pass, plan, plane, layer);
                    else
                        transfer(out, *att, id, plane, layer, pass.samples, BLIT_EVENT_STORE, att->resolve, 1);
                    count_transfer(multisample_bytes / pass.samples);
                }
                if (stores(att->store)) {
                    transfer(out, *att, id, plane, layer, pass.samples, BLIT_EVENT_STORE, att->backing, pass.samples);
                    count_transfer(multisample_bytes);
                }
            }
        }
        if (gated) {
            out.end_visibility_test(condition);
            conditional_transfers += pass.layers;
        }
    }
    return conditional_transfers;
}

Rect intersect(Rect x, Rect y)
{
    const auto left = std::max(x.x, y.x), top = std::max(x.y, y.y);
    const auto right = std::min(x.x + x.width, y.x + y.width);
    const auto bottom = std::min(x.y + x.height, y.y + y.height);
    return {left, top, right > left ? right - left : 0, bottom > top ? bottom - top : 0};
}

} // namespace

CommandStream build(const Pass& pass, const Resources& resources)
{
    CommandStream result;
    auto layout = plan(pass);
    if (!layout) {
        result.error = BuildError::InvalidPass;
        return result;
    }
    if (pass.binning == Binning::Automatic && !resources.draw_ib.bytes && !resources.draw_ib.iova &&
        !pass.transform_feedback && !pass.primitive_query)
        layout->hw_binning = false;
    result.layout = *layout;
    if (layout->use_sysmem)
        return result;

    const auto vsc = vsc_layout(resources.draw_pitch, resources.prim_pitch);
    std::optional<lrz::Layout> lrz_layout;
    if (resources.lrz.bytes || resources.lrz.iova) {
        lrz_layout = lrz::layout(pass.width, pass.height, pass.samples, pass.layers);
        if (!lrz_layout || !pass.depth || !lrz::can_clear(*pass.depth) ||
            !valid_range(resources.lrz, 256) ||
            resources.lrz.bytes < lrz_layout->total_bytes) {
            result.error = BuildError::InvalidSurface;
            return result;
        }
    }
    result.error = validate_resources(pass, *layout, resources, vsc);
    if (result.error != BuildError::None)
        return result;

    // A binned stream's visibility belongs to one binning pass over every tile.
    const bool partial = resources.partial_tiles && !layout->hw_binning;
    if (resources.first_tile && (!partial || resources.first_tile >= layout->tiles_x * layout->tiles_y)) {
        result.error = BuildError::InvalidPass;
        return result;
    }
    const uint32_t word_limit = resources.max_words ? std::min(resources.max_words, max_ib_words) : max_ib_words;

    Writer out(result.words);
    out.packet(CP_THREAD_CONTROL, {CP_SET_THREAD_BR | CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE});
    result.thread_select_words = result.words.size();
    lrz::disable(out);
    begin_pass(out);
    if (lrz_layout) {
        const auto start = out.size();
        const auto mrt0 = pass.colors[0] ? a6xx_format(format_info(pass.colors[0]->format).rb) : FMT6_NONE;
        out.reg(GRAS_LRZ_MRT_BUFFER_INFO_0(A8XX, .color_format = mrt0));
        lrz::clear(out, pass, resources.lrz.iova, *lrz_layout);
        lrz::skip_when_disabled(result.lrz_patches, start, out.size());
    }
    const bool drawless = !resources.draw_ib.bytes;
    const bool binned = layout->hw_binning;
    if (binned)
        binning_pass(out, pass, *layout, resources, *vsc, result.lrz_patches);
    set_attachments(out, pass, *layout);

    uint32_t emitted = 0;
    for (uint32_t y = 0; y < layout->tiles_y && !result.next_tile; ++y) {
        for (uint32_t x = 0; x < layout->tiles_x; ++x) {
            const uint32_t index = y * layout->tiles_x + x;
            if (index < resources.first_tile)
                continue;
            const Rect tile{x * layout->tile_width, y * layout->tile_height,
                            layout->tile_width, layout->tile_height};
            const auto region = intersect(area(pass), tile);
            if (!region.width || !region.height)
                continue;
            const size_t tile_start = result.words.size();
            const auto events = result.transfer_events, bytes = result.transfer_bytes;
            uint32_t pipe = 0, slot = 0;
            select_tile(out, *layout, region, x, y, binned ? &*vsc : nullptr, pipe, slot,
                        lrz_layout.has_value(), result.lrz_patches);
            const auto loads = transfer_tile(out, pass, *layout, region, TilePhase::Load, drawless, binned, pipe, slot, result);
            out.event(CCU_RESOLVE_CLEAN);
            out.packet(CP_WAIT_FOR_IDLE);
            if (lrz_layout) {
                const auto start = out.size();
                lrz::buffer(out, pass, resources.lrz.iova, *lrz_layout);
                lrz::skip_when_disabled(result.lrz_patches, start, out.size());
            }
            out.call(resources.draw_ib);
            if (binned) {
                const auto valid = out.begin_visibility_test(vsc_valid_bit);
                out.marker(RM6_BIN_END_OF_DRAWS, true);
                out.end_visibility_test(valid);
            }
            out.packet(CP_WAIT_FOR_IDLE);
            const auto stores = transfer_tile(out, pass, *layout, region, TilePhase::Store, drawless, binned, pipe, slot, result);
            if (loads || stores) {
                result.transfer_visibility_masks[pipe] |= uint32_t{1} << slot;
                result.conditional_transfers_per_tile = loads + stores;
            }
            out.packet(CP_WAIT_FOR_IDLE);
            out.marker(RM6_BIN_RENDER_END);
            // Seven words close the pass (tu6_tile_render_end below).
            if (result.words.size() > word_limit - 7) {
                if (partial && emitted) {
                    // Each tile loads, renders and stores (or resolves) on its own,
                    // so the next stream starts here and every tile runs once.
                    result.words.resize(tile_start);
                    result.transfer_events = events;
                    result.transfer_bytes = bytes;
                    result.next_tile = index;
                    break;
                }
                result.words.clear();
                result.error = BuildError::CommandTooLarge;
                return result;
            }
            ++emitted;
        }
    }
    if (lrz_layout) {
        const auto start = out.size();
        lrz::flush(out, pass, resources.lrz.iova, *lrz_layout);
        lrz::skip_when_disabled(result.lrz_patches, start, out.size());
    }
    // tu6_tile_render_end. Ring framing and the fence remain the caller's.
    out.packet(CP_EVENT_WRITE7, {CP_EVENT_WRITE7_0_EVENT(DUMMY_EVENT) |
                                (binned ? CP_EVENT_WRITE7_0_INC_BR_COUNT : 0u) |
                                CP_EVENT_WRITE7_0_CLEAR_RENDER_RESOURCE |
                                CP_EVENT_WRITE7_0_WRITE_DST(EV_DST_ONCHIP) |
                                CP_EVENT_WRITE7_0_WRITE_ENABLED,
                                resource_overflow_register, 0, 0});
    out.event(CCU_RESOLVE_CLEAN);
    return result;
}

} // namespace piano::a830::tiler
