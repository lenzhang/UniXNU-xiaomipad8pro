/* SPDX-License-Identifier: MIT */
#include "DirectGraphicsPipeline.hpp"
#include "../PacketWriter.hpp"
#include "DirectGraphicsCompiler.h"
#include "AdrenoPM4.h"
#include "../piano_a830_direct.hpp"
#include "../render/DirectBrspAblation.h"
#include "../render/DirectRuntimeTrace.hpp"

#include <algorithm>
#include <bit>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>

#include "util/macros.h"
#include "fd6_hw.h"
#include "freedreno_dev_info.h"
#include "ir3/ir3_shader.h"

struct fd_reg_pair {
    uint32_t reg;
    uint64_t value;
    bool is_address;
};

#define TU_CS_H
#include "a6xx-pack.xml.h"
#undef TU_CS_H

namespace piano::a830::gfx {
namespace {

constexpr uint64_t address_limit = uint64_t{1} << 48;
constexpr uint32_t unused = 0xfc;
constexpr unsigned heap_stride = sizeof(tex::TextureDescriptor);

struct Stage {
    // Only textured pipelines need to retain the linked SPIR-V pair.
    std::vector<uint32_t> words;
    std::vector<gfx_air_spec> specs;
    std::string entry;
    uint32_t force_sample_shading = 0;
    gfx_air_stage compiler_input() const
    {
        return {.words = words.data(), .word_count = words.size(), .entry = entry.c_str(),
                .resources = resources.data(), .resource_count = resources.size(),
                .spec = specs.data(), .spec_count = specs.size(), .writes = writes,
                .force_sample_shading = force_sample_shading, .amplification = amplification,
                .no_memory_writes = no_memory_writes, .second_output = second_output};
    }

    std::vector<gfx_air_resource> resources;
    std::vector<gfx_air_word> push, arguments;
    std::vector<uint8_t> blob;
    std::array<uint32_t, 16> attributes{};
    uint32_t bindings = 0, writes = 0, descriptors = 0;
    // Above 1: an amplified pipeline; each amplification is a draw of its own.
    uint32_t amplification = 1;
    uint32_t no_memory_writes = 0;
    uint32_t second_output = 0;
};

std::vector<render::TraceConstant> trace_constants(std::span<const FunctionConstant> input)
{
    using render::TraceScalar;
    std::vector<render::TraceConstant> result;
    result.reserve(input.size());
    for (const auto& source : input) {
        render::TraceConstant constant{.index = source.index,
            .width = uint8_t(source.bytes.size()), .value = 0, .name = std::string(source.name)};
        const uint32_t type = source.metal_data_type;
        auto lanes = [&](uint32_t first, TraceScalar scalar, uint8_t width) {
            constant.type = scalar;
            constant.width = width;
            constant.components = uint8_t(type - first + 1);
        };
        if (type >= 3 && type <= 6) lanes(3, TraceScalar::floating, 4);
        else if (type >= 16 && type <= 19) lanes(16, TraceScalar::floating, 2);
        else if (type >= 29 && type <= 32) lanes(29, TraceScalar::signed_int, 4);
        else if (type >= 33 && type <= 36) lanes(33, TraceScalar::unsigned_int, 4);
        else if (type >= 37 && type <= 40) lanes(37, TraceScalar::signed_int, 2);
        else if (type >= 41 && type <= 44) lanes(41, TraceScalar::unsigned_int, 2);
        else if (type >= 45 && type <= 48) lanes(45, TraceScalar::signed_int, 1);
        else if (type >= 49 && type <= 52) lanes(49, TraceScalar::unsigned_int, 1);
        else if (type >= 53 && type <= 56) lanes(53, TraceScalar::boolean, 1);
        else if (type >= 81 && type <= 84) lanes(81, TraceScalar::signed_int, 8);
        else if (type >= 85 && type <= 88) lanes(85, TraceScalar::unsigned_int, 8);
        else if (type >= 121 && type <= 124) lanes(121, TraceScalar::floating, 2);
        if (source.bytes.size() == size_t(constant.width) * constant.components && constant.width <= 8)
            constant.bytes.assign(source.bytes.begin(), source.bytes.end());
        else
            constant.components = 1;
        std::memcpy(&constant.value, source.bytes.data(), std::min<size_t>(source.bytes.size(), sizeof(constant.value)));
        result.push_back(std::move(constant));
    }
    return result;
}

Interpolation varying_interpolation(const ir3_shader_variant& shader, uint8_t slot, bool fragment, bool flat)
{
    Interpolation fallback = flat ? Interpolation::flat : Interpolation::perspective;
    const nir_shader* nir = shader.shader ? shader.shader->nir : nullptr;
    if (!nir)
        return fallback;
    const nir_variable* found = nullptr;
    if (fragment) {
        nir_foreach_shader_in_variable(var, nir)
            if (var->data.location == slot) { found = var; break; }
    } else {
        nir_foreach_shader_out_variable(var, nir)
            if (var->data.location == slot) { found = var; break; }
    }
    if (!found)
        return fallback;
    if (found->data.interpolation == INTERP_MODE_FLAT)
        return Interpolation::flat;
    if (found->data.interpolation == INTERP_MODE_NOPERSPECTIVE)
        return Interpolation::no_perspective;
    return Interpolation::perspective;
}

struct NativeDeleter {
    void operator()(gfx_native* native) const { gfx_free_native(native); }
};

struct Writer : detail::PacketWriter {
    explicit Writer(detail::PacketWriter out) : detail::PacketWriter(out) {}

