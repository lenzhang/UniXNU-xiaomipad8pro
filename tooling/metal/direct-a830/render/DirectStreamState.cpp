/* SPDX-License-Identifier: MIT */
#include "DirectStreamState.hpp"

#include "../RegisterPack.hpp"
#include "DirectRenderTransport.hpp"
#include "adreno_pm4.xml.h"

#include <algorithm>
#include <array>

namespace piano::a830::render {
namespace {

using G = StreamStateGroup;

constexpr StreamStateRegister entry(fd_reg_pair pair, G group, const char* name, const char* reference)
{
    return {pair.reg, uint32_t(pair.value), group, name, reference};
}

constexpr StreamStateRegister raw(uint32_t reg, uint32_t value, G group, const char* name, const char* reference)
{
    return {reg, value, group, name, reference};
}

// fd_gras_shading_rate_lut (freedreno_vrs.h:88-104): vk_to_hw_shading_rate_lut (:34-54) packed as
// eight 4-bit hardware rates per register, the invalid rate written as 0.
constexpr uint32_t shading_rate_lut(unsigned index)
{
    constexpr uint32_t invalid = 11;
    // [VK_SHADING_RATE(w, h) = h << 2 | w] = (w << 2 | h), log2 sizes up to 4; 8 is invalid.
    uint32_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned vk = index * 8 + i, w = vk & 3, h = vk >> 2;
        uint32_t rate = w == 3 || h == 3 ? invalid : (w << 2 | h);
        if (rate == invalid)
            rate = 0;
        value |= rate << (4 * i);
    }
    return value;
}
static_assert(shading_rate_lut(0) == 0x09510840 && shading_rate_lut(1) == 0x00000a62);

// Turnip's tess buffer sizes for gen8 (TU_TESS<A8XX>, tu_device.h:523-528): "sized for two draws".
constexpr uint32_t kTessFactorSize = 0x4040;
constexpr uint32_t kTessParamSize = 0x40000;

// A830's props that gate tu6_init_static_regs (freedreno_devices.py at ede73731): a7xx_base gives
// has_attachment_shading_rate and has_early_preamble; has_cp_reg_write is not set, so the stereo
// control is a plain register write; drirc's use_tex_coord_round_nearest_even_mode defaults to off.
std::vector<StreamStateRegister> build()
{
    std::vector<StreamStateRegister> r = {
        // a8xx_base_raw_magic_regs, written in order by the magic loop (tu_cmd_buffer.cc:2200-2233);
        // TPL1_PS_ROTATION_CNTL (magic 0x4) and TPL1_PS_SWIZZLE_CNTL are written again below.
        entry(GRAS_BIN_FOVEAT_XY_FDM_OFFSET(A8XX, 0, .dword = 0), G::Magic, "GRAS_BIN_FOVEAT_XY_FDM[0].OFFSET", "freedreno_devices.py:1409"),
        entry(GRAS_BIN_FOVEAT_XY_FDM_OFFSET(A8XX, 1, .dword = 0), G::Magic, "GRAS_BIN_FOVEAT_XY_FDM[1].OFFSET", "freedreno_devices.py:1410"),
        entry(GRAS_BIN_FOVEAT_XY_FDM_OFFSET(A8XX, 2, .dword = 0), G::Magic, "GRAS_BIN_FOVEAT_XY_FDM[2].OFFSET", "freedreno_devices.py:1411"),
        entry(GRAS_BIN_FOVEAT_XY_FDM_OFFSET(A8XX, 3, .dword = 0), G::Magic, "GRAS_BIN_FOVEAT_XY_FDM[3].OFFSET", "freedreno_devices.py:1412"),
        entry(GRAS_BIN_FOVEAT_XY_FDM_OFFSET(A8XX, 4, .dword = 0), G::Magic, "GRAS_BIN_FOVEAT_XY_FDM[4].OFFSET", "freedreno_devices.py:1413"),
        entry(GRAS_BIN_FOVEAT_XY_FDM_OFFSET(A8XX, 5, .dword = 0), G::Magic, "GRAS_BIN_FOVEAT_XY_FDM[5].OFFSET", "freedreno_devices.py:1414"),
        raw(REG_A6XX_RB_UNKNOWN_8818, 0, G::Magic, "RB_UNKNOWN_8818", "freedreno_devices.py:1416, tu_cmd_buffer.cc:2267"),
        raw(REG_A6XX_RB_UNKNOWN_8819, 0, G::Magic, "RB_UNKNOWN_8819", "freedreno_devices.py:1417"),
        raw(REG_A6XX_RB_UNKNOWN_881A, 0, G::Magic, "RB_UNKNOWN_881A", "freedreno_devices.py:1418"),
        raw(REG_A6XX_RB_UNKNOWN_881B, 0, G::Magic, "RB_UNKNOWN_881B", "freedreno_devices.py:1419"),
        raw(REG_A6XX_RB_UNKNOWN_881C, 0, G::Magic, "RB_UNKNOWN_881C", "freedreno_devices.py:1420"),
        raw(REG_A6XX_RB_UNKNOWN_881D, 0, G::Magic, "RB_UNKNOWN_881D", "freedreno_devices.py:1421"),
        raw(REG_A6XX_RB_UNKNOWN_881E, 0, G::Magic, "RB_UNKNOWN_881E", "freedreno_devices.py:1422"),
        entry(RB_LRZ_CNTL2(A8XX, .dword = 0), G::Magic, "RB_LRZ_CNTL2", "freedreno_devices.py:1423"),
        entry(RB_RESOLVE_CNTL_5(A8XX, .dword = 1), G::Magic, "RB_RESOLVE_CNTL_5", "freedreno_devices.py:1424"),
        entry(SP_UNKNOWN_AB01(A8XX, .dword = 0), G::Magic, "SP_UNKNOWN_AB01", "freedreno_devices.py:1426"),
        entry(SP_HLSQ_MODE_CNTL(A8XX, .dword = 0), G::Magic, "SP_HLSQ_MODE_CNTL", "freedreno_devices.py:1427"),
        entry(SP_UNKNOWN_AB23(A8XX, .dword = 0), G::Magic, "SP_UNKNOWN_AB23", "freedreno_devices.py:1428"),
        entry(PC_UNKNOWN_980B(A8XX, .dword = 0x00800280), G::Magic, "PC_UNKNOWN_980B", "freedreno_devices.py:1433"),
        entry(PC_MODE_CNTL(A8XX, .dword = 0x00003f00), G::Magic, "PC_MODE_CNTL", "freedreno_devices.py:1434"),

        // tu6_init_static_regs<A8XX> (tu_cmd_buffer.cc at ede73731).
        entry(GRAS_LRZ_QUALITY_LOOKUP_TABLE_REG(A8XX, 0, shading_rate_lut(0)), G::Static,
              "GRAS_LRZ_QUALITY_LOOKUP_TABLE[0]", "tu_cmd_buffer.cc:2236 (has_attachment_shading_rate)"),
        entry(GRAS_LRZ_QUALITY_LOOKUP_TABLE_REG(A8XX, 1, shading_rate_lut(1)), G::Static,
              "GRAS_LRZ_QUALITY_LOOKUP_TABLE[1]", "tu_cmd_buffer.cc:2238"),
        raw(REG_A6XX_SP_PERFCTR_SHADER_MASK, 0x3f, G::Static, "SP_PERFCTR_SHADER_MASK", "tu_cmd_buffer.cc:2245"),
        entry(SP_GFX_USIZE(A8XX), G::Static, "SP_GFX_USIZE", "tu_cmd_buffer.cc:2253"),
        raw(REG_A6XX_TPL1_PS_ROTATION_CNTL, 0, G::Static, "TPL1_PS_ROTATION_CNTL", "tu_cmd_buffer.cc:2254 (after magic 0x4)"),
        raw(REG_A6XX_SP_UNKNOWN_A9A8, 0, G::Static, "SP_UNKNOWN_A9A8", "tu_cmd_buffer.cc:2257"),
        entry(A6XX_SP_MODE_CNTL(.constant_demotion_enable = true, .isammode = ISAMMODE_GL,
                                .shared_consts_enable = false),
              G::Static, "SP_MODE_CNTL", "tu_cmd_buffer.cc:2258-2260"),
        entry(A6XX_VFD_MODE_CNTL(.vertex = true, .instance = true), G::Static, "VFD_MODE_CNTL", "tu_cmd_buffer.cc:2262"),
        raw(REG_A6XX_RB_MODE_CNTL, 0x00000010, G::Static, "RB_MODE_CNTL", "tu_cmd_buffer.cc:2263"),
        entry(GRAS_MODE_CNTL(A8XX, 0x2), G::Static, "GRAS_MODE_CNTL", "tu_cmd_buffer.cc:2265"),
        entry(VPC_REPLACE_MODE_CNTL(A8XX, false), G::Static, "VPC_REPLACE_MODE_CNTL", "tu_cmd_buffer.cc:2280"),
        entry(VPC_ROTATION_CNTL(A8XX), G::Static, "VPC_ROTATION_CNTL", "tu_cmd_buffer.cc:2281"),
        entry(VPC_SO_OVERRIDE(A8XX, true), G::Static, "VPC_SO_OVERRIDE", "tu_cmd_buffer.cc:2283"),
        raw(REG_A6XX_TPL1_PS_SWIZZLE_CNTL, 0, G::Static, "TPL1_PS_SWIZZLE_CNTL", "tu_cmd_buffer.cc:2285"),
        entry(GRAS_SC_SCREEN_SCISSOR_CNTL(A8XX), G::Static, "GRAS_SC_SCREEN_SCISSOR_CNTL", "tu_cmd_buffer.cc:2287"),
        entry(TPL1_MODE_CNTL(A8XX, .isammode = ISAMMODE_GL, .texcoordroundmode = COORD_TRUNCATE,
                             .nearestmipsnap = CLAMP_ROUND_TRUNCATE, .destdatatypeoverride = true,
                             .clamp_disable = true),
              G::Static, "TPL1_MODE_CNTL", "tu_cmd_buffer.cc:2301-2307"),
        entry(SP_REG_PROG_ID_3(A8XX, .dword = 0xfc), G::Static, "SP_REG_PROG_ID_3", "tu_cmd_buffer.cc:2308"),
        raw(REG_A6XX_VFD_RENDER_MODE, 0, G::Static, "VFD_RENDER_MODE", "tu_cmd_buffer.cc:2310"),
        entry(A6XX_RB_ALPHA_TEST_CNTL(), G::Static, "RB_ALPHA_TEST_CNTL", "tu_cmd_buffer.cc:2312"),
        entry(SP_ALPHA_TEST_CNTL(A8XX), G::Static, "SP_ALPHA_TEST_CNTL", "tu_cmd_buffer.cc:2314"),
        entry(PC_HS_BUFFER_SIZE(A8XX, kTessParamSize), G::Static, "PC_HS_BUFFER_SIZE", "tu_cmd_buffer.cc:2341"),
        entry(PC_TF_BUFFER_SIZE(A8XX, kTessFactorSize), G::Static, "PC_TF_BUFFER_SIZE", "tu_cmd_buffer.cc:2346"),
        entry(A6XX_SP_PS_CNTL_0(), G::Static, "SP_PS_CNTL_0", "tu_cmd_buffer.cc:2365 (has_early_preamble)"),
        entry(SP_VS_CONST_CONFIG(A8XX, .constlen = 8, .enabled = true), G::Static, "SP_VS_CONST_CONFIG",
              "tu_cmd_buffer.cc:2372-2375"),
        // tu_init_hw_rp<A8XX>.
        entry(VPC_UNKNOWN_CNTL(A8XX), G::Static, "VPC_UNKNOWN_CNTL", "tu_cmd_buffer.cc:2458"),
        entry(RB_A2D_DEST_BUFFER_ARRAY_PITCH(A8XX), G::Static, "RB_A2D_DEST_BUFFER_ARRAY_PITCH", "tu_cmd_buffer.cc:2459"),

        // Turnip writes these per pipeline; for every pipeline Metal can build the value is the one
        // below (view mask 0, a vertex stage without per-view positions, no conservative
        // rasterization, shading rate disabled, standard sample locations).
        entry(PC_STEREO_RENDERING_CNTL(A8XX, .enable = false, .disablemultipos = true, .views = 1),
              G::PipelineConstant, "PC_STEREO_RENDERING_CNTL", "tu_shader.cc:2919-2923 (tu6_emit_vs, view_mask 0)"),
        entry(A6XX_VFD_STEREO_RENDERING_CNTL(.enable = false, .disablemultipos = true, .views = 1),
              G::PipelineConstant, "VFD_STEREO_RENDERING_CNTL", "tu_shader.cc:2938-2942"),
        entry(VPC_STEREO_RENDERING_CNTL(A8XX, .enable = false, .disablemultipos = true, .views = 1),
              G::PipelineConstant, "VPC_STEREO_RENDERING_CNTL", "tu_shader.cc:2950-2954"),
        entry(VPC_STEREO_RENDERING_VIEWMASK(A8XX, 0), G::PipelineConstant, "VPC_STEREO_RENDERING_VIEWMASK",
              "tu_shader.cc:2956"),
        entry(GRAS_SU_STEREO_CNTL(A8XX), G::PipelineConstant, "GRAS_SU_STEREO_CNTL",
              "tu_pipeline.cc:3537-3540 (tu6_emit_rast, multiview off)"),
        entry(PC_DGEN_SU_CONSERVATIVE_RAS_CNTL(A8XX, false), G::PipelineConstant,
              "PC_DGEN_SU_CONSERVATIVE_RAS_CNTL", "tu_pipeline.cc:3604-3605"),
        entry(GRAS_SU_CONSERVATIVE_RAS_CNTL(A8XX, .conservativerasen = false, .shiftamount = NO_SHIFT),
              G::PipelineConstant, "GRAS_SU_CONSERVATIVE_RAS_CNTL", "tu_pipeline.cc:3622-3624"),
        entry(A6XX_RB_VRS_CONFIG(), G::PipelineConstant, "RB_VRS_CONFIG", "tu_pipeline.cc:3875 (shading rate off)"),
        entry(SP_VRS_CONFIG(A8XX), G::PipelineConstant, "SP_VRS_CONFIG", "tu_pipeline.cc:3876"),
        entry(GRAS_VRS_CONFIG(A8XX), G::PipelineConstant, "GRAS_VRS_CONFIG", "tu_pipeline.cc:3877"),
        entry(GRAS_SC_MSAA_SAMPLE_POS_CNTL(A8XX, .location_enable = false), G::PipelineConstant,
              "GRAS_SC_MSAA_SAMPLE_POS_CNTL", "tu_pipeline.cc:3030-3032 (tu6_emit_sample_locations, off)"),
        entry(A6XX_RB_MSAA_SAMPLE_POS_CNTL(.location_enable = false), G::PipelineConstant,
              "RB_MSAA_SAMPLE_POS_CNTL", "tu_pipeline.cc:3033-3035"),
    };
    std::ranges::sort(r, {}, &StreamStateRegister::reg);
    return r;
}

} // namespace

std::span<const StreamStateRegister> stream_state()
{
    // Never destroyed: worker threads still build stream starts and compute preambles while exit()
    // runs static destructors (lazy-engine exit-safety: a destroyed table made late preambles differ).
    [[clang::no_destroy]] static const std::vector<StreamStateRegister> table = build();
    return table;
}

std::span<const uint32_t> stream_registers()
{
    [[clang::no_destroy]] static const std::vector<uint32_t> packets = [] {
        a830::detail::HeapWords words;
        const auto table = stream_state();
        std::vector<uint32_t> run;
        for (size_t i = 0; i < table.size();) {
            size_t end = i + 1;
            while (end < table.size() && table[end].reg == table[end - 1].reg + 1)
                ++end;
            run.clear();
            for (size_t j = i; j < end; ++j)
                run.push_back(table[j].value);
            detail::append_registers(words, table[i].reg, run);
            i = end;
        }
        return words.take();
    }();
    return packets;
}

void emit_stream_state(a830::detail::WordStream& words, std::span<const uint32_t> restore)
{
    detail::append_packet(words, CP_THREAD_CONTROL, {CP_SET_THREAD_BOTH});
    words.append(stream_registers());
    words.append(restore);
}

} // namespace piano::a830::render
