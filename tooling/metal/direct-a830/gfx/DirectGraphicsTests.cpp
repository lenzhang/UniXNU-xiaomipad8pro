/* SPDX-License-Identifier: MIT */
#include "DirectGraphicsPipeline.hpp"
#include "DirectGraphicsCompiler.h"
#include "air.h"
#include "AdrenoPM4.h"
#include "../tiler/DirectGmemTiler.hpp"

#include "util/macros.h"
#include "fd6_hw.h"
#include "freedreno/isa/ir3-isa.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>

struct fd_reg_pair {
    uint32_t reg;
    uint64_t value;
    bool is_address;
};

#define TU_CS_H
#include "a6xx-pack.xml.h"
#undef TU_CS_H

using namespace piano::a830;
using namespace piano::a830::gfx;

namespace {

// Pinned Gen8 XML offsets for the variant-specific register groups.
constexpr uint32_t vpc_interp = 0x9240, vpc_replacement = 0x9248;
constexpr uint32_t pc_vs = 0x9b02, vpc_vs = 0x9300;
constexpr uint32_t ps_descriptor_base = 0xab0c, ps_sysvals = 0xa9c8;
constexpr uint32_t gras_interp = 0x8080, rb_param_limit = 0x8866;
constexpr uint32_t rb_render_cntl = 0x8801, gras_render_cntl = 0x8088, sp_render_cntl = 0xa9aa;

unsigned checks = 0, negatives = 0, packets = 0, decoded = 0;

void check(bool pass, std::string_view what)
{
    if (!pass)
        throw std::runtime_error(std::string(what));
    ++checks;
}

template <class F>
void rejects(std::string_view what, F action)
{
    bool failed = false;
    try {
        action();
    } catch (const std::exception&) {
        failed = true;
    }
    check(failed, what);
    ++negatives;
}

struct PacketStream {
    std::span<const uint32_t> words;
    std::vector<AdrenoPM4Packet> plan;
    std::map<uint32_t, size_t> registers;
    std::map<std::pair<unsigned, unsigned>, size_t> loads; // {state block, UBO slot}: the address's low word.

    // With `patches`, the hull and domain stages load UBOs as well.
    explicit PacketStream(std::span<const uint32_t> stream, bool patches = false)
        : words(stream), plan(stream.size())
    {
        size_t count = 0;
        check(AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count) ==
              AdrenoPM4Success, "independent PM4 packet grammar");
        plan.resize(count);
        size_t cursor = 0;
        for (const auto& packet : plan) {
            const uint32_t header = words[cursor];
            check(packet.header_word == cursor, "contiguous packet coverage");
            if (packet.type == 4) {
                check(std::popcount(header & 0xff) % 2 == 1 &&
                      std::popcount(header & 0x0bffff00) % 2 == 1, "type 4 odd parity");
                for (unsigned i = 0; i < packet.payload_words; ++i)
                    registers[packet.identifier + i] = cursor + i + 1;
            } else {
                check(packet.type == 7 && std::popcount(header & 0xbfff) % 2 == 1 &&
                      std::popcount(header & 0xff0000) % 2 == 1, "type 7 odd parity");
                check((packet.identifier == CP_LOAD_STATE6_GEOM ||
                       packet.identifier == CP_LOAD_STATE6_FRAG) && packet.payload_words == 5,
                      "only stage-local UBO loads are emitted");
                const uint32_t control = words[cursor + 1];
                unsigned stage = packet.identifier == CP_LOAD_STATE6_GEOM ? SB6_VS_SHADER : SB6_FS_SHADER;
                const unsigned block = (control & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT;
                if (patches && stage == SB6_VS_SHADER && (block == SB6_HS_SHADER || block == SB6_DS_SHADER))
                    stage = block;
                loads[{block, (control & CP_LOAD_STATE6_0_DST_OFF__MASK) >> CP_LOAD_STATE6_0_DST_OFF__SHIFT}] = cursor + 4;
                check((control & (CP_LOAD_STATE6_0_STATE_TYPE__MASK | CP_LOAD_STATE6_0_STATE_SRC__MASK |
                                  CP_LOAD_STATE6_0_STATE_BLOCK__MASK | CP_LOAD_STATE6_0_NUM_UNIT__MASK)) ==
                      (CP_LOAD_STATE6_0_STATE_TYPE(ST6_UBO) | CP_LOAD_STATE6_0_STATE_SRC(SS6_DIRECT) |
                       CP_LOAD_STATE6_0_STATE_BLOCK(a6xx_state_block(stage)) | CP_LOAD_STATE6_0_NUM_UNIT(1)),
                      "UBO load has the correct shader block and size");
                check(words[cursor + 2] == 0 && words[cursor + 3] == 0 &&
                      (words[cursor + 4] & 15) == 0, "UBO payload alignment");
            }
            cursor += 1 + packet.payload_words;
        }
        check(cursor == words.size(), "entire PM4 stream decoded");
        packets += plan.size();
    }

    uint32_t reg(uint32_t name) const { return words[registers.at(name)]; }
    uint64_t qword(uint32_t name) const { return reg(name) | (uint64_t(reg(name + 1)) << 32); }
};

std::string check_program(const ProgramInfo& info, bool inspect_opcodes)
{
    check(info.instruction_units > 0 && info.binary.size_bytes() % 128 == 0 &&
          uint64_t(info.instruction_units) * 128 <= info.binary.size_bytes(), "shader upload extent");
    check(std::ranges::any_of(info.binary, [](uint32_t word) { return word != 0; }),
          "nonzero ir3 binary");
    check(info.full_registers < 64 && info.half_registers < 64 && !(info.branchstack & 1) &&
          (info.wave_size == 64 || info.wave_size == 128), "Gen8 register and wave bounds");

    if (!inspect_opcodes)
        return {};
    char* raw = nullptr;
    size_t bytes = 0;
    FILE* stream = open_memstream(&raw, &bytes);
    check(stream, "allocate shader disassembly stream");
    isa_decode_options options{};
    options.gpu_id = 830;
    options.show_errors = true;
    options.branch_labels = true;
    options.no_match_cb = [](FILE* file, const BITSET_WORD*, size_t) { fputs("UNDECODED", file); };
    ir3_isa_disasm(const_cast<uint32_t*>(info.binary.data()), int(info.instruction_units * 128),
                   stream, &options);
    fclose(stream);
    std::unique_ptr<char, decltype(&std::free)> owner(raw, std::free);
    check(raw && bytes, "ir3 decoded instructions");
    std::string text(raw, bytes);
    check(text.find("UNDECODED") == std::string::npos &&
          text.find("dontcare bits") == std::string::npos &&
          text.find("bitset conflict") == std::string::npos, "all ir3 opcodes decode");
    if (std::getenv("PIANO_TEST_SHOW_DISASSEMBLY"))
        std::cout << text << '\n';
    // A vertex stage in front of a hull stage hands its wave on (chmask, chsh).
    check(text.find("end") != std::string::npos || text.find("chsh") != std::string::npos, "ir3 shader terminator");

    ++decoded;
    return text;
}

std::pair<unsigned, unsigned> loop_global_loads(std::string_view assembly,
                                                 std::string_view opcode = "ldg.u32")
{
    std::vector<std::string> lines;
    std::map<std::string, size_t> labels;
    size_t start = 0;
    while (start <= assembly.size()) {
        size_t end = assembly.find('\n', start);
        if (end == std::string_view::npos)
            end = assembly.size();
        lines.emplace_back(assembly.substr(start, end - start));
        const auto& line = lines.back();
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
            for (size_t i = 0; i < colon; ++i) {
                if (line[i] == 'l' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t') &&
                    i + 1 < colon && line.find_first_not_of("0123456789", i + 1) == colon) {
                    labels[line.substr(i, colon - i)] = lines.size() - 1;
                    break;
                }
            }
        }
        if (end == assembly.size())
            break;
        start = end + 1;
    }