    void reg(fd_reg_pair pair)
    {
        const std::array data{uint32_t(pair.value), uint32_t(pair.value >> 32)};
        registers(pair.reg, std::span(data).first(pair.is_address ? 2 : 1));
    }
};

void require_range(GpuRange range, uint64_t used, unsigned alignment, const char* name)
{
    if (!used)
        return;
    if (!range.iova || range.iova % alignment || range.iova >= address_limit ||
        range.bytes < used || range.bytes > address_limit - range.iova)
        throw std::invalid_argument(std::string("invalid resident graphics ") + name);
}

bool overlaps(GpuRange a, GpuRange b)
{
    return a.bytes && b.bytes && a.iova < b.iova + b.bytes && b.iova < a.iova + a.bytes;
}

uint32_t private_per_item(const ir3_shader_variant& shader)
{
    return shader.pvtmem_size ? std::bit_ceil(align(shader.pvtmem_size, 512)) : 0;
}

uint64_t private_per_sp(const ir3_shader_variant& shader, const struct fd_dev_info& info)
{
    return align64(uint64_t(private_per_item(shader)) * info.fibers_per_sp, 4096);
}

uint64_t private_total(const ir3_shader_variant& shader, const struct fd_dev_info& info)
{
    return private_per_sp(shader, info) * info.num_sp_cores;
}

void validate_variant(const ir3_shader_variant& shader, const struct fd_dev_info& info,
                      unsigned input_count = 0)
{
    if (!shader.bin || !shader.info.size || shader.info.size % 128 ||
        !shader.instrlen || uint64_t(shader.instrlen) * 128 > shader.info.size ||
        shader.info.max_reg >= 63 || shader.info.max_half_reg >= 63 ||
        ir3_shader_branchstack_hw(&shader) >= 128 || shader.constlen >= 1024 ||
        shader.constlen % 4 ||
        private_per_item(shader) >= 128 * 1024 || private_per_sp(shader, info) >= (1u << 30))
        throw std::runtime_error("ir3 produced unrepresentable graphics program state");

    const auto& cs = *ir3_const_state(&shader);
    // ir3 counts non-bindless textures in num_samp and marks subpass loads
    // as framebuffer fetches. Direct supplies that state for reflected inputs.
    if (cs.num_driver_params || cs.driver_params_ubo.size ||
        shader.bindless_ubo || shader.bindless_ibo || ir3_shader_num_uavs(&shader) ||
        unsigned(shader.num_samp) > input_count || shader.stream_output.num_outputs ||
        shader.multi_pos_output || shader.color0_mrt ||
        (shader.type == MESA_SHADER_FRAGMENT && shader.fs.uses_fbfetch_output && !input_count) ||
        (shader.type == MESA_SHADER_VERTEX && shader.attr_in > 16))
        throw std::runtime_error("ir3 requires state outside the direct VS/FS interface");
    if (cs.consts_ubo.idx >= 0 &&
        (!shader.constant_data_size || shader.info.constant_data_offset % 16 ||
         uint64_t(shader.info.constant_data_offset) + align(shader.constant_data_size, 16) >
             shader.info.size || align(shader.constant_data_size, 16) / 16 >= 16384))
        throw std::runtime_error("ir3 constant data is outside the shader upload");
}

void add_link(ir3_shader_linkage& link, uint8_t slot, uint32_t reg, uint8_t mask)
{
    if (link.cnt >= 31 || unsigned(link.max_loc) + std::bit_width(unsigned(mask)) > 128)
        throw std::runtime_error("VS outputs exceed the Gen8 VPC map");
    ir3_link_add(&link, slot, reg, mask, link.max_loc);
}

struct LinkedPass {
    Linkage layout;
    std::array<uint32_t, 4> transfer{};
    uint8_t clip0 = 0xff, clip1 = 0xff, primid = 0xff, viewid = 0xff;
    uint8_t layer = 0xff, viewport = 0xff, shading_rate = 0xff;
};

LinkedPass link_pass(const ir3_shader_variant& vs, const ir3_shader_variant* fs)
{
    LinkedPass result;
    auto& out = result.layout;
    ir3_shader_linkage link{};
    link.clip0_loc = link.clip1_loc = link.primid_loc = link.viewid_loc = 0xff;

    if (fs) {
        if (fs->total_in > 128)
            throw std::runtime_error("fragment inputs exceed the Gen8 VPC map");
        unsigned entries = 0;
        for (int i = ir3_next_varying(fs, -1); i < fs->inputs_count; i = ir3_next_varying(fs, i)) {
            const auto& input = fs->inputs[i];
            if (input.inloc >= fs->total_in)
                continue;
            const unsigned components = std::bit_width(unsigned(input.compmask));
            if (!components || input.inloc + components > 128)
                throw std::runtime_error("fragment varying has an invalid VPC range");
            const int output = ir3_find_output(&vs, gl_varying_slot(input.slot));
            out.inputs.push_back({input.slot, input.regid, input.compmask, input.inloc,
                                  varying_interpolation(*fs, input.slot, true, input.flat)});
            if (output < 0 && input.slot >= VARYING_SLOT_VAR0)
                throw std::runtime_error("fragment varying has no vertex producer");
            entries += output >= 0;
            if (entries >= 31)
                throw std::runtime_error("fragment varyings leave no VPC position slot");

            unsigned packed = input.inloc;
            for (unsigned c = 0; c < components; ++c) {
                const unsigned loc = input.inloc + c;
                result.transfer[loc / 32] |= 1u << (loc % 32);
                if (!(input.compmask & (1u << c)))
                    continue;
                unsigned interp = input.flat ? INTERP_FLAT : INTERP_SMOOTH;
                unsigned repl = PS_REPL_NONE;
                if (input.slot == VARYING_SLOT_PNTC) {
                    interp = c == 2 ? INTERP_ZERO : c == 3 ? INTERP_ONE : INTERP_SMOOTH;
                    repl = c == 0 ? PS_REPL_S : c == 1 ? PS_REPL_T : PS_REPL_NONE;
                } else if (input.slot == VARYING_SLOT_LAYER || input.slot == VARYING_SLOT_VIEWPORT) {
                    interp = output < 0 ? INTERP_ZERO : INTERP_FLAT;
                }
                out.interpolation[packed / 16] |= interp << ((packed % 16) * 2);
                out.replacement[packed / 16] |= repl << ((packed % 16) * 2);
                ++packed;
            }
        }

        ir3_link_shaders(&link, &vs, fs, true);
        out.fragment_components = fs->total_in;
    }

    auto append = [&](gl_varying_slot slot, uint8_t& location, unsigned mask) {
        const uint32_t reg = ir3_find_output_regid(&vs, slot);
        if (reg != unused && mask) {
            location = link.max_loc;
            add_link(link, slot, reg, mask);
        }
    };

    append(VARYING_SLOT_LAYER, result.layer, 1);
    append(VARYING_SLOT_VIEWPORT, result.viewport, 1);
    append(VARYING_SLOT_PRIMITIVE_SHADING_RATE, result.shading_rate, 1);
    append(VARYING_SLOT_POS, out.position, 15);
    append(VARYING_SLOT_PSIZ, out.point_size, 1);
    if (out.position == 0xff)
        throw std::runtime_error("vertex program has no position export");
    const uint8_t clip = vs.clip_mask | vs.cull_mask;
    if (link.clip0_loc == 0xff)
        append(VARYING_SLOT_CLIP_DIST0, link.clip0_loc, clip & 15);
    if (link.clip1_loc == 0xff)
        append(VARYING_SLOT_CLIP_DIST1, link.clip1_loc, clip >> 4);

    result.clip0 = link.clip0_loc;
    result.clip1 = link.clip1_loc;
    result.primid = link.primid_loc;
    result.viewid = link.viewid_loc;
    out.stride = link.max_loc;
    for (unsigned i = 0; i < link.cnt; ++i) {
        const auto& v = link.var[i];
        out.outputs.push_back({v.slot, v.regid, v.compmask, v.loc,
                               varying_interpolation(vs, v.slot, false, false)});
    }
    return result;
}

void vertex_fetch(Writer& w, const ir3_shader_variant& vs)
{
    const uint32_t vertex = ir3_find_sysval_regid(&vs, SYSTEM_VALUE_VERTEX_ID);
    const uint32_t instance = ir3_find_sysval_regid(&vs, SYSTEM_VALUE_INSTANCE_ID);
    const uint32_t view = ir3_find_sysval_regid(&vs, SYSTEM_VALUE_VIEW_INDEX);
    const uint32_t primitive = ir3_find_sysval_regid(&vs, SYSTEM_VALUE_PRIMITIVE_ID);
    w.reg(A6XX_VFD_MODE_CNTL(.vertex = true, .instance = true));
    w.reg(A6XX_VFD_CNTL_0(.fetch_cnt = vs.attr_in, .decode_cnt = vs.attr_in));
    w.reg(PC_VS_INPUT_CNTL(A8XX, .instr_cnt = vs.attr_in,
                           .sideband_cnt = unsigned(vertex != unused) + unsigned(instance != unused) +
                                           unsigned(view != unused)));
    w.reg(A6XX_VFD_CNTL_1(.regid4vtx = vertex, .regid4inst = instance,
                          .regid4primid = primitive, .regid4viewid = view));

    std::array<uint32_t, 16> dest;
    dest.fill(A6XX_VFD_DEST_CNTL_INSTR(0, .regid = unused).value);
    for (unsigned i = 0; i < vs.inputs_count; ++i) {
        const auto& input = vs.inputs[i];
        if (!input.sysval && input.compmask && input.regid != unused) {
            const unsigned index = input.slot - VERT_ATTRIB_GENERIC0;
            if (index >= vs.attr_in)
                throw std::runtime_error("ir3 vertex input is outside the VFD map");
            dest[index] = A6XX_VFD_DEST_CNTL_INSTR(0, .writemask = input.compmask,
                                                     .regid = input.regid).value;
        }
    }
    if (vs.attr_in)
        w.registers(REG_A6XX_VFD_DEST_CNTL_INSTR(0), std::span(dest).first(vs.attr_in));
}

// Gen8 VPC linkage from Mesa tu6_emit_vpc. The complete maps clear stale
// interpolation and export state when switching from rendering to binning.
void vertex_link(Writer& w, const ir3_shader_variant& vs, const LinkedPass& linked)
{
    const auto& link = linked.layout;
    std::array<uint32_t, 16> outputs{};
    std::array<uint32_t, 8> destinations{};
    for (unsigned i = 0; i < link.outputs.size(); ++i) {
        const auto& v = link.outputs[i];
        const uint32_t output = A6XX_SP_VS_OUTPUT_REG_A_REGID(v.regid) |
                                A6XX_SP_VS_OUTPUT_REG_A_COMPMASK(v.components);
        outputs[i / 2] |= output << ((i % 2) * 16);
        destinations[i / 4] |= A6XX_SP_VS_VPC_DEST_REG_OUTLOC0(v.location) << ((i % 4) * 8);
    }
    w.registers(REG_A6XX_SP_VS_OUTPUT_REG(0), outputs);
    w.registers(REG_A6XX_SP_VS_VPC_DEST_REG(0), destinations);
    w.registers(VPC_VARYING_INTERP_MODE_MODE(A8XX, 0).reg, link.interpolation);
    w.registers(VPC_VARYING_REPLACE_MODE_MODE(A8XX, 0).reg, link.replacement);
    auto disable = linked.transfer;
    for (uint32_t& word : disable)
        word = ~word;
    w.registers(VPC_VARYING_LM_TRANSFER_CNTL_DISABLE(A8XX, 0).reg, disable);

    const uint32_t clip = vs.clip_mask | vs.cull_mask;
    w.reg(A6XX_SP_VS_OUTPUT_CNTL(.out = uint32_t(link.outputs.size())));
    w.reg(VPC_VS_CNTL(A8XX, .stride_in_vpc = link.stride, .positionloc = link.position,
                     .psizeloc = link.point_size));
    w.reg(PC_VS_CNTL(A8XX, .stride_in_vpc = link.stride, .psize = link.point_size != 0xff,
                    .layer = linked.layer != 0xff, .view = linked.viewport != 0xff,
                    .clip_mask = clip, .shadingrate = linked.shading_rate != 0xff));
    w.reg(VPC_VS_CLIP_CULL_CNTL(A8XX, .clip_mask = clip, .clip_dist_03_loc = linked.clip0,
                                .clip_dist_47_loc = linked.clip1));
    w.reg(GRAS_CL_VS_CLIP_CULL_DISTANCE(A8XX, .clip_mask = vs.clip_mask, .cull_mask = vs.cull_mask));
    w.reg(VPC_VS_SIV_CNTL(A8XX, .layerloc = linked.layer, .viewloc = linked.viewport,
                          .shadingrateloc = linked.shading_rate));
    w.reg(GRAS_SU_VS_SIV_CNTL(A8XX, .writes_layer = linked.layer != 0xff,
                              .writes_view = linked.viewport != 0xff));
    w.reg(VPC_PS_CNTL(A8XX, .numnonposvar = link.fragment_components,
                     .primidloc = linked.primid, .varying = link.fragment_components != 0,
                     .viewidloc = linked.viewid));
}

uint32_t stage_config(const ir3_shader_variant& shader)
{
    return A6XX_SP_VS_CONFIG_ENABLED |
           (shader.bindless_tex ? A6XX_SP_VS_CONFIG_BINDLESS_TEX : 0) |
           (shader.bindless_samp ? A6XX_SP_VS_CONFIG_BINDLESS_SAMP : 0) |
           A6XX_SP_VS_CONFIG_NTEX(shader.num_samp) | A6XX_SP_VS_CONFIG_NSAMP(shader.num_samp);
}

a6xx_threadsize wave(const ir3_shader_variant& shader)
{
    return shader.info.double_threadsize ? THREAD128 : THREAD64;
}

void shader_state(Writer& w, const ir3_shader_variant& shader,
                  const struct fd_dev_info& info, const ResidentStage& resident)
{
    const bool vs = shader.type == MESA_SHADER_VERTEX;
    const unsigned full = shader.info.max_reg + 1, half = shader.info.max_half_reg + 1;
    const unsigned branch = ir3_shader_branchstack_hw(&shader);
    const auto scratch = shader.pvtmem_size ? resident.private_memory.iova : 0;
    const unsigned per_item = private_per_item(shader), per_sp = private_per_sp(shader, info);

    // Gen8 fetches instructions from these uploaded objects on demand.
    // BASE, INSTR_SIZE and PROGRAM_COUNTER_OFFSET are Mesa's XML names.
    if (vs) {
        w.reg(A6XX_SP_VS_CONFIG(.dword = stage_config(shader)));
        w.reg(SP_VS_CONST_CONFIG(A8XX, .constlen = shader.constlen, .enabled = true));
        w.reg(A6XX_SP_VS_CNTL_0(.halfregfootprint = half, .fullregfootprint = full, .branchstack = branch,
                               .mergedregs = shader.mergedregs, .earlypreamble = shader.early_preamble));
        w.reg(pack_A6XX_SP_VS_BASE({.qword = resident.binary.iova}));
        w.reg(A6XX_SP_VS_INSTR_SIZE(shader.instrlen));
        w.reg(A6XX_SP_VS_PROGRAM_COUNTER_OFFSET(0));
        w.reg(A6XX_SP_VS_PVT_MEM_PARAM(.memsizeperitem = per_item));
        w.reg(pack_A6XX_SP_VS_PVT_MEM_BASE({.qword = scratch}));
        w.reg(A6XX_SP_VS_PVT_MEM_SIZE(.totalpvtmemsize = per_sp,
                                     .perwavememlayout = shader.pvtmem_per_wave));
        w.reg(A6XX_SP_VS_PVT_MEM_STACK_OFFSET(.offset = per_sp));
        w.reg(SP_VS_VGS_CNTL(A7XX, 0));
    } else {
        w.reg(A6XX_SP_PS_CONFIG(.dword = stage_config(shader)));
        w.reg(SP_PS_CONST_CONFIG(A8XX, .constlen = shader.constlen, .enabled = true));
        w.reg(A6XX_SP_PS_CNTL_0(.halfregfootprint = half, .fullregfootprint = full, .branchstack = branch,
                               .threadsize = wave(shader), .varying = shader.total_in != 0,
                               .lodpixmask = shader.need_full_quad, .inoutregoverlap = true,
                               .pixlodenable = shader.need_pixlod, .earlypreamble = shader.early_preamble,
                               .mergedregs = shader.mergedregs));
        w.reg(RB_PS_CNTL(A8XX, .pixlodenable = shader.need_pixlod, .lodpixmask = shader.need_full_quad));
        w.reg(pack_A6XX_SP_PS_BASE({.qword = resident.binary.iova}));
        w.reg(A6XX_SP_PS_INSTR_SIZE(shader.instrlen));
        w.reg(A6XX_SP_PS_PROGRAM_COUNTER_OFFSET(0));
        w.reg(A6XX_SP_PS_PVT_MEM_PARAM(.memsizeperitem = per_item));
        w.reg(pack_A6XX_SP_PS_PVT_MEM_BASE({.qword = scratch}));
        w.reg(A6XX_SP_PS_PVT_MEM_SIZE(.totalpvtmemsize = per_sp,
                                     .perwavememlayout = shader.pvtmem_per_wave));
        w.reg(A6XX_SP_PS_PVT_MEM_STACK_OFFSET(.offset = per_sp));
        w.reg(SP_PS_VGS_CNTL(A8XX, 0));
    }
}

void load_ubo(Writer& w, bool vertex, unsigned slot, uint64_t address, unsigned vec4s)
{
    w.packet(vertex ? CP_LOAD_STATE6_GEOM : CP_LOAD_STATE6_FRAG, {
        CP_LOAD_STATE6_0_DST_OFF(slot) | CP_LOAD_STATE6_0_STATE_TYPE(ST6_UBO) |
        CP_LOAD_STATE6_0_STATE_SRC(SS6_DIRECT) |
        CP_LOAD_STATE6_0_STATE_BLOCK(vertex ? SB6_VS_SHADER : SB6_FS_SHADER) |
        CP_LOAD_STATE6_0_NUM_UNIT(1),
        0, 0, uint32_t(address), uint32_t(address >> 32) | A6XX_UBO_1_SIZE(vec4s),
    });
}

void stage_data(Writer& w, bool vertex, const ir3_shader_variant& shader,
                const ResidentStage& resident, unsigned words, int slot)
{
    if (words)
        load_ubo(w, vertex, slot, resident.data.iova, align(words, 4) / 4);
    const auto& cs = *ir3_const_state(&shader);
    if (cs.consts_ubo.idx >= 0) {
        load_ubo(w, vertex, cs.consts_ubo.idx, resident.binary.iova + shader.info.constant_data_offset,
                 align(shader.constant_data_size, 16) / 16);
    }
}

void fragment_inputs(Writer& w, const ir3_shader_variant& fs, const struct fd_dev_info& info)
{
    const uint32_t face = ir3_find_sysval_regid(&fs, SYSTEM_VALUE_FRONT_FACE);
    const uint32_t coord = ir3_find_sysval_regid(&fs, SYSTEM_VALUE_FRAG_COORD);
    const uint32_t coord_zw = coord == unused ? unused : coord + 2;
    const uint32_t sample = ir3_find_sysval_regid(&fs, SYSTEM_VALUE_SAMPLE_ID);
    const uint32_t coverage = ir3_find_sysval_regid(&fs, SYSTEM_VALUE_SAMPLE_MASK_IN);
    const uint32_t rate = ir3_find_sysval_regid(&fs, SYSTEM_VALUE_FRAG_SHADING_RATE);
    std::array<uint32_t, IJ_COUNT> ij;
    for (unsigned i = 0; i < ij.size(); ++i)
        ij[i] = ir3_find_sysval_regid(&fs, gl_system_value(SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + i));

    w.reg(A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL(.count = fs.num_sampler_prefetch,
              .ij_write_disable = ij[IJ_PERSP_PIXEL] == unused, .endofquad = fs.prefetch_end_of_quad,
              .constslotid = 0x1ff, .constslotid4coord = 0x1ff));
    for (unsigned i = 0; i < fs.num_sampler_prefetch; ++i) {
        const auto& p = fs.sampler_prefetch[i];
        if (p.tex_opc != OPC_SAM)
            throw std::runtime_error("unsupported ir3 texture prefetch opcode");
        w.reg(SP_PS_INITIAL_TEX_LOAD_CMD(A8XX, i, .src = p.src, .samp_id = p.samp_id,
              .tex_id = p.tex_id, .dst = p.dst, .wrmask = p.wrmask, .half = bool(p.half_precision),
              .bindless = p.bindless, .cmd = TEX_PREFETCH_SAM));
        w.reg(A6XX_SP_PS_INITIAL_TEX_INDEX_CMD(i, .samp_id = p.samp_bindless_id,
                                              .tex_id = p.tex_bindless_id));
    }

    w.reg(SP_LB_PARAM_LIMIT(A8XX, .primallocthreshold = info.props.prim_alloc_threshold));
    w.reg(RB_LB_PARAM_LIMIT(A8XX, info.props.prim_alloc_threshold));
    w.reg(SP_REG_PROG_ID_0(A8XX, .faceregid = face, .sampleid = sample, .samplemask = coverage,
                          .centerrhw = ij[IJ_PERSP_CENTER_RHW]));
    w.reg(SP_REG_PROG_ID_1(A8XX, .ij_persp_pixel = ij[IJ_PERSP_PIXEL],
                          .ij_linear_pixel = ij[IJ_LINEAR_PIXEL],
                          .ij_persp_centroid = ij[IJ_PERSP_CENTROID],
                          .ij_linear_centroid = ij[IJ_LINEAR_CENTROID]));
    w.reg(SP_REG_PROG_ID_2(A8XX, .ij_persp_sample = ij[IJ_PERSP_SAMPLE],
                          .ij_linear_sample = ij[IJ_LINEAR_SAMPLE],
                          .xycoordregid = coord, .zwcoordregid = coord_zw));
    w.reg(SP_REG_PROG_ID_3(A8XX, .linelengthregid = unused, .foveationqualityregid = rate));

    unsigned occupied = 2 * unsigned(coord != unused) + 2 * unsigned(coord_zw != unused);
    for (const uint32_t reg : {face, sample, coverage, rate})
        occupied += reg != unused;
    for (unsigned i = 0; i < ij.size(); ++i)
        if (ij[i] != unused)
            occupied += i == IJ_PERSP_CENTER_RHW ? 1 : 2;
    w.reg(SP_PS_CNTL_1(A8XX, .sysval_regs_count = occupied,
                       .defer_wave_alloc_dis = true, .evict_buf_mode = 1));
    w.reg(SP_PS_WAVE_CNTL(A8XX, .threadsize = wave(fs), .varyings = fs.total_in != 0));

    const bool center_rhw = ij[IJ_PERSP_CENTER_RHW] != unused;
    const bool linear_center = ij[IJ_LINEAR_PIXEL] != unused ||
        (!info.props.has_implicit_fragface_fragcoord_ij_linear && (fs.frag_face || fs.fragcoord_compmask)) ||
        (center_rhw && !fs.sample_shading);
    const bool linear_sample = ij[IJ_LINEAR_SAMPLE] != unused || (center_rhw && fs.sample_shading);
    w.reg(GRAS_CL_INTERP_CNTL(A8XX, .ij_persp_pixel = ij[IJ_PERSP_PIXEL] != unused,
          .ij_persp_centroid = ij[IJ_PERSP_CENTROID] != unused,
          .ij_persp_sample = ij[IJ_PERSP_SAMPLE] != unused,
          .ij_linear_pixel = linear_center, .ij_linear_centroid = ij[IJ_LINEAR_CENTROID] != unused,
          .ij_linear_sample = linear_sample, .coord_mask = fs.fragcoord_compmask,
          .faceness = fs.frag_face, .centerrhw = center_rhw));
    w.reg(A6XX_RB_INTERP_CNTL(.ij_persp_pixel = ij[IJ_PERSP_PIXEL] != unused,
          .ij_persp_centroid = ij[IJ_PERSP_CENTROID] != unused,
          .ij_persp_sample = ij[IJ_PERSP_SAMPLE] != unused,
          .ij_linear_pixel = linear_center, .ij_linear_centroid = ij[IJ_LINEAR_CENTROID] != unused,
          .ij_linear_sample = linear_sample, .coord_mask = fs.fragcoord_compmask,
          .interp_en = fs.total_in != 0));
    const auto coord_mode = fs.sample_shading ? FRAGCOORD_SAMPLE : FRAGCOORD_CENTER;
    w.reg(A6XX_RB_PS_INPUT_CNTL(.samplemask = coverage != unused,
          .postdepthcoverage = fs.post_depth_coverage, .faceness = fs.frag_face,
          .sampleid = sample != unused, .fragcoordsamplemode = coord_mode,
          .centerrhw = center_rhw, .foveation = rate != unused));
    w.reg(GRAS_LRZ_PS_INPUT_CNTL(A8XX, .sampleid = sample != unused, .fragcoordsamplemode = coord_mode));
    w.reg(A6XX_RB_PS_SAMPLEFREQ_CNTL(fs.sample_shading));
    w.reg(A6XX_GRAS_LRZ_PS_SAMPLEFREQ_CNTL(fs.sample_shading));
    w.reg(PC_PS_CNTL(A8XX, .primitiveiden = fs.reads_primid));
    w.reg(A6XX_VFD_CNTL_6(.primid4psen = fs.reads_primid));
    w.reg(GRAS_MODE_CNTL(A8XX, 2));
}

uint32_t fragment_outputs(Writer* w, const ir3_shader_variant& fs)
{
    uint32_t enabled = 0, aliased = 0;
    std::array<uint32_t, 8> regs{};
    for (unsigned i = 0; i < regs.size(); ++i) {
        const int index = ir3_find_output(&fs, gl_varying_slot(FRAG_RESULT_DATA0 + i));
        const uint32_t reg = index < 0 ? unused : ir3_get_output_regid(&fs.outputs[index]);
        const unsigned alias = index < 0 ? 0 : fs.outputs[index].aliased_components;
        if (reg != unused || alias)
            enabled |= 0xfu << (i * 4);
        aliased |= alias << (i * 4);
        regs[i] = A6XX_SP_PS_OUTPUT_REG(i, .regid = reg, .half_precision = bool(reg & HALF_REG_ID)).value;
    }
    if (!w)
        return enabled;
    // As Turnip's tu6_emit_fs_outputs: output 1 is the second colour of attachment 0.
    w->reg(A6XX_SP_PS_OUTPUT_CNTL(.dual_color_in_enable = fs.dual_src_blend,
            .depth_regid = ir3_find_output_regid(&fs, FRAG_RESULT_DEPTH),
            .sampmask_regid = ir3_find_output_regid(&fs, FRAG_RESULT_SAMPLE_MASK),
            .stencilref_regid = ir3_find_output_regid(&fs, FRAG_RESULT_STENCIL)));
    w->registers(REG_A6XX_SP_PS_OUTPUT_REG(0), regs);
    w->reg(A6XX_SP_PS_OUTPUT_MASK(.dword = enabled));
    w->reg(SP_PS_OUTPUT_CONST_CNTL(A8XX, .enabled = aliased != 0));
    w->reg(SP_PS_OUTPUT_CONST_MASK(A8XX, .dword = aliased));
    w->reg(A6XX_RB_PS_OUTPUT_CNTL(.dual_color_in_enable = fs.dual_src_blend, .frag_writes_z = fs.writes_pos,
                                  .frag_writes_sampmask = fs.writes_smask,
                                  .frag_writes_stencilref = fs.writes_stencilref));
    w->reg(A6XX_RB_PS_OUTPUT_MASK(.dword = enabled));
    return enabled;
}

tex::SamplerSpec immutable_sampler(const gfx_air_resource& resource)
{
    const uint32_t word = resource.sampler_word;
    return {.min_filter = tex::Filter(word & 1), .mag_filter = tex::Filter((word >> 1) & 1),
            .mip_filter = tex::MipFilter((word >> 2) & 3),
            .s = tex::AddressMode((word >> 4) & 3), .t = tex::AddressMode((word >> 6) & 3),
            .r = tex::AddressMode((word >> 8) & 3), .max_anisotropy = resource.anisotropy,
            .depth_compare = tex::Compare((word >> 12) & 7),
            .min_lod = resource.min_lod, .max_lod = resource.max_lod, .lod_bias = resource.lod_bias,
            .border_color = tex::BorderColor((word >> 10) & 3)};
}

} // namespace

struct DirectGraphicsPipeline::Impl {
    std::unique_ptr<gfx_native, NativeDeleter> native;
    std::shared_ptr<const std::array<Stage, 2>> stages;
    TextureClasses mask{};
    LinkedPass render, bin;
    uint32_t samples = 1;
    uint32_t input_attachments = 0;
    bool has_fragment = true;
    std::exception_ptr exception;
    const char* compile_error = nullptr;
    std::array<std::vector<piano::a830::render::TraceConstant>, 2> constants;
    std::shared_ptr<const piano::a830::render::PipelineTrace> trace;

    std::shared_ptr<const piano::a830::render::PipelineTrace> make_trace(std::string_view vertex_name,
                                                                          std::string_view fragment_name) const
    {
        auto result = std::make_shared<piano::a830::render::PipelineTrace>();
        result->vertex_name = vertex_name;
        result->fragment_name = fragment_name;
        for (size_t i = 0; i < result->stages.size(); ++i) {
            result->stages[i].constants = constants[i];
            result->stages[i].shader_buffers = (*stages)[i].bindings;
        }
        result->stages[GFX_VERTEX].outputs = render.layout.outputs;
        result->stages[GFX_FRAGMENT].inputs = render.layout.inputs;
        return result;
    }

    static int consume(void* ctx, const gfx_air_stage* vs, const gfx_air_stage* fs)
    {
        auto& self = *static_cast<Impl*>(ctx);
        try {
            self.has_fragment = fs != nullptr;
            const TextureClasses ordinary{};
            self.native.reset(gfx_compile_native(vs, fs, ordinary.data(), &self.compile_error));
            if (!self.native)
                return -1;
            auto stages = std::make_shared<std::array<Stage, 2>>();
            const std::array source{vs, fs};
            for (unsigned i = 0; i < source.size(); ++i) {
                if (!source[i])
                    continue;
                auto& stage = (*stages)[i];
                const auto& air = *source[i];
                if (air.resource_count)
                    stage.resources.assign(air.resources, air.resources + air.resource_count);
                if (air.push_count)
                    stage.push.assign(air.push, air.push + air.push_count);
                if (air.argument_count)
                    stage.arguments.assign(air.arguments, air.arguments + air.argument_count);
                if (air.blob_bytes)
                    stage.blob.assign(air.blob, air.blob + air.blob_bytes);
                std::ranges::copy(air.attributes, stage.attributes.begin());
                stage.bindings = air.bindings;
                stage.writes = air.writes;
                stage.descriptors = air.heap_slots;
                stage.amplification = air.amplification;
                stage.no_memory_writes = air.no_memory_writes;
                stage.second_output = air.second_output;
                for (const auto& r : stage.resources) {
                    if ((r.kind == GFX_TEXTURE || r.kind == GFX_COMBINED) && r.texture < GFX_TEXTURE_SLOTS)
                        self.mask[i] |= 3u << (2 * r.texture);
                    if (i == GFX_FRAGMENT && r.kind == GFX_INPUT_ATTACHMENT && r.texture < GFX_COLOR_SLOTS)
                        self.input_attachments |= 1u << r.texture;
                }
            }
            // Retain linked SPIR-V for every pipeline so both XR10 texture
            // specialization and runtime BR_SP compile-variant ablation (A/B/F)
            // can recompile native variants on demand from any existing pipeline.
            for (unsigned i = 0; i < source.size(); ++i) {
                if (!source[i])
                    continue;
                auto& stage = (*stages)[i];
                const auto& air = *source[i];
                stage.words.assign(air.words, air.words + air.word_count);
                stage.entry = air.entry;
                if (air.spec_count)
                    stage.specs.assign(air.spec, air.spec + air.spec_count);
                stage.force_sample_shading = air.force_sample_shading;
            }
            self.stages = std::move(stages);
            return 0;
        } catch (...) {
            self.exception = std::current_exception();
            return -1;
        }
    }