    std::vector<std::pair<size_t, size_t> > intervals;
    for (size_t i = 0; i < lines.size(); ++i) {
        const size_t jump = lines[i].find("jump #l");
        if (jump == std::string::npos)
            continue;
        const size_t name = jump + 6;
        const size_t end = lines[i].find_first_not_of("0123456789", name + 1);
        const auto label = labels.find(lines[i].substr(name, end - name));
        if (label == labels.end() || label->second >= i)
            continue;
        intervals.emplace_back(label->second, i);
    }
    size_t loop_begin = 0, loop_end = 0;
    for (const auto& [begin, end] : intervals)
        if (end - begin > loop_end - loop_begin) {
            loop_begin = begin;
            loop_end = end;
        }
    std::vector<bool> nested(lines.size());
    for (const auto& [begin, end] : intervals)
        if (begin > loop_begin && end < loop_end)
            for (size_t i = begin; i <= end; ++i)
                nested[i] = true;
    unsigned loads = 0;
    for (size_t i = loop_begin; i <= loop_end && i < lines.size(); ++i)
        loads += !nested[i] && lines[i].find(opcode) != std::string::npos;
    return {unsigned(intervals.size()), loads};
}

unsigned opcode_count(std::string_view assembly, std::string_view opcode)
{
    unsigned count = 0;
    size_t start = 0;
    while (start <= assembly.size()) {
        const size_t end = assembly.find('\n', start);
        const std::string_view line = assembly.substr(start, end - start);
        count += line.find(opcode) != std::string_view::npos;
        if (end == std::string_view::npos)
            break;
        start = end + 1;
    }
    return count;
}

ResidentStage resident(uint64_t base, const ProgramInfo& program, const StageUpload& upload)
{
    return {
        {base, program.binary.size_bytes()},
        {base + 0x100000, upload.data.size() * sizeof(uint32_t)},
        {base + 0x200000, upload.descriptors.size() * sizeof(tex::TextureDescriptor)},
        {base + 0x300000, program.private_bytes},
    };
}

void check_link(const Linkage& link, const PacketStream& packet)
{
    check(link.position != 0xff && link.position + 4 <= link.stride &&
          link.fragment_components <= link.position, "position follows linked varyings");
    check(link.outputs.size() <= 31, "SP export count field");
    check((packet.reg(REG_A6XX_SP_VS_OUTPUT_CNTL) & 63) == link.outputs.size(), "SP export count");
    check((packet.reg(pc_vs) & 255) == link.stride &&
          (packet.reg(vpc_vs) & 255) == link.stride, "agreeing VPC strides");
    std::array<bool, 128> assigned{};
    for (unsigned i = 0; i < link.outputs.size(); ++i) {
        const auto& v = link.outputs[i];
        const auto param = packet.reg(REG_A6XX_SP_VS_OUTPUT_REG(i / 2)) >> ((i % 2) * 16);
        check((param & 255) == v.regid && ((param >> 8) & 15) == v.components, "SP VS export map");
        const auto dest = packet.reg(REG_A6XX_SP_VS_VPC_DEST_REG(i / 4)) >> ((i % 4) * 8);
        check((dest & 255) == v.location, "SP VPC destination map");
        check(v.components && v.regid < 0xfc && v.location + std::bit_width(unsigned(v.components)) <= link.stride,
              "live export register and VPC extent");
        for (unsigned c = 0; c < std::bit_width(unsigned(v.components)); ++c) {
            check(!assigned[v.location + c], "VPC slots do not overlap");
            assigned[v.location + c] = true;
        }
    }
    for (unsigned i = 0; i < link.interpolation.size(); ++i) {
        check(packet.reg(vpc_interp + i) == link.interpolation[i] &&
              packet.reg(vpc_replacement + i) == link.replacement[i],
              "complete interpolation and replacement maps");
    }
}

void check_shader(const ProgramInfo& program, const PacketStream& pm4,
                  const ResidentStage& range, bool fragment)
{
    const uint32_t start = fragment ? REG_A6XX_SP_PS_BASE : REG_A6XX_SP_VS_BASE;
    const uint32_t size = fragment ? REG_A6XX_SP_PS_INSTR_SIZE : REG_A6XX_SP_VS_INSTR_SIZE;
    const uint32_t first = fragment ? REG_A6XX_SP_PS_PROGRAM_COUNTER_OFFSET :
                                     REG_A6XX_SP_VS_PROGRAM_COUNTER_OFFSET;
    const uint32_t control = pm4.reg(fragment ? REG_A6XX_SP_PS_CNTL_0 : REG_A6XX_SP_VS_CNTL_0);
    check(pm4.qword(start) == range.binary.iova && pm4.reg(size) == program.instruction_units &&
          pm4.reg(first) == 0, "resident shader pointer, instruction length and entry offset");
    check((control >> 1 & 63) == program.half_registers &&
          (control >> 7 & 63) == program.full_registers &&
          (control >> 13 & 127) == program.branchstack, "SP register footprints and branch stack");
    check(bool(control & (1u << (fragment ? 31 : 20))) == program.merged_registers, "SP merged register mode");
    if (fragment)
        check(bool(control & A6XX_SP_PS_CNTL_0_THREADSIZE(THREAD128)) == (program.wave_size == 128),
              "SP fragment wave size");
}

void mutations(const DirectGraphicsPipeline& pipeline, const ResidentStage& vs, const ResidentStage& fs,
               const PacketStream& packet)
{
    auto compare = [&](std::vector<uint32_t> words, std::string_view description) {
        check(!pipeline.validate(Pass::Rendering, vs, fs, {}, words), description);
        ++negatives;
    };
    auto change = [&](size_t at, uint32_t bits, std::string_view description) {
        std::vector words(packet.words.begin(), packet.words.end());
        words.at(at) ^= bits;
        compare(std::move(words), description);
    };
    change(0, 1u << 7, "reject type 4 count parity");
    change(0, 1u << 27, "reject type 4 register parity");
    change(0, 1u << 26, "reject type 4 reserved bit");
    for (const auto& op : packet.plan) {
        if (op.type != 7)
            continue;
        change(op.header_word, 1u << 15, "reject type 7 count parity");
        change(op.header_word, 1u << 23, "reject type 7 opcode parity");
        change(op.header_word, 1u << 14, "reject type 7 reserved bit");
        change(op.header_word + 1, 1u << 22, "reject UBO shader block mutation");
        change(op.header_word + 4, 16, "reject alternate UBO address");
        break;
    }
    compare({packet.words.begin(), packet.words.end() - 1}, "reject truncated packet");
    std::vector more(packet.words.begin(), packet.words.end());
    more.push_back(0x70800000);
    compare(std::move(more), "reject appended packet");
    for (uint32_t reg : std::array<uint32_t, 9>{REG_A6XX_SP_VS_BASE, REG_A6XX_SP_PS_BASE, REG_A6XX_SP_VS_INSTR_SIZE,
                         REG_A6XX_SP_PS_PROGRAM_COUNTER_OFFSET, pc_vs,
                         vpc_interp, REG_A6XX_SP_PS_OUTPUT_REG(0),
                         rb_param_limit, REG_A6XX_RB_DEPTH_PLANE_CNTL})
        change(packet.registers.at(reg), 1, "reject shader state mutation");

    auto bad = vs;
    bad.binary.iova += 32;
    rejects("misaligned binary IOVA", [&] { pipeline.emit(Pass::Rendering, bad, fs); });
    bad = vs;
    bad.binary.bytes--;
    rejects("undersized binary BO", [&] { pipeline.emit(Pass::Rendering, bad, fs); });
    bad = vs;
    bad.binary.iova = (uint64_t{1} << 48) - 128;
    bad.binary.bytes += 128;
    rejects("binary address exceeds aperture", [&] { pipeline.emit(Pass::Rendering, bad, fs); });
    bad = vs;
    bad.binary.iova = fs.binary.iova;
    rejects("vertex and fragment uploads alias", [&] { pipeline.emit(Pass::Rendering, bad, fs); });
    bad = fs;
    bad.descriptors.bytes--;
    rejects("descriptor heap has no space for last slot", [&] { pipeline.emit(Pass::Rendering, vs, bad); });
    bad = fs;
    bad.descriptors.iova += 16;
    rejects("descriptor heap alignment", [&] { pipeline.emit(Pass::Rendering, vs, bad); });
    bad = fs;
    bad.data.bytes--;
    rejects("constant buffer data UBO undersized", [&] { pipeline.emit(Pass::Rendering, vs, bad); });
    rejects("missing fragment binary", [&] { pipeline.emit(Pass::Rendering, vs); });
}