    void link()
    {
        const auto& render_vs = variant(Program::RenderingVertex);
        const auto& bin_vs = variant(Program::BinningVertex);
        const auto& fragment_shader = variant(Program::Fragment);
        const auto& info = *gfx_device(native.get());
        validate_variant(render_vs, info);
        validate_variant(bin_vs, info);
        validate_variant(fragment_shader, info, std::bit_width(input_attachments));
        render = link_pass(render_vs, &fragment_shader);
        bin = link_pass(bin_vs, nullptr);
    }

    const ir3_shader_variant& variant(Program p) const
    {
        switch (p) {
        case Program::RenderingVertex: return *gfx_vertex(native.get(), false);
        case Program::BinningVertex: return *gfx_vertex(native.get(), true);
        case Program::Fragment: return *gfx_fragment(native.get());
        }
        throw std::invalid_argument("unknown graphics program");
    }
};

DirectGraphicsPipeline::DirectGraphicsPipeline(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl))
{}

DirectGraphicsPipeline DirectGraphicsPipeline::compile(ShaderSource vs, ShaderSource fs,
                                                        const Options& options)
{
    if (vs.bytes.empty() || vs.entry.empty() || vs.entry.find('\0') != std::string_view::npos)
        throw std::invalid_argument("graphics vertex stage requires AIR bytes and a NUL-free entry name");
    const bool has_fs = !fs.bytes.empty() || !fs.entry.empty();
    if (has_fs && (fs.bytes.empty() || fs.entry.empty() || fs.entry.find('\0') != std::string_view::npos))
        throw std::invalid_argument("graphics fragment stage requires AIR bytes and a NUL-free entry name");
    if (options.samples != 1 && options.samples != 2 && options.samples != 4)
        throw std::invalid_argument("A830 requires a raster sample count of 1, 2 or 4");
    gfx_air_options air_options{.samples = options.samples, .depth_format = options.depth_format};
    std::ranges::copy(options.color_formats, air_options.color_formats);
    air_options.amplification_max = std::max(1u, options.amplification_max);
    air_options.amplification_count = std::clamp(options.amplification_count, 1u, air_options.amplification_max);
    auto impl = std::make_shared<Impl>();
    const std::string vertex(vs.entry), fragment(fs.entry);
    std::array<char, 2048> error{};
    if (gfx_translate_air(vs.bytes.data(), vs.bytes.size(),
                          has_fs ? fs.bytes.data() : nullptr, has_fs ? fs.bytes.size() : 0,
                          vertex.c_str(), has_fs ? fragment.c_str() : nullptr,
                          &air_options, Impl::consume, impl.get(), error.data(), error.size())) {
        if (impl->exception)
            std::rethrow_exception(impl->exception);
        throw std::runtime_error(impl->compile_error ? impl->compile_error : error.data());
    }

    impl->constants = {trace_constants(vs.constants),
                       has_fs ? trace_constants(fs.constants) : std::vector<render::TraceConstant>{}};
    impl->samples = options.samples;
    impl->link();
    impl->trace = impl->make_trace(vertex, fragment);
    render::RuntimeTrace::pipeline_created(impl->trace);
    return DirectGraphicsPipeline(std::move(impl));
}

DirectGraphicsPipeline::TextureClasses DirectGraphicsPipeline::texture_mask() const
{
    return impl_->mask;
}

DirectGraphicsPipeline DirectGraphicsPipeline::specialize_textures(TextureClasses classes) const
{
    if (impl_->mask == TextureClasses{})
        return *this;
    return specialize_variant(classes, PIANO_BRSP_ABLATE_NONE);
}

DirectGraphicsPipeline DirectGraphicsPipeline::specialize_variant(TextureClasses classes,
                                                                  uint32_t ablate_mask) const
{
    const uint32_t compile_ablate = ablate_mask & PIANO_BRSP_ABLATE_COMPILE_MASK;
    const TextureClasses effective_classes = impl_->mask != TextureClasses{} ? classes : TextureClasses{};
    if (effective_classes == TextureClasses{} && compile_ablate == PIANO_BRSP_ABLATE_NONE)
        return *this;
    auto impl = std::make_shared<Impl>();
    impl->samples = impl_->samples;
    impl->stages = impl_->stages;
    impl->input_attachments = impl_->input_attachments;
    impl->has_fragment = impl_->has_fragment;
    impl->constants = impl_->constants;
    impl->mask = impl_->mask;
    const auto vs = (*impl->stages)[GFX_VERTEX].compiler_input();
    const auto fs = (*impl->stages)[GFX_FRAGMENT].compiler_input();
    struct CompileAblateGuard {
        uint32_t previous;
        explicit CompileAblateGuard(uint32_t mask) : previous(gfx_set_compile_ablate_mask(mask)) {}
        ~CompileAblateGuard() { gfx_set_compile_ablate_mask(previous); }
    } guard(compile_ablate);
    impl->native.reset(gfx_compile_native(&vs, impl->has_fragment ? &fs : nullptr,
                                          effective_classes.data(), &impl->compile_error));
    if (!impl->native)
        throw std::runtime_error(impl->compile_error);
    impl->link();
    impl->trace = impl->make_trace(impl_->trace->vertex_name, impl_->trace->fragment_name);
    render::RuntimeTrace::pipeline_created(impl->trace);
    return DirectGraphicsPipeline(std::move(impl));
}