void compose_tiled_pass(std::span<const uint32_t> binning, std::span<const uint32_t> rendering)
{
    // Reserve room for a non-indexed triangle packet after each pipeline
    // state segment, just as the render encoder does for its IB2s.
    auto draw_ib = [](std::span<const uint32_t> state) {
        std::vector<uint32_t> words(state.begin(), state.end());
        uint32_t header;
        check(AdrenoPM4Type7(CP_DRAW_INDX_OFFSET, 3, &header) == AdrenoPM4Success, "draw packet");
        words.insert(words.end(), {header, CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(DI_PT_TRILIST) |
                CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX), 1, 3});
        std::vector<AdrenoPM4Packet> plan(words.size());
        size_t count = 0;
        check(AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count) ==
              AdrenoPM4Success && plan[count - 1].identifier == CP_DRAW_INDX_OFFSET, "pipeline plus draw IB2");
        packets += count;
        return words;
    };
    const auto bin_ib = draw_ib(binning);
    const auto draw = draw_ib(rendering);
    tiler::Pass pass{.width = 240, .height = 96, .binning = tiler::Binning::Enabled,
                     .max_tile_width = 96, .max_tile_height = 64};
    pass.colors[0] = tiler::Attachment{.format = tiler::Format::RGBA8, .load = tiler::LoadAction::Clear};
    const tiler::Resources resources{
        .binning_ib = {0x8000000, bin_ib.size() * sizeof(uint32_t)},
        .draw_ib = {0x8100000, draw.size() * sizeof(uint32_t)},
        .vsc = {0x8200000, 0x200000},
        .vsc_overflow = {0x8500000, tiler::vsc_overflow_bytes},
    };
    const auto tiled = tiler::build(pass, resources);
    check(tiled.error == tiler::BuildError::None && tiled.layout.hw_binning && !tiled.layout.use_sysmem,
          "graphics IB2 pair accepted by GMEM tiler");
    std::vector<AdrenoPM4Packet> plan(tiled.words.size());
    size_t count = 0;
    check(AdrenoPM4Plan(tiled.words.data(), tiled.words.size(), plan.data(), plan.size(), &count) ==
          AdrenoPM4Success, "tiled graphics IB1 packet grammar");
    unsigned bin_calls = 0, render_calls = 0;
    for (const auto& packet : std::span(plan).first(count)) {
        if (packet.type != 7 || packet.identifier != CP_INDIRECT_BUFFER)
            continue;
        const auto data = std::span(tiled.words).subspan(packet.header_word + 1, packet.payload_words);
        check(data.size() == 3, "indirect graphics IB payload");
        const uint64_t iova = data[0] | (uint64_t(data[1]) << 32);
        if (iova == resources.binning_ib.iova) {
            check(render_calls == 0 && data[2] == bin_ib.size(), "GMEM calls binning IB first");
            ++bin_calls;
        } else {
            check(bin_calls == 1 && iova == resources.draw_ib.iova && data[2] == draw.size(),
                  "GMEM draw IB IOVA and extent");
            ++render_calls;
        }
    }
    check(bin_calls == 1 && render_calls == tiled.layout.tiles_x * tiled.layout.tiles_y,
          "one binning call, then the rendering IB per tile");
    packets += count;
}

enum class Scenario {
    Quad, Mesh, GBuffer, Cutout, Transform,
    GlobalLoop, GlobalAtomic, GlobalDynamicLoadStoreLoad, GlobalDynamicStores,
    GlobalDynamicAtomic, GlobalDynamicVolatile, GlobalAlias, GlobalConditional,
    Msaa, Coverage, VertexTexture, VertexWrite
};

bool global_scenario(Scenario scenario)
{
    return scenario >= Scenario::GlobalLoop && scenario <= Scenario::GlobalConditional;
}