ProgramInfo DirectGraphicsPipeline::program(Program program) const
{
    const auto& v = impl_->variant(program);
    ProgramInfo result{
        .binary = {static_cast<const uint32_t*>(v.bin), v.info.size / 4},
        .instruction_units = v.instrlen,
        .const_vec4s = v.constlen,
        .branchstack = ir3_shader_branchstack_hw(&v),
        .full_registers = uint32_t(v.info.max_reg + 1),
        .half_registers = uint32_t(v.info.max_half_reg + 1),
        .wave_size = wave(v) == THREAD128 ? 128u : 64u,
        .private_bytes = private_total(v, *gfx_device(impl_->native.get())),
        .merged_registers = v.mergedregs,
        .bindless = v.bindless_tex || v.bindless_samp,
        .discard = v.has_kill,
        .depth_export = v.writes_pos && program == Program::Fragment,
        .per_sample = v.sample_shading,
        .second_output = program == Program::Fragment && v.dual_src_blend,
    };
    if (program == Program::Fragment) {
        const uint32_t outputs = fragment_outputs(nullptr, v);
        for (unsigned i = 0; i < 8; ++i)
            if ((outputs >> (i * 4)) & 0xf)
                result.mrt_mask |= 1u << i;
    } else {
        result.vertex_id_reg = ir3_find_sysval_regid(&v, SYSTEM_VALUE_VERTEX_ID);
        result.instance_id_reg = ir3_find_sysval_regid(&v, SYSTEM_VALUE_INSTANCE_ID);
        for (unsigned i = 0; i < v.inputs_count; ++i) {
            const auto& input = v.inputs[i];
            if (!input.sysval && input.compmask && input.regid != unused) {
                unsigned slot = input.slot - VERT_ATTRIB_GENERIC0;
                unsigned index = (*impl_->stages)[GFX_VERTEX].attributes.at(slot);
                if (index >= 16)
                    throw std::runtime_error("ir3 vertex input has no Metal attribute");
                result.attributes.push_back({uint8_t(index), uint8_t(slot), uint8_t(input.regid),
                                             uint8_t(input.compmask)});
            }
        }
    }
    return result;
}

const Linkage& DirectGraphicsPipeline::linkage(Pass pass) const
{
    return (pass == Pass::Binning ? impl_->bin : impl_->render).layout;
}

std::span<const uint8_t> DirectGraphicsPipeline::constant_blob(Program program) const
{
    return (*impl_->stages)[program == Program::Fragment ? GFX_FRAGMENT : GFX_VERTEX].blob;
}

std::span<const gfx_air_resource> DirectGraphicsPipeline::resources(Program program) const
{
    return (*impl_->stages)[program == Program::Fragment ? GFX_FRAGMENT : GFX_VERTEX].resources;
}

bool DirectGraphicsPipeline::can_bin() const { return !(*impl_->stages)[GFX_VERTEX].writes; }

bool DirectGraphicsPipeline::has_fragment() const { return impl_->has_fragment; }

bool DirectGraphicsPipeline::may_store(Program program) const
{
    const Stage& stage = (*impl_->stages)[program == Program::Fragment ? GFX_FRAGMENT : GFX_VERTEX];
    if (stage.writes)
        return true;
    if (stage.no_memory_writes)
        return false;
    const auto root = [](const std::vector<gfx_air_word>& words) {
        return std::ranges::any_of(words, [](const gfx_air_word& word) { return word.kind == GFX_ROOT_ADDRESS; });
    };
    return root(stage.push) || root(stage.arguments);
}

uint32_t DirectGraphicsPipeline::input_attachment_mask() const { return impl_->input_attachments; }

void DirectGraphicsPipeline::trace_vertex_bindings(std::span<const GpuRange> buffers) const
{
    render::RuntimeTrace::pipeline_prepared(impl_->trace, Program::RenderingVertex, buffers);
}

StageUpload DirectGraphicsPipeline::prepare(Program program, const StageBindings& bindings, bool trace_bindings) const
{
    if (trace_bindings)
        render::RuntimeTrace::pipeline_prepared(impl_->trace, program, bindings.buffers);
    const auto index = program == Program::Fragment ? GFX_FRAGMENT : GFX_VERTEX;
    const auto& native = impl_->variant(program);
    const Stage& stage = (*impl_->stages)[index];
    StageUpload upload;
    upload.buffer_mask = stage.bindings;
    upload.written_buffers = stage.writes;
    upload.writes_memory = !stage.no_memory_writes;
    upload.data.resize(align(gfx_data_words(impl_->native.get(), index), 4));
    auto record = [&](unsigned slot, GpuRange buffer) {
        if (slot * 4 + 4 > upload.data.size() || !buffer.bytes)
            return;
        if (buffer.bytes > UINT32_MAX)
            throw std::invalid_argument("graphics buffer exceeds the direct byte range");
        require_range(buffer, buffer.bytes, 1, "buffer");
        upload.data[slot * 4] = uint32_t(buffer.iova);
        upload.data[slot * 4 + 1] = uint32_t(buffer.iova >> 32);
        upload.data[slot * 4 + 2] = uint32_t(buffer.bytes);
    };
    for (unsigned slot = 0; slot < bindings.buffers.size(); ++slot)
        if (stage.bindings & (1u << slot))
            record(slot, bindings.buffers[slot]);
    if (!stage.blob.empty()) {
        require_range(bindings.constant_blob, stage.blob.size(), 4, "constant blob");
        record(GFX_BLOB_SLOT, {bindings.constant_blob.iova, stage.blob.size()});
    }
    if (upload.data.size() > GFX_DRAW_START) {
        upload.data[GFX_DRAW_START] = bindings.base_vertex;
        upload.data[GFX_DRAW_START + 1] = bindings.base_instance;
    }
    // An amplified pipeline reads its amplification from the same draw block.
    if (upload.data.size() > GFX_AMP_LAYER) {
        upload.data[GFX_AMP_INDEX] = bindings.amplification_index;
        // The offset in the low half, the pass's last slice index in the high half.
        const uint32_t offset = std::min(bindings.amplification_layer, 0xffffu);
        upload.data[GFX_AMP_LAYER] = offset | ((std::min(bindings.layer_count, 0x10000u) - 1) << 16);
    }

    auto pack_words = [&](const std::vector<gfx_air_word>& words, unsigned start) {
        for (const auto& field : words) {
            const unsigned dword = start + field.offset / 4;
            if (dword >= upload.data.size())
                continue;
            if (field.kind == GFX_ROOT_ADDRESS || field.kind == GFX_STATUS_ADDRESS || field.kind == GFX_GUEST_BASE) {
                if (dword + 1 >= upload.data.size())
                    throw std::invalid_argument("truncated graphics address field");
                if (field.kind == GFX_GUEST_BASE) {
                    const auto address = bindings.buffers.at(field.slot).iova;
                    std::memcpy(upload.data.data() + dword, &address, sizeof(address));
                } else {
                    (field.kind == GFX_ROOT_ADDRESS ? upload.root_dword : upload.status_dword) = dword;
                }
                continue;
            }
            if (field.kind == GFX_BASE_VERTEX_INSTANCE) {
                upload.data[dword] = bindings.base_vertex;
                if (dword + 1 < upload.data.size())
                    upload.data[dword + 1] = bindings.base_instance;
                continue;
            }
            uint32_t value = 0;
            if (field.kind == GFX_SAMPLER_WORD)
                value = bindings.samplers.at(field.slot).runtime_word;
            else if (field.kind == GFX_LAYER_COUNT)
                value = bindings.layer_count;
            else if (field.kind == GFX_VERTEX_STRIDE) {
                const auto stride = bindings.vertex_strides.at(field.slot);
                if (!stride)
                    throw std::invalid_argument("missing dynamic vertex buffer stride");
                value = *stride;
            } else if (field.kind != GFX_ZERO) {
                const auto& texture = bindings.textures.at(field.slot);
                switch (field.kind) {
                case GFX_TEXTURE_LEVELS: value = texture.levels; break;
                case GFX_TEXTURE_ALPHA: value = texture.alpha_one; break;
                case GFX_TEXTURE_SWIZZLE: value = texture.swizzle; break;
                case GFX_TEXTURE_FORMAT: value = texture.format_word; break;
                }
            }
            upload.data[dword] = value & field.mask;
        }
    };
    pack_words(stage.push, GFX_PUSH_START);
    pack_words(stage.arguments, GFX_ARGUMENT_START);

    size_t count = 0;
    uint32_t stride = 0;
    for (const auto& resource : stage.resources) {
        stride += resource.kind == GFX_IMAGE_HEAP || resource.kind == GFX_SAMPLER_HEAP;
        if (resource.kind != GFX_IMAGE_IDS && resource.kind != GFX_SAMPLER_IDS)
            continue;
        const auto kind = unsigned(resource.kind == GFX_SAMPLER_IDS);
        const size_t dword = (GFX_ID_SLOT + kind) * 4;
        if (dword + 4 > upload.data.size())
            continue; // This shader variant eliminated the lookup.
        const auto& records = bindings.indirect[kind];
        if (records.size() >= 65536)
            throw std::length_error("graphics resource directory exceeds the AIR search range");
        auto& directory = upload.directories.emplace_back();
        directory.dword = dword;
        directory.rows.resize(1);
        for (const auto& record : records)
            directory.rows.push_back({record.id, uint32_t(directory.rows.size()), record.flags});
        std::ranges::sort(directory.rows, {}, &StageUpload::Directory::Row::id);
        count = std::max(count, records.size());
    }
    if (!native.bindless_tex && !native.bindless_samp)
        return upload;
    upload.descriptors.resize(stage.descriptors + count * stride);
    tex::DescriptorTable table(upload.descriptors);
    for (const auto& resource : stage.resources) {
        unsigned slot = resource.heap_index;
        if (resource.kind == GFX_IMAGE_HEAP || resource.kind == GFX_SAMPLER_HEAP) {
            const bool sampler = resource.kind == GFX_SAMPLER_HEAP;
            const auto& records = bindings.indirect[sampler];
            for (size_t i = 0; i <= count; ++i, slot += stride) {
                if (i && i <= records.size())
                    table.set(slot, records[i-1].descriptor);
                else if (sampler)
                    table.set(slot, tex::pack_sampler({}));
                else
                    upload.null_images.push_back(slot);
            }
            continue;
        }
        // Metal reads zeros from an unbound texture and samples an unbound slot with the default
        // sampler: the same neutral entries a heap's element zero gets.
        if (resource.kind == GFX_TEXTURE || resource.kind == GFX_COMBINED) {
            if (const auto* descriptor = bindings.textures.at(resource.texture).descriptor)
                table.set(slot, *descriptor);
            else
                upload.null_images.push_back(slot);
            ++slot;
        }
        if (resource.kind == GFX_SAMPLER || resource.kind == GFX_COMBINED) {
            if (resource.sampler == GFX_UNUSED) {
                table.set(slot, tex::pack_sampler(immutable_sampler(resource)));
            } else {
                const auto* descriptor = bindings.samplers.at(resource.sampler).descriptor;
                table.set(slot, descriptor ? *descriptor : tex::pack_sampler({}));
            }
        }
    }
    return upload;
}

std::vector<uint32_t> DirectGraphicsPipeline::emit(Pass pass, const ResidentStage& vertex,
                                                   const ResidentStage& fragment,
                                                   const DrawState& draw) const
{
    std::vector<uint32_t> words;
    emit(detail::PacketWriter(words), pass, vertex, fragment, draw);
    return words;
}

FragmentEffects DirectGraphicsPipeline::fragment_effects(const DrawState& draw) const
{
    const auto& fs = impl_->variant(Program::Fragment);
    const bool disable_fs = !impl_->has_fragment && !draw.alpha_to_coverage;
    // Keep depth/stencil writes pending until discard, sample-mask and depth
    // export are known. Turnip uses early Z when the fragment shader is bypassed.
    const bool late_depth = !disable_fs && !fs.fs.early_fragment_tests &&
        (fs.has_kill || fs.writes_pos || fs.writes_smask || fs.writes_stencilref ||
         fs.no_earlyz || draw.alpha_to_coverage || draw.force_late_depth);
    return {late_depth, bool(fs.writes_stencilref), bool(fs.writes_smask)};
}