void fixture(std::span<const uint8_t> library, Scenario scenario, const char* name,
             const char* vertex, const char* fragment, std::span<const uint8_t> fragment_library = {})
{
    if (fragment_library.empty())
        fragment_library = library;
    Options options;
    if (scenario == Scenario::GBuffer) {
        options.color_formats = {70, 115, 0, 115, 0, 0, 0, 125};
        options.depth_format = 252;
    }
    if (scenario == Scenario::Msaa || scenario == Scenario::Coverage)
        options.samples = 4;
    const auto pipeline = DirectGraphicsPipeline::compile({library, vertex}, {fragment_library, fragment}, options);
    const auto vs = pipeline.program(Program::RenderingVertex);
    const auto bin = pipeline.program(Program::BinningVertex);
    const auto fs = pipeline.program(Program::Fragment);
    const bool inspect_opcodes = !std::getenv("PIANO_TEST_NO_DISASSEMBLY");
    const auto vs_asm = check_program(vs, inspect_opcodes);
    check_program(bin, inspect_opcodes);
    const auto fs_asm = check_program(fs, inspect_opcodes);
    if (scenario != Scenario::VertexTexture)
        check(!std::ranges::equal(vs.binary, bin.binary), "rendering and binning shaders are distinct");
    const bool safe_to_bin = scenario != Scenario::VertexWrite;
    check(pipeline.can_bin() == safe_to_bin, "vertex stores control binning eligibility");

    const auto y_layout = tex::TextureLayout::create({.format = tex::Format::r8_unorm, .width = 64, .height = 64});
    const auto uv_layout = tex::TextureLayout::create({.format = tex::Format::rg8_unorm, .width = 32, .height = 32});
    const auto y = tex::pack_texture(y_layout, {}, {0x6000000, y_layout.size_bytes()}).sampled;
    const auto uv = tex::pack_texture(uv_layout, {}, {0x6100000, uv_layout.size_bytes()}).sampled;
    const auto sampler = tex::pack_sampler({.min_filter = tex::Filter::linear, .mag_filter = tex::Filter::linear});

    StageBindings bindings;
    bindings.buffers[0] = {0x4000000, 512};
    bindings.buffers[4] = {0x4100000, 64};
    bindings.buffers[5] = {0x4180000, 4};
    bindings.buffers[6] = {0x4300000, 64};
    bindings.buffers[7] = {0x4380000, 64};
    bindings.buffers[30] = {0x4200000, 64};
    bindings.textures[0].descriptor = &y;
    bindings.textures[2].descriptor = &y;
    bindings.textures[8].descriptor = &y;
    bindings.textures[15].descriptor = &uv;
    bindings.samplers[1].descriptor = &sampler;
    bindings.samplers[15].descriptor = &sampler;
    bindings.base_vertex = 17;
    bindings.base_instance = 23;
    const auto vs_data = pipeline.prepare(Program::RenderingVertex, bindings);
    const auto bin_data = pipeline.prepare(Program::BinningVertex, bindings);
    const auto fs_data = pipeline.prepare(Program::Fragment, bindings);

    const auto vbo = resident(0x100000100000, vs, vs_data);
    const auto bbo = resident(0x100000500000, bin, bin_data);
    const auto fbo = resident(0x100000900000, fs, fs_data);
    const auto render = pipeline.emit(Pass::Rendering, vbo, fbo);
    const PacketStream render_pm4(render);
    check(pipeline.validate(Pass::Rendering, vbo, fbo, {}, render), "round-trip rendering pass");
    check_shader(vs, render_pm4, vbo, false);
    check_shader(fs, render_pm4, fbo, true);
    if (safe_to_bin) {
        const auto binning = pipeline.emit(Pass::Binning, bbo);
        const PacketStream bin_pm4(binning);
        check(pipeline.validate(Pass::Binning, bbo, {}, {}, binning), "round-trip binning pass");
        check(!pipeline.validate(Pass::Rendering, vbo, fbo, {}, binning), "binning stream cannot replace draw state");
        check_shader(bin, bin_pm4, bbo, false);
        check(!bin_pm4.reg(REG_A6XX_SP_PS_CONFIG) && !bin_pm4.qword(REG_A6XX_SP_PS_BASE) &&
              !bin_pm4.reg(REG_A6XX_RB_PS_OUTPUT_MASK), "binning resets fragment state");
        check_link(pipeline.linkage(Pass::Binning), bin_pm4);
        if (scenario == Scenario::Quad)
            compose_tiled_pass(binning, render);
    } else {
        rejects("binning must not replay a device buffer store", [&] { pipeline.emit(Pass::Binning, bbo); });
    }

    const auto& render_link = pipeline.linkage(Pass::Rendering);
    const auto& bin_link = pipeline.linkage(Pass::Binning);
    check_link(render_link, render_pm4);
    check(!bin_link.fragment_components && bin_link.position == 0 &&
          (global_scenario(scenario) || bin_link.outputs.size() < render_link.outputs.size()),
          "binning exports position and raster builtins");
    check(global_scenario(scenario) ||
          (render_link.fragment_components > 0 && render_link.position > 0),
          "rendering has live fragment varyings");
    const auto depth = render_pm4.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL);
    const unsigned expected_mrt = scenario == Scenario::GBuffer ? 0x8b : 1;
    check(fs.mrt_mask == expected_mrt, "MRT output mapping");
    uint32_t components = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (expected_mrt & (1u << i))
            components |= 0xfu << (i * 4);
    check(render_pm4.reg(REG_A6XX_SP_PS_OUTPUT_MASK) == components &&
          render_pm4.reg(REG_A6XX_RB_PS_OUTPUT_MASK) == components, "sparse MRT component masks");

    switch (scenario) {
    case Scenario::Quad: {
        check(vs.attributes.size() == 2 && std::ranges::any_of(vs.attributes,
              [](const auto& attr) { return attr.index == 15; }), "sparse attribute 15");
        check(fs.bindless && fs_data.descriptors.size() >= 3 &&
              std::ranges::find(fs_data.descriptors, y) != fs_data.descriptors.end() &&
              std::ranges::find(fs_data.descriptors, uv) != fs_data.descriptors.end() &&
              std::ranges::find(fs_data.descriptors, tex::sampler_slot(sampler)) != fs_data.descriptors.end(),
              "both planes and the runtime sampler use 64-byte descriptors");
        check(render_pm4.qword(ps_descriptor_base) == (fbo.descriptors.iova | 3),
              "Gen8 FS descriptor heap root and stride");
        check(fs_data.buffer_mask == (1u << 30) && fs_data.data[4 * 30] == bindings.buffers[30].iova &&
              fs_data.data[4 * 30 + 2] == 64, "buffer slot 30 and size");
        const uint32_t interp = render_pm4.reg(gras_interp);
        check(interp & A8XX_GRAS_CL_INTERP_CNTL_IJ_PERSP_PIXEL, "center perspective interpolation");
        check(interp & A8XX_GRAS_CL_INTERP_CNTL_IJ_PERSP_CENTROID, "centroid perspective interpolation");
        mutations(pipeline, vbo, fbo, render_pm4);
        // Unbound slots read as Metal does: the default sampler, and a zero image the render
        // engine fills into each null_images slot.
        auto samplers = [](const StageUpload& upload, const tex::SamplerDescriptor& state) {
            return std::ranges::count_if(upload.descriptors, [&](const tex::TextureDescriptor& entry) {
                return std::equal(state.begin(), state.end(), entry.begin());
            });
        };
        auto unbound = bindings;
        unbound.samplers[15] = {};
        const auto default_sampler = pipeline.prepare(Program::Fragment, unbound);
        check(default_sampler.descriptors.size() == fs_data.descriptors.size() && fs_data.null_images.empty() &&
              samplers(fs_data, sampler) > samplers(default_sampler, sampler) &&
              samplers(default_sampler, tex::pack_sampler({})) > samplers(fs_data, tex::pack_sampler({})),
              "unbound runtime sampler gets the default");
        unbound = bindings;
        unbound.textures[15] = {};
        const auto null_texture = pipeline.prepare(Program::Fragment, unbound);
        check(null_texture.null_images.size() == 1 &&
              std::ranges::count(fs_data.descriptors, uv) == 1 && !std::ranges::count(null_texture.descriptors, uv) &&
              null_texture.null_images.front() < null_texture.descriptors.size(), "unbound texture slot 15 is a null image");
        // A cubic sampler keeps the hardware cubic filter on a view that takes it and its
        // linear form on one that does not (a 3D, cube or 32-bit float view); never nearest.
        const tex::SamplerSpec cubic_spec{.min_filter = tex::Filter::cubic, .mag_filter = tex::Filter::cubic};
        const auto cubic_state = tex::pack_sampler(cubic_spec);
        const auto linear_state = tex::pack_sampler(tex::without_cubic(cubic_spec));
        auto cubic = bindings;
        cubic.samplers[15] = {.descriptor = &cubic_state, .linear = &linear_state};
        const auto cubic_upload = pipeline.prepare(Program::Fragment, cubic);
        check(samplers(cubic_upload, cubic_state) == samplers(fs_data, sampler) &&
              !samplers(cubic_upload, linear_state), "a cubic sampler on cubic views keeps the cubic filter");
        for (auto& texture : cubic.textures)
            texture.cubic = false;
        const auto linear_upload = pipeline.prepare(Program::Fragment, cubic);
        check(samplers(linear_upload, linear_state) == samplers(fs_data, sampler) &&
              !samplers(linear_upload, cubic_state), "a cubic sampler on other views falls back to linear");
        auto invalid = bindings;
        invalid.buffers[30].bytes = uint64_t{1} << 32;
        rejects("buffer byte count overflow", [&] { pipeline.prepare(Program::Fragment, invalid); });
        break;
    }
    case Scenario::Mesh:
        check(vs.vertex_id_reg != 0xfc && vs.instance_id_reg != 0xfc, "vertex and instance sideband inputs");
        check(vs_data.buffer_mask == 1 && vs_data.data[2] == 512, "device buffer byte bounds");
        check(bin_link.point_size == 4 && render_link.point_size == render_link.position + 4, "point-size export");
        check(std::ranges::any_of(render_link.interpolation, [](auto word) { return word != 0; }),
              "flat integral varying");
        check((render_pm4.reg(ps_sysvals) & 255) != 0xfc, "front-facing system value");
        break;
    case Scenario::GBuffer:
        check(fs.depth_export && depth == A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(A6XX_LATE_Z) &&
              render_pm4.reg(REG_A6XX_RB_PS_OUTPUT_CNTL) & A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_Z,
              "MRT shader depth export uses late Z");
        break;
    case Scenario::Cutout: {
        check(fs.discard && (!inspect_opcodes || fs_asm.find("kill") != std::string::npos ||
                             fs_asm.find("demote") != std::string::npos) &&
              depth == A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(A6XX_LATE_Z), "discard executes before depth writes");
        check(fs_data.descriptors.size() == 2, "constexpr shader descriptor count");
        check(fs_data.descriptors[0] == y, "constexpr shader texture descriptor");
        const auto expected = tex::sampler_slot(tex::pack_sampler({
                  .min_filter = tex::Filter::linear, .mag_filter = tex::Filter::linear,
                  .mip_filter = tex::MipFilter::nearest, .max_lod = .25f}));
        check(fs_data.descriptors[1] == expected, "constexpr sampler state");
        break;
    }
    case Scenario::Transform:
        check(vs_data.buffer_mask == (1u << 4) && bin_data.buffer_mask == (1u << 4) &&
              fs_data.buffer_mask == (1u << 4), "per-stage constant buffer bindings");
        check(std::ranges::find(vs_data.data, bindings.base_vertex) != vs_data.data.end() &&
              std::ranges::find(vs_data.data, bindings.base_instance) != vs_data.data.end(),
              "AIR push constants share the stage data UBO");
        check(depth == A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(A6XX_EARLY_Z), "read-only fragment shader can use early Z");
        break;
    case Scenario::GlobalLoop: {
        const auto [loops, loads] = loop_global_loads(fs_asm);
        check(fs_asm.find("atomic.g") != std::string::npos,
              "offset-table fixture retains its device atomics");
        check(loops > 0, "offset-table fixture retains a backward-branch loop");
        check(loads <= 14, "nine chased loads plus five atomic/CAS loads remain in the offset-table "
                            "loop, got " + std::to_string(loads));
        break;
    }
    case Scenario::GlobalAtomic: {
        const auto [loops, loads] = loop_global_loads(fs_asm);
        check(loops > 0 && fs_asm.find("atomic.g") != std::string::npos,
              "atomic-table fixture retains its loop and atomics");
        check(loads == 20, "a slot reached by atomics is never marked read-only or CSE'd, got " +
                               std::to_string(loads));
        break;
    }
    case Scenario::GlobalDynamicLoadStoreLoad:
    case Scenario::GlobalDynamicAtomic:
    case Scenario::GlobalDynamicVolatile:
    case Scenario::GlobalAlias: {
        const unsigned loads = opcode_count(fs_asm, "ldg.u32");
        const unsigned expected = scenario == Scenario::GlobalAlias ? 14 : 9;
        check(loads == expected, "a write through a loaded or aliased pointer keeps both data loads; "
                                 "expected " + std::to_string(expected) + " total plain global loads, got " +
                                 std::to_string(loads));
        check(opcode_count(fs_asm, "stg.u32") == 1 ||
                  (scenario == Scenario::GlobalDynamicAtomic && fs_asm.find("atomic.g") != std::string::npos),
              "the intervening wide store, atomic, or volatile access remains");
        break;
    }
    case Scenario::GlobalDynamicStores: {
        const unsigned stores = opcode_count(fs_asm, "stg.u32");
        check(stores == 3, "three wide stores through a loaded pointer all remain, got " +
                               std::to_string(stores));
        check(opcode_count(fs_asm, "ldg.u32") == 8, "the final wide load and root reads remain");
        break;
    }
    case Scenario::GlobalConditional: {
        const auto [loops, loads] = loop_global_loads(fs_asm, "ldg.u32");
        check(loops > 0, "conditional fixture retains its zero-trip loop");
        check(loads > 0 && opcode_count(fs_asm, "ldg.u32") >= loads,
              "a conditional global load is not hoisted above its condition");
        break;
    }
    case Scenario::Msaa:
        check(fs.per_sample && render_pm4.reg(REG_A6XX_RB_PS_SAMPLEFREQ_CNTL), "per-sample fragment scheduling");
        check(render_pm4.reg(REG_A6XX_RB_PS_INPUT_CNTL) & A6XX_RB_PS_INPUT_CNTL_SAMPLEID, "sample ID input");
        check(render_pm4.reg(REG_A6XX_RB_RAS_MSAA_CNTL) == MSAA_FOUR, "4x raster sample state");
        break;
    case Scenario::Coverage:
        check(!fs.per_sample, "coverage-only shader runs per pixel");
        check(render_pm4.reg(REG_A6XX_RB_PS_INPUT_CNTL) & A6XX_RB_PS_INPUT_CNTL_SAMPLEMASK, "sample mask input");
        break;
    case Scenario::VertexTexture:
        check(vs.bindless && bin.bindless && fs.bindless && !bin_data.descriptors.empty(),
              "both VS variants retain the position texture dependency");
        check(render_pm4.qword(ps_descriptor_base - 2) == (vbo.descriptors.iova | 3) &&
              render_pm4.qword(ps_descriptor_base) == (fbo.descriptors.iova | 3),
              "VS and FS bindless sets have independent bases");
        break;
    case Scenario::VertexWrite:
        check(vs_data.written_buffers == (1u << 6) &&
              (!inspect_opcodes || vs_asm.find("stg") != std::string::npos), "bounded device store");
        break;
    }

    std::cout << "PASS " << name << " (VS/BV/FS " << vs.instruction_units << '/' << bin.instruction_units
              << '/' << fs.instruction_units << " instruction units, FS wave" << fs.wave_size << ")\n";
}