void DirectGraphicsPipeline::emit(detail::PacketWriter out, Pass pass, const ResidentStage& vertex,
                                  const ResidentStage& fragment, const DrawState& draw) const
{
    const bool binning = pass == Pass::Binning;
    if (binning && !can_bin())
        throw std::invalid_argument("binning would replay vertex buffer writes");
    const auto& vs = impl_->variant(binning ? Program::BinningVertex : Program::RenderingVertex);
    const auto* fs = binning ? nullptr : &impl_->variant(Program::Fragment);
    const auto& info = *gfx_device(impl_->native.get());
    // Each stage contributes at most a binary, UBO and descriptor table.
    // The rendering stage can also use a pass-wide input attachment table.
    std::array<GpuRange, 7> immutable;
    size_t immutable_count = 0;
    auto collect = [&](GpuRange range, uint64_t used, unsigned alignment, const char* name) {
        require_range(range, used, alignment, name);
        if (used)
            immutable[immutable_count++] = {range.iova, used};
    };
    auto verify = [&](enum gfx_stage index, const ir3_shader_variant& shader, const ResidentStage& resident) {
        collect(resident.binary, shader.info.size, 128, "shader binary");
        collect(resident.data, 4 * align(gfx_data_words(impl_->native.get(), index), 4), 16, "data UBO");
        const unsigned descriptors = shader.bindless_tex || shader.bindless_samp ?
                                     (*impl_->stages)[index].descriptors : 0;
        collect(resident.descriptors, heap_stride * descriptors, heap_stride, "descriptor heap");
        const auto bytes = private_total(shader, info);
        require_range(resident.private_memory, bytes, 32, "private memory");
        return GpuRange{resident.private_memory.iova, bytes};
    };
    const auto vertex_scratch = verify(GFX_VERTEX, vs, vertex);
    const unsigned input_count = fs ? std::bit_width(impl_->input_attachments) : 0;
    GpuRange fragment_scratch{};
    if (fs) {
        fragment_scratch = verify(GFX_FRAGMENT, *fs, fragment);
        collect(fragment.input_attachments, input_count * heap_stride, heap_stride, "input attachments");
        if (overlaps({vertex.binary.iova, vs.info.size}, {fragment.binary.iova, fs->info.size}))
            throw std::invalid_argument("graphics shader binaries overlap");
    }
    if (overlaps(vertex_scratch, fragment_scratch))
        throw std::invalid_argument("graphics private memory overlaps another stage");
    for (const auto& range : std::span(immutable).first(immutable_count))
        if (overlaps(vertex_scratch, range) || overlaps(fragment_scratch, range))
            throw std::invalid_argument("graphics private memory aliases a shader upload");

    Writer w(out);
    w.reg(SP_HLSQ_MODE_CNTL(A8XX, 0));
    w.reg(A6XX_SP_MODE_CNTL(.constant_demotion_enable = true, .isammode = ISAMMODE_GL));
    w.reg(SP_UPDATE_CNTL(A8XX, .vs_state = true, .hs_state = true, .ds_state = true,
                         .gs_state = true, .fs_state = true));
    w.reg(A6XX_SP_HS_CONFIG(0));
    w.reg(A6XX_SP_DS_CONFIG(0));
    w.reg(A6XX_SP_GS_CONFIG(0));
    w.reg(SP_HS_CONST_CONFIG(A8XX, 0));
    w.reg(SP_DS_CONST_CONFIG(A8XX, 0));
    w.reg(SP_GS_CONST_CONFIG(A8XX, 0));
    w.reg(PC_CNTL(A8XX, .primitive_restart = draw.primitive_restart,
                  .provoking_vtx_last = draw.provoking_vertex_last));
    w.reg(VPC_PC_CNTL(A8XX, .primitive_restart = draw.primitive_restart,
                      .provoking_vtx_last = draw.provoking_vertex_last));

    shader_state(w, vs, info, vertex);
    vertex_fetch(w, vs);
    vertex_link(w, vs, binning ? impl_->bin : impl_->render);
    auto heap = [&](unsigned set, bool use, GpuRange range) {
        w.reg(__SP_GFX_BINDLESS_BASE_DESCRIPTOR<A8XX>(
            set, {.desc_size = use ? BINDLESS_DESCRIPTOR_64B : BINDLESS_DESCRIPTOR_16B,
                  .qword = use ? range.iova : 0}));
    };
    heap(0, vs.bindless_tex || vs.bindless_samp, vertex.descriptors);
    heap(1, fs && (fs->bindless_tex || fs->bindless_samp), fragment.descriptors);
    stage_data(w, true, vs, vertex, gfx_data_words(impl_->native.get(), GFX_VERTEX),
               gfx_data_slot(impl_->native.get(), GFX_VERTEX));
    ir3_shader_variant disabled{};
    if (fs) {
        shader_state(w, *fs, info, fragment);
        stage_data(w, false, *fs, fragment, gfx_data_words(impl_->native.get(), GFX_FRAGMENT),
                   gfx_data_slot(impl_->native.get(), GFX_FRAGMENT));
        if (input_count) {
            const auto base = fragment.input_attachments.iova;
            w.packet(CP_LOAD_STATE6_FRAG, {CP_LOAD_STATE6_0_STATE_TYPE(ST6_CONSTANTS) |
                     CP_LOAD_STATE6_0_STATE_SRC(SS6_INDIRECT) | CP_LOAD_STATE6_0_STATE_BLOCK(SB6_FS_TEX) |
                     CP_LOAD_STATE6_0_NUM_UNIT(input_count), uint32_t(base), uint32_t(base >> 32)});
            w.reg(pack_A6XX_SP_PS_TEXMEMOBJ_BASE({.qword = base}));
            w.reg(A6XX_SP_PS_TSIZE(input_count));
        }
    } else {
        w.reg(A6XX_SP_PS_CONFIG(0));
        w.reg(SP_PS_CONST_CONFIG(A8XX, 0));
        w.reg(pack_A6XX_SP_PS_BASE({.qword = 0}));
        w.reg(A6XX_SP_PS_INSTR_SIZE(0));
        w.reg(A6XX_SP_PS_CNTL_0());
        w.reg(RB_PS_CNTL(A8XX, 0));
    }
    if (!input_count) {
        // The FS input-attachment descriptor base and count are context
        // registers: they outlive the job that set them. A later draw without
        // input attachments must not inherit a base that points into an
        // earlier job's transient upload BO, which may be freed by then; the
        // hardware still reads TSIZE descriptors from it (an SMMU fault at the
        // freed BO's first page, 20261220 gpufault83).
        w.reg(pack_A6XX_SP_PS_TEXMEMOBJ_BASE({.qword = 0}));
        w.reg(A6XX_SP_PS_TSIZE(0));
    }
    fragment_inputs(w, fs ? *fs : disabled, info);
    fragment_outputs(&w, fs ? *fs : disabled);

    const bool disable_fs = binning || (!impl_->has_fragment && !draw.alpha_to_coverage);
    w.reg(RB_RENDER_CNTL(A8XX, .fs_disable = disable_fs, .raster_mode = TYPE_TILED,
                         .raster_direction = LR_TB));
    w.reg(GRAS_SU_RENDER_CNTL(A8XX, .fs_disable = disable_fs));
    w.reg(SP_RENDER_CNTL(A8XX, .fs_disable = disable_fs));

    const auto samples = a3xx_msaa_samples(std::countr_zero(impl_->samples));
    const bool msaa_disabled = samples == MSAA_ONE;
    w.reg(A6XX_TPL1_RAS_MSAA_CNTL(samples));
    w.reg(A6XX_TPL1_DEST_MSAA_CNTL(.samples = samples, .msaa_disable = msaa_disabled));
    w.reg(GRAS_SC_RAS_MSAA_CNTL(A8XX, samples));
    w.reg(GRAS_SC_DEST_MSAA_CNTL(A8XX, .samples = samples, .msaa_disable = msaa_disabled));
    w.reg(A6XX_RB_RAS_MSAA_CNTL(samples));
    w.reg(A6XX_RB_DEST_MSAA_CNTL(.samples = samples, .msaa_disable = msaa_disabled));

    const auto zmode = fs && fragment_effects(draw).late_depth ? A6XX_LATE_Z : A6XX_EARLY_Z;
    w.reg(GRAS_SU_DEPTH_PLANE_CNTL(A8XX, .z_mode = zmode));
    w.reg(A6XX_RB_DEPTH_PLANE_CNTL(.z_mode = zmode));
}

bool DirectGraphicsPipeline::validate(Pass pass, const ResidentStage& vertex, const ResidentStage& fragment,
                                       const DrawState& draw, std::span<const uint32_t> words) const
{
    try {
        const auto expected = emit(pass, vertex, fragment, draw);
        if (words.size() != expected.size())
            return false;
        std::vector<AdrenoPM4Packet> packets(words.size());
        size_t count;
        return AdrenoPM4Plan(words.data(), words.size(), packets.data(), packets.size(), &count) ==
                   AdrenoPM4Success && std::ranges::equal(words, expected);
    } catch (const std::invalid_argument&) {
        return false;
    }
}

} // namespace piano::a830::gfx