// Turnip's tessellation state (tu6_emit_hs, tu6_emit_ds, tu6_emit_patch_control_points and
// tu6_draw_common of the pinned Mesa) for patches of one control point.
void patches(std::span<const uint8_t> library)
{
    const bool inspect_opcodes = !std::getenv("PIANO_TEST_NO_DISASSEMBLY");
    Options options;
    auto& tess = options.tessellation;
    tess.attributes[0] = {30, 0, 1};  // float3
    tess.attributes[1] = {29, 12, 1}; // float2
    tess.attributes[2] = {31, 0, 2};  // float4
    tess.buffers[1] = {20, 4, 1};     // per patch control point
    tess.buffers[2] = {16, 3, 1};     // per patch
    enum { pow2, integer, fractional_odd, fractional_even };
    for (const bool quad : {false, true}) {
        const char* entry = quad ? "quad_patch_vs" : "triangle_patch_vs";
        for (const uint32_t partition : {pow2, integer, fractional_odd, fractional_even}) {
            for (const uint32_t winding : {0u, 1u}) {
                tess.partition_mode = partition;
                tess.output_winding = winding;
                const auto pipeline = DirectGraphicsPipeline::compile({library, entry}, {library, "msaa_fs"}, options);
                const auto* patch = pipeline.patch();
                check(patch && patch->quad == quad && patch->control_points == (quad ? 4 : 3), "patch type and size");
                check(pipeline.programs().size() == 4 && !pipeline.can_bin(), "four stages and no binning");
                rejects("a patch pipeline has no binning program", [&] { pipeline.program(Program::BinningVertex); });

                StageBindings bindings;
                bindings.buffers[1] = {0x4000000, 0x1000};
                bindings.buffers[2] = {0x4100000, 0x1000};
                bindings.buffers[4] = {0x4200000, 64};
                bindings.base_vertex = 17;
                bindings.base_instance = 23;
                rejects("the fetches need the strides", [&] { pipeline.prepare(Program::RenderingVertex, bindings); });
                bindings.vertex_strides[1] = 20;
                bindings.vertex_strides[2] = 16;
                StageBindings hull_bindings;
                hull_bindings.buffers[GFX_HULL_FACTORS] = {0x5000000, 0x100};
                hull_bindings.patch = {.factor_offset = 2, .instance_stride = 48, .factor_scale = 1.5f,
                                       .patch_index_offset = 1, .patch_indices = true, .control_index_offset = 3};
                const auto domain = pipeline.program(Program::RenderingVertex), fs = pipeline.program(Program::Fragment);
                const auto vs = pipeline.program(Program::PatchVertex), hull = pipeline.program(Program::Hull);
                const bool inspect = inspect_opcodes && !winding && partition == pow2;
                for (const auto& program : {domain, fs, vs, hull})
                    check_program(program, inspect);
                check(vs.attributes.empty() && domain.attributes.empty(), "the domain stage fetches the attributes");
                const auto domain_data = pipeline.prepare(Program::RenderingVertex, bindings);
                const auto fs_data = pipeline.prepare(Program::Fragment, bindings);
                const auto vs_data = pipeline.prepare(Program::PatchVertex, bindings);
                const auto hull_data = pipeline.prepare(Program::Hull, hull_bindings);
                check((domain_data.buffer_mask & 6) == 6 && !domain_data.written_buffers, "attribute buffers");
                check(hull_data.buffer_mask & 1 << GFX_HULL_FACTORS && !hull_data.written_buffers, "factor buffer");
                // The translator's control::PUSH_FIELDS, in its order; the last word it reads ends the block.
                const std::array<uint32_t, 6> hull_words{2, 48, std::bit_cast<uint32_t>(1.5f), 1, 1, 3};
                const auto told = std::span(hull_data.data).subspan(std::min<size_t>(hull_data.data.size(), GFX_PUSH_START));
                check(told.size() >= 5 && std::equal(told.begin(), told.begin() + std::min(told.size(), hull_words.size()),
                                                     hull_words.begin()), "the hull stage's six words");

                const auto dbo = resident(0x100000100000, domain, domain_data);
                const auto fbo = resident(0x100000900000, fs, fs_data);
                constexpr uint64_t buffer = 0x100002000000, constants = 0x100001800000;
                const auto words = pipeline.patch_constants(buffer);
                PatchStages stages{resident(0x100000500000, vs, vs_data), resident(0x100001100000, hull, hull_data),
                                   {constants, words.size() * 4}, buffer};
                const auto stream = pipeline.emit(Pass::Rendering, dbo, fbo, {}, &stages);
                const PacketStream pm4(stream, true);
                check(pipeline.validate(Pass::Rendering, dbo, fbo, {}, stream, &stages), "round-trip patch pipeline");
                check(pm4.qword(REG_A6XX_SP_VS_BASE) == stages.vertex.binary.iova &&
                      pm4.qword(REG_A6XX_SP_HS_BASE) == stages.hull.binary.iova &&
                      pm4.qword(REG_A6XX_SP_DS_BASE) == dbo.binary.iova &&
                      pm4.qword(REG_A6XX_SP_PS_BASE) == fbo.binary.iova, "each stage's binary");
                check(pm4.reg(REG_A6XX_SP_HS_INSTR_SIZE) == hull.instruction_units &&
                      pm4.reg(REG_A6XX_SP_DS_INSTR_SIZE) == domain.instruction_units, "hull and domain length");
                for (const auto config : {REG_A6XX_SP_VS_CONFIG, REG_A6XX_SP_HS_CONFIG, REG_A6XX_SP_DS_CONFIG})
                    check(pm4.reg(config) & A6XX_SP_VS_CONFIG_ENABLED, "enabled stage");
                check(!pm4.reg(REG_A6XX_SP_GS_CONFIG), "no geometry stage");

                check(pm4.qword(__PC_TESS_BASE<A8XX>({}).reg) == buffer && pm4.reg(PC_TF_BUFFER_SIZE(A8XX).reg) == 0x4040 &&
                      pm4.reg(PC_HS_BUFFER_SIZE(A8XX).reg) == 0x40000, "TU_TESS<A8XX>");
                check(pm4.reg(PC_HS_PARAM_0(A8XX).reg) == 1, "one output control point");
                const uint32_t spacing = partition == fractional_odd ? TESS_FRACTIONAL_ODD :
                                         partition == fractional_even ? TESS_FRACTIONAL_EVEN : TESS_EQUAL;
                const uint32_t ds_param = pm4.reg(PC_DS_PARAM(A8XX).reg);
                // Metal's clockwise is SPIR-V's VertexOrderCcw with an upper-left domain origin (an M5 Pro's front faces,
                // metalmatrix tess.winding), which Turnip programs as TESS_CW_TRIS (tess_output_upper_left).
                check(ds_param == PC_DS_PARAM(A8XX, .spacing = a6xx_tess_spacing(spacing),
                                              .output = winding ? TESS_CCW_TRIS : TESS_CW_TRIS).value,
                      "tessellation spacing and output winding");
                // Three outer and one inner float with the patch header word, or four and two.
                const uint32_t factor_stride = quad ? 28 : 20;
                check(patch->subdraw_size && patch->subdraw_size <= 0x4040 / factor_stride / 2, "half of the factor buffer");

                // ir3's hull and domain parameters: the parameter buffer behind the factors.
                const uint64_t params = buffer + 0x4040;
                size_t parameter_loads = 0;
                std::map<unsigned, unsigned> addressed; // state block -> loads that name the buffer
                for (const auto& [slot, at] : pm4.loads) {
                    const uint64_t address = pm4.words[at] | uint64_t(pm4.words[at + 1] & 0xffff) << 32;
                    if (address < constants || address >= constants + words.size() * 4)
                        continue;
                    const auto* load = words.data() + (address - constants) / 4;
                    ++parameter_loads;
                    if (slot.first == SB6_VS_SHADER)
                        check(load[0] == load[1] && load[0] && load[0] == 16 * pm4.reg(PC_HS_PARAM_1(A8XX).reg),
                              "one vertex per patch, in the local memory the patch gets");
                    else if (load + 8 <= words.data() + words.size())
                        addressed[slot.first] += load[4] == uint32_t(params) && load[5] == params >> 32 &&
                                                 load[6] == uint32_t(buffer) && load[7] == buffer >> 32;
                }
                check(parameter_loads >= 3, "parameters for the vertex, hull and domain stages");
                check(addressed[SB6_HS_SHADER] == 1 && addressed[SB6_DS_SHADER] == 1,
                      "the hull and domain stages know the parameters behind the factors");

                const auto domain_xyz = pm4.reg(REG_A6XX_VFD_CNTL_3);
                check((domain_xyz >> 16 & 0xff) != 0xfc && (domain_xyz >> 24 & 0xff) == (domain_xyz >> 16 & 0xff) + 1,
                      "the domain coordinate's registers");
                check(patch->system_values[1] == domain_xyz, "the fetch state carries the domain system values");

                const auto change = [&](uint32_t reg, std::string_view what) {
                    std::vector changed(stream.begin(), stream.end());
                    changed.at(pm4.registers.at(reg)) ^= 1;
                    check(!pipeline.validate(Pass::Rendering, dbo, fbo, {}, changed, &stages), what);
                    ++negatives;
                };
                for (const uint32_t reg : std::to_array<uint32_t>({__PC_TESS_BASE<A8XX>({}).reg, PC_TF_BUFFER_SIZE(A8XX).reg,
                         PC_HS_BUFFER_SIZE(A8XX).reg, PC_HS_PARAM_0(A8XX).reg, PC_HS_PARAM_1(A8XX).reg,
                         PC_DS_PARAM(A8XX).reg, REG_A6XX_SP_HS_CNTL_1, REG_A6XX_SP_HS_BASE, REG_A6XX_SP_DS_BASE,
                         REG_A6XX_VFD_CNTL_2, REG_A6XX_VFD_CNTL_3}))
                    change(reg, "reject tessellation state mutation");
                rejects("patch stages are required", [&] { pipeline.emit(Pass::Rendering, dbo, fbo); });
                rejects("patches cannot be binned", [&] { pipeline.emit(Pass::Binning, dbo, {}, {}, &stages); });
                auto bad = stages;
                bad.buffer += 4;
                rejects("tessellation buffer alignment", [&] { pipeline.emit(Pass::Rendering, dbo, fbo, {}, &bad); });
                bad = stages;
                bad.buffer = 0;
                rejects("missing tessellation buffer", [&] { pipeline.emit(Pass::Rendering, dbo, fbo, {}, &bad); });
                bad = stages;
                bad.buffer = dbo.binary.iova & ~uint64_t(31);
                rejects("tessellation buffer over a shader", [&] { pipeline.emit(Pass::Rendering, dbo, fbo, {}, &bad); });
                bad = stages;
                bad.constants.bytes -= 4;
                rejects("short patch constants", [&] { pipeline.emit(Pass::Rendering, dbo, fbo, {}, &bad); });
                bad = stages;
                bad.hull.data.bytes -= 4;
                rejects("short hull data", [&] { pipeline.emit(Pass::Rendering, dbo, fbo, {}, &bad); });
            }
        }
    }
    tess.partition_mode = tess.output_winding = 0;

    // The fragment function's primitive id arrives as a varying behind the tessellator.
    const auto primitive = DirectGraphicsPipeline::compile({library, "triangle_patch_vs"}, {library, "primid_fs"}, options);
    check(primitive.linkage(Pass::Rendering).fragment_components > 0, "primitive id varying");
    // A pipeline without a fragment function, and one whose state the pipeline does not state.
    check(!DirectGraphicsPipeline::compile({library, "quad_patch_vs"}, {}, options).has_fragment(), "depth-only patches");
    // A fragment function that reads [[primitive_id]] gets the patch's position, which the hull stage stores.
    const auto plain = DirectGraphicsPipeline::compile({library, "triangle_patch_vs"}, {library, "msaa_fs"}, options);
    const auto named = DirectGraphicsPipeline::compile({library, "triangle_patch_vs"}, {library, "primid_fs"}, options);
    check(!std::ranges::equal(plain.program(Program::Hull).binary, named.program(Program::Hull).binary),
          "the hull stage stores the patch's position for the fragment function");
    auto bad = options;
    bad.tessellation.partition_mode = 9;
    rejects("unknown partition mode", [&] {
        DirectGraphicsPipeline::compile({library, "quad_patch_vs"}, {library, "msaa_fs"}, bad); });
    bad = options;
    bad.tessellation.max_factor = 65;
    rejects("maximum factor above Metal's 64", [&] {
        DirectGraphicsPipeline::compile({library, "quad_patch_vs"}, {library, "msaa_fs"}, bad); });
    bad = options;
    bad.tessellation.attributes[2] = {};
    rejects("a patch attribute the descriptor lacks", [&] {
        DirectGraphicsPipeline::compile({library, "quad_patch_vs"}, {library, "msaa_fs"}, bad); });
    std::cout << "PASS patch pipelines\n";
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 4)
        return 2;
    try {
        std::cout << std::unitbuf;
        std::ifstream file(argv[1], std::ios::binary);
        check(file.good(), "read test metallib");
        const std::vector<uint8_t> library{std::istreambuf_iterator<char>(file), {}};
        check(library.size() > 4 && std::equal(library.begin(), library.begin() + 4, "MTLB"),
              "compiled Apple metallib input");
        std::ifstream global_file(argv[3], std::ios::binary);
        check(global_file.good(), "read global-loop AIR fixture");
        const std::vector<uint8_t> global{std::istreambuf_iterator<char>(global_file), {}};
        fixture(library, Scenario::Quad, "textured Y/CbCr quad", "quad_vs", "quad_fs");
        fixture(library, Scenario::Mesh, "instanced vertex-colored mesh", "mesh_vs", "mesh_fs");
        fixture(library, Scenario::GBuffer, "sparse MRT G-buffer and depth", "quad_vs", "gbuffer_fs");
        fixture(library, Scenario::Cutout, "alpha cutout", "quad_vs", "cutout_fs");
        fixture(library, Scenario::Transform, "constant-buffer transforms", "transform_vs", "transform_fs");
        fixture(library, Scenario::GlobalLoop, "read-only device-offset table loop", "quad_vs", "global_loop_fs", global);
        fixture(library, Scenario::GlobalAtomic, "atomic device-offset table loop", "quad_vs", "global_atomic_fs", global);
        fixture(library, Scenario::GlobalDynamicLoadStoreLoad, "loaded-pointer load/store/load", "quad_vs", "global_dynamic_lsl_fs", global);
        fixture(library, Scenario::GlobalDynamicStores, "three loaded-pointer stores", "quad_vs", "global_dynamic_stores_fs", global);
        fixture(library, Scenario::GlobalDynamicAtomic, "loaded-pointer atomic ordering", "quad_vs", "global_dynamic_atomic_fs", global);
        fixture(library, Scenario::GlobalDynamicVolatile, "loaded-pointer volatile ordering", "quad_vs", "global_dynamic_volatile_fs", global);
        // Coherent device accesses require VulkanMemoryModel, which the Direct profile does not expose;
        // their ordering is covered by the translator's coherent-profile tests.
        fixture(library, Scenario::GlobalAlias, "aliasing through two buffer arguments", "quad_vs", "global_alias_fs", global);
        fixture(library, Scenario::GlobalConditional, "conditional load in a zero-trip loop", "quad_vs", "global_conditional_fs", global);
        fixture(library, Scenario::Msaa, "4x MSAA per-sample fragment shader", "quad_vs", "msaa_fs");
        fixture(library, Scenario::Coverage, "4x MSAA pixel coverage", "quad_vs", "coverage_fs");
        fixture(library, Scenario::VertexTexture, "vertex displacement texture", "sampled_vs", "quad_fs");
        fixture(library, Scenario::VertexWrite, "vertex device-buffer store", "writes_vs", "coverage_fs");

        patches(library);

        std::ifstream raw(argv[2], std::ios::binary);
        const std::vector<uint8_t> air{std::istreambuf_iterator<char>(raw), {}};
        const auto raw_pair = DirectGraphicsPipeline::compile({air, "quad_vs"}, {library, "quad_fs"});
        check(!raw_pair.program(Program::BinningVertex).binary.empty(), "raw AIR plus metallib pair");

        // Fragment-less (depth/stencil-only) pipeline: compiles VS with a
        // Turnip-style noop_fs, enables FS bypass (fs_disable=1) on all three
        // render-control registers, forces EARLY_Z, and emits zero MRT outputs.
        {
            const Options depth_only{.color_formats = {70, 0, 0, 0, 0, 0, 0, 0}, .depth_format = 252, .samples = 1};
            const auto fl = DirectGraphicsPipeline::compile({library, "quad_vs"}, {}, depth_only);
            check(!fl.has_fragment(), "fragment-less pipeline reports has_fragment() == false");
            const auto vs = fl.program(Program::RenderingVertex);
            const auto bin = fl.program(Program::BinningVertex);
            const auto fs = fl.program(Program::Fragment);
            const bool inspect_opcodes = !std::getenv("PIANO_TEST_NO_DISASSEMBLY");
            check_program(vs, inspect_opcodes);
            check_program(bin, inspect_opcodes);
            check_program(fs, inspect_opcodes);
            check(fs.mrt_mask == 0 && !fs.discard && !fs.depth_export && !fs.per_sample,
                  "noop_fs has zero outputs and no fragment hazards");
            check(fl.linkage(Pass::Rendering).fragment_components == 0,
                  "fragment-less pipeline links zero fragment varyings");
            StageBindings bindings;
            bindings.buffers[0] = {0x4000000, 512};
            const auto vs_data = fl.prepare(Program::RenderingVertex, bindings);
            const auto fs_data = fl.prepare(Program::Fragment, bindings);
            check(fs_data.data.empty() && fs_data.descriptors.empty(), "noop_fs needs no UBO or descriptors");
            const auto vbo = resident(0x100000100000, vs, vs_data);
            const auto fbo = resident(0x100000900000, fs, fs_data);
            const auto render = fl.emit(Pass::Rendering, vbo, fbo, {.force_late_depth = true});
            const PacketStream pm4(render);
            check(fl.validate(Pass::Rendering, vbo, fbo, {.force_late_depth = true}, render),
                  "fragment-less rendering stream round-trip");
            check_shader(vs, pm4, vbo, false);
            check_shader(fs, pm4, fbo, true);
            check(pm4.reg(REG_A6XX_RB_PS_OUTPUT_MASK) == 0 && pm4.reg(REG_A6XX_SP_PS_OUTPUT_MASK) == 0,
                  "fragment-less pipeline masks all PS outputs");
            check(pm4.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL) == A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(A6XX_EARLY_Z),
                  "FS bypass forces EARLY_Z even with force_late_depth");
            // Gen8 RB_RENDER_CNTL, GRAS_SU_RENDER_CNTL, and SP_RENDER_CNTL must match binning's fs_disable.
            const auto bin_data = fl.prepare(Program::BinningVertex, bindings);
            const auto bbo = resident(0x100000500000, bin, bin_data);
            const auto binning = fl.emit(Pass::Binning, bbo);
            const PacketStream bin_pm4(binning);
            check(pm4.reg(rb_render_cntl) == bin_pm4.reg(rb_render_cntl) &&
                  pm4.reg(gras_render_cntl) == bin_pm4.reg(gras_render_cntl) &&
                  pm4.reg(sp_render_cntl) == bin_pm4.reg(sp_render_cntl),
                  "fragment-less rendering sets fs_disable across RB/GRAS/SP_RENDER_CNTL");
            const auto specialized = fl.specialize_variant({}, 1u);
            check(!specialized.has_fragment() && !specialized.program(Program::Fragment).binary.empty(),
                  "specialize_variant preserves fragment-less pipeline");
            std::cout << "PASS fragment-less depth/stencil-only (VS/BV/FS " << vs.instruction_units << '/'
                      << bin.instruction_units << '/' << fs.instruction_units << " instruction units)\n";
        }

        // Fragment [[primitive_id]]: lowered via BuiltIn PrimitiveId -> VARYING_SLOT_PRIMITIVE_ID
        // and delivered by A830 fixed-function PC/VFD/VPC passthrough without VS export or push constants.
        {
            const auto pid = DirectGraphicsPipeline::compile({library, "quad_vs"}, {library, "primid_fs"});
            const auto vs = pid.program(Program::RenderingVertex);
            const auto bin = pid.program(Program::BinningVertex);
            const auto fs = pid.program(Program::Fragment);
            const bool inspect_opcodes = !std::getenv("PIANO_TEST_NO_DISASSEMBLY");
            check_program(vs, inspect_opcodes);
            check_program(bin, inspect_opcodes);
            check_program(fs, inspect_opcodes);
            StageBindings bindings;
            const auto vs_data = pid.prepare(Program::RenderingVertex, bindings);
            const auto fs_data = pid.prepare(Program::Fragment, bindings);
            const auto vbo = resident(0x100000100000, vs, vs_data);
            const auto fbo = resident(0x100000900000, fs, fs_data);
            const auto render = pid.emit(Pass::Rendering, vbo, fbo);
            const PacketStream pm4(render);
            check(pid.validate(Pass::Rendering, vbo, fbo, {}, render), "fragment primitive_id round-trip");
            const auto& link = pid.linkage(Pass::Rendering);
            check_link(link, pm4);
            check(pm4.reg(REG_A6XX_VFD_CNTL_6) == A6XX_VFD_CNTL_6_PRIMID4PSEN,
                  "VFD_CNTL_6 enables primid4psen");
            check(pm4.reg(REG_A8XX_PC_PS_CNTL) == A8XX_PC_PS_CNTL_PRIMITIVEIDEN,
                  "PC_PS_CNTL enables primitiveiden");
            const uint32_t vpc_ps = pm4.reg(REG_A8XX_VPC_PS_CNTL);
            const uint32_t primid_loc = (vpc_ps >> 8) & 0xff;
            check(primid_loc < link.fragment_components && primid_loc != 0xff,
                  "VPC_PS_CNTL assigns valid non-0xff primidloc within fragment varyings");
            const uint32_t interp_mode = (link.interpolation[primid_loc / 16] >> ((primid_loc % 16) * 2)) & 3u;
            check(interp_mode == INTERP_FLAT, "VARYING_SLOT_PRIMITIVE_ID uses flat VPC interpolation");
            std::cout << "PASS fragment primitive_id passthrough (primidloc=" << primid_loc << ")\n";
        }

        rejects("wrong function stage", [&] { DirectGraphicsPipeline::compile(
            {library, "quad_fs"}, {library, "quad_vs"}); });
        rejects("missing entry", [&] { DirectGraphicsPipeline::compile(
            {library, "not_found"}, {library, "quad_fs"}); });
        rejects("half-specified fragment bytes without entry", [&] { DirectGraphicsPipeline::compile(
            {library, "quad_vs"}, {library, ""}); });
        rejects("half-specified fragment entry without bytes", [&] { DirectGraphicsPipeline::compile(
            {library, "quad_vs"}, {{}, "quad_fs"}); });
        rejects("fragment stage used as vertex without fragment", [&] { DirectGraphicsPipeline::compile(
            {library, "quad_fs"}, {}); });
        rejects("malformed library", [&] { DirectGraphicsPipeline::compile(
            {std::span(library).first(12), "quad_vs"}, {library, "quad_fs"}); });
        rejects("incompatible vertex and fragment varyings", [&] { DirectGraphicsPipeline::compile(
            {library, "mesh_vs"}, {library, "quad_fs"}); });
        rejects("unsupported raster sample count", [&] { DirectGraphicsPipeline::compile(
            {library, "quad_vs"}, {library, "quad_fs"}, {.samples = 3}); });
        std::cout << "9 pipelines, " << decoded << " ir3 programs disassembled, " << packets
                  << " PM4 packets, " << checks << " checks, " << negatives << " rejections\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
