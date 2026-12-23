/* SPDX-License-Identifier: MIT */
/* Host tests of the standalone Gen8 raster-operand PM4 builder. test_rop.sh
 * builds this file for arm64 and arm64e, plain and with
 * -fsanitize=address,undefined. `--registers` prints the register, field and
 * enum table for the Mesa XML cross-check (check_rop_xml.py).
 */
#include "DirectRopStatePm4.hpp"
#include "DirectClear.hpp"

#include "AdrenoPM4.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <source_location>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace piano::a830::rop;

uint64_t checks = 0;
uint64_t mutations = 0;

#define REQUIRE(test) \
    do { \
        ++checks; \
        if (!(test)) \
            throw std::runtime_error(std::string(__func__) + ": " #test); \
    } while (false)

template<class Got, class Want>
void same(Got got, Want want, const char* what)
{
    ++checks;
    if (!(got == want))
        throw std::runtime_error(std::string(what) + ": got " + std::to_string(uint64_t(got)) +
                                 " want " + std::to_string(uint64_t(want)));
}

// Float equality within a few units of the last place: the module computes
// in float, the expectation here in double.
void close_float(float got, double want, const char* what, double ulps = 4.0)
{
    ++checks;
    const double scale = std::max(std::abs(want), std::numeric_limits<double>::min());
    const double tolerance = scale * std::numeric_limits<float>::epsilon() * ulps;
    if (std::isnan(got) || std::abs(double(got) - want) > tolerance)
        throw std::runtime_error(std::string(what) + ": got " + std::to_string(got) + " want " +
                                 std::to_string(want));
}

void close(double got, double want, const char* what, double tolerance)
{
    ++checks;
    if (std::isnan(got) || std::abs(got - want) > tolerance)
        throw std::runtime_error(std::string(what) + ": got " + std::to_string(got) + " want " +
                                 std::to_string(want));
}

template<class Call>
std::string refusal(Call call, const std::source_location& where = std::source_location::current())
{
    try {
        call();
    } catch (const std::exception& e) {
        return e.what();
    }
    throw std::runtime_error("expected a refusal at line " + std::to_string(where.line()));
}

std::string refused_state(const RopState& state)
{
    return refusal([&] { (void)emit_rop_state(state); });
}

bool contains(const std::string& text, const char* needle)
{
    return text.find(needle) != std::string::npos;
}

uint32_t bits_of(uint32_t word, uint32_t low, uint32_t width)
{
    return (word >> low) & ((1u << width) - 1u);
}

float as_float(uint32_t bits) { return std::bit_cast<float>(bits); }
uint32_t as_bits(float value) { return std::bit_cast<uint32_t>(value); }

const float nan = std::numeric_limits<float>::quiet_NaN();
const float infinity = std::numeric_limits<float>::infinity();

// ---- Register layout -----------------------------------------------------
// Typed here from Mesa a6xx.xml at cecc0e96, apart from the module, so the
// tests read emitted fields without the module's decoder and check_rop_xml.py
// can compare the table with the XML. A row is one register or one field;
// `stride` advances the `[n]` of an array slot per index.
struct LayoutRow {
    const char* path;     // "RB_MRT[n].BLEND_CONTROL.RGB_SRC_FACTOR"
    const char* field;    // the last name of `path`, or nullptr for a whole register
    uint32_t address;
    uint32_t stride;
    uint8_t low;
    uint8_t width;        // 0 for a register the tests read whole
};

#define ROW(path, field, address, low, width) {path, field, address, 0, low, width}
#define AROW(path, field, address, stride, low, width) {path, field, address, stride, low, width}

const LayoutRow kLayout[] = {
    ROW("GRAS_SU_DEPTH_CNTL", nullptr, 0x8086, 0, 0),
    ROW("GRAS_SU_STENCIL_CNTL", nullptr, 0x8087, 0, 0),
    ROW("GRAS_SU_DEPTH_PLANE_CNTL.Z_MODE", "Z_MODE", 0x8089, 0, 2),
    ROW("GRAS_SU_POLY_OFFSET_SCALE", nullptr, 0x808a, 0, 0),
    ROW("GRAS_SU_POLY_OFFSET_OFFSET", nullptr, 0x808b, 0, 0),
    ROW("GRAS_SU_POLY_OFFSET_OFFSET_CLAMP", nullptr, 0x808c, 0, 0),
    ROW("GRAS_CL_CNTL.ZNEAR_CLIP_DISABLE", "ZNEAR_CLIP_DISABLE", 0x8200, 1, 1),
    ROW("GRAS_CL_CNTL.ZFAR_CLIP_DISABLE", "ZFAR_CLIP_DISABLE", 0x8200, 2, 1),
    ROW("GRAS_CL_CNTL.Z_CLAMP_ENABLE", "Z_CLAMP_ENABLE", 0x8200, 5, 1),
    ROW("GRAS_CL_CNTL.ZERO_GB_SCALE_Z", "ZERO_GB_SCALE_Z", 0x8200, 6, 1),
    ROW("GRAS_CL_CNTL.VP_CLIP_CODE_IGNORE", "VP_CLIP_CODE_IGNORE", 0x8200, 7, 1),
    ROW("GRAS_CL_GUARDBAND_CLIP_ADJ.HORZ", "HORZ", 0x8205, 0, 9),
    ROW("GRAS_CL_GUARDBAND_CLIP_ADJ.VERT", "VERT", 0x8205, 10, 9),
    ROW("GRAS_SU_CNTL.CULL_FRONT", "CULL_FRONT", 0x8209, 0, 1),
    ROW("GRAS_SU_CNTL.CULL_BACK", "CULL_BACK", 0x8209, 1, 1),
    ROW("GRAS_SU_CNTL.FRONT_CW", "FRONT_CW", 0x8209, 2, 1),
    ROW("GRAS_SU_CNTL.LINEHALFWIDTH", "LINEHALFWIDTH", 0x8209, 3, 8),
    ROW("GRAS_SU_CNTL.POLY_OFFSET", "POLY_OFFSET", 0x8209, 11, 1),
    ROW("GRAS_SU_CNTL.LINE_MODE", "LINE_MODE", 0x8209, 13, 1),
    ROW("GRAS_SU_POINT_MINMAX.MIN", "MIN", 0x820a, 0, 16),
    ROW("GRAS_SU_POINT_MINMAX.MAX", "MAX", 0x820a, 16, 16),
    ROW("GRAS_SU_POINT_SIZE", nullptr, 0x820b, 0, 0),
    ROW("GRAS_RAST_CNTL.MODE", "MODE", 0x8211, 0, 2),
    ROW("VPC_PS_RAST_CNTL.MODE", "MODE", 0x9306, 0, 2),
    ROW("VPC_RAST_CNTL.MODE", "MODE", 0x930e, 0, 2),
    ROW("PC_DGEN_RAST_CNTL.MODE", "MODE", 0x9812, 0, 2),
    ROW("GRAS_SC_RAS_MSAA_CNTL.SAMPLES", "SAMPLES", 0x8232, 0, 2),
    ROW("GRAS_SC_DEST_MSAA_CNTL.SAMPLES", "SAMPLES", 0x8233, 0, 2),
    ROW("GRAS_SC_DEST_MSAA_CNTL.MSAA_DISABLE", "MSAA_DISABLE", 0x8233, 2, 1),
    ROW("RB_RAS_MSAA_CNTL.SAMPLES", "SAMPLES", 0x8802, 0, 2),
    ROW("RB_DEST_MSAA_CNTL.SAMPLES", "SAMPLES", 0x8803, 0, 2),
    ROW("RB_DEST_MSAA_CNTL.MSAA_DISABLE", "MSAA_DISABLE", 0x8803, 2, 1),
    ROW("RB_PS_MRT_CNTL.MRT", "MRT", 0x880c, 0, 4),
    ROW("RB_BLEND_CONSTANT_RED_FP32", nullptr, 0x8860, 0, 0),
    ROW("RB_BLEND_CONSTANT_GREEN_FP32", nullptr, 0x8861, 0, 0),
    ROW("RB_BLEND_CONSTANT_BLUE_FP32", nullptr, 0x8862, 0, 0),
    ROW("RB_BLEND_CONSTANT_ALPHA_FP32", nullptr, 0x8863, 0, 0),
    ROW("RB_BLEND_CNTL.BLEND_READS_DEST", "BLEND_READS_DEST", 0x8865, 0, 8),
    ROW("RB_BLEND_CNTL.INDEPENDENT_BLEND", "INDEPENDENT_BLEND", 0x8865, 8, 1),
    ROW("RB_BLEND_CNTL.DUAL_COLOR_IN_ENABLE", "DUAL_COLOR_IN_ENABLE", 0x8865, 9, 1),
    ROW("RB_BLEND_CNTL.ALPHA_TO_COVERAGE", "ALPHA_TO_COVERAGE", 0x8865, 10, 1),
    ROW("RB_BLEND_CNTL.ALPHA_TO_ONE", "ALPHA_TO_ONE", 0x8865, 11, 1),
    ROW("RB_BLEND_CNTL.SAMPLE_MASK", "SAMPLE_MASK", 0x8865, 16, 16),
    ROW("RB_DEPTH_PLANE_CNTL.Z_MODE", "Z_MODE", 0x8870, 0, 2),
    ROW("RB_DEPTH_CNTL.Z_TEST_ENABLE", "Z_TEST_ENABLE", 0x8871, 0, 1),
    ROW("RB_DEPTH_CNTL.Z_WRITE_ENABLE", "Z_WRITE_ENABLE", 0x8871, 1, 1),
    ROW("RB_DEPTH_CNTL.ZFUNC", "ZFUNC", 0x8871, 2, 3),
    ROW("RB_DEPTH_CNTL.Z_CLAMP_ENABLE", "Z_CLAMP_ENABLE", 0x8871, 5, 1),
    ROW("RB_DEPTH_CNTL.Z_READ_ENABLE", "Z_READ_ENABLE", 0x8871, 6, 1),
    ROW("RB_DEPTH_CNTL.O_DEPTH_01_CLAMP_EN", "O_DEPTH_01_CLAMP_EN", 0x8871, 8, 1),
    ROW("RB_DEPTH_BOUND_MIN", nullptr, 0x8878, 0, 0),
    ROW("RB_DEPTH_BOUND_MAX", nullptr, 0x8879, 0, 0),
    ROW("RB_STENCIL_CNTL.STENCIL_ENABLE", "STENCIL_ENABLE", 0x8880, 0, 1),
    ROW("RB_STENCIL_CNTL.STENCIL_ENABLE_BF", "STENCIL_ENABLE_BF", 0x8880, 1, 1),
    ROW("RB_STENCIL_CNTL.STENCIL_READ", "STENCIL_READ", 0x8880, 2, 1),
    ROW("RB_STENCIL_CNTL.FUNC", "FUNC", 0x8880, 8, 3),
    ROW("RB_STENCIL_CNTL.FAIL", "FAIL", 0x8880, 11, 3),
    ROW("RB_STENCIL_CNTL.ZPASS", "ZPASS", 0x8880, 14, 3),
    ROW("RB_STENCIL_CNTL.ZFAIL", "ZFAIL", 0x8880, 17, 3),
    ROW("RB_STENCIL_CNTL.FUNC_BF", "FUNC_BF", 0x8880, 20, 3),
    ROW("RB_STENCIL_CNTL.FAIL_BF", "FAIL_BF", 0x8880, 23, 3),
    ROW("RB_STENCIL_CNTL.ZPASS_BF", "ZPASS_BF", 0x8880, 26, 3),
    ROW("RB_STENCIL_CNTL.ZFAIL_BF", "ZFAIL_BF", 0x8880, 29, 3),
    ROW("RB_STENCIL_REF_CNTL.REF", "REF", 0x8887, 0, 8),
    ROW("RB_STENCIL_REF_CNTL.BFREF", "BFREF", 0x8887, 8, 8),
    ROW("RB_STENCIL_MASK.MASK", "MASK", 0x8888, 0, 8),
    ROW("RB_STENCIL_MASK.BFMASK", "BFMASK", 0x8888, 8, 8),
    ROW("RB_STENCIL_WRITE_MASK.WRMASK", "WRMASK", 0x8889, 0, 8),
    ROW("RB_STENCIL_WRITE_MASK.BFWRMASK", "BFWRMASK", 0x8889, 8, 8),
    ROW("SP_BLEND_CNTL.ENABLE_BLEND", "ENABLE_BLEND", 0xa989, 0, 8),
    ROW("SP_BLEND_CNTL.INDEPENDENT_BLEND_EN", "INDEPENDENT_BLEND_EN", 0xa989, 8, 1),
    ROW("SP_BLEND_CNTL.DUAL_COLOR_IN_ENABLE", "DUAL_COLOR_IN_ENABLE", 0xa989, 9, 1),
    ROW("SP_BLEND_CNTL.ALPHA_TO_COVERAGE", "ALPHA_TO_COVERAGE", 0xa989, 10, 1),
    ROW("SP_BLEND_CNTL.ALPHA_TO_ONE", "ALPHA_TO_ONE", 0xa989, 11, 1),
    ROW("SP_PS_MRT_CNTL.MRT", "MRT", 0xa98d, 0, 4),
    AROW("GRAS_SC_SCREEN_SCISSOR[n].TL.X", "X", 0x8240, 2, 0, 16),
    AROW("GRAS_SC_SCREEN_SCISSOR[n].TL.Y", "Y", 0x8240, 2, 16, 16),
    AROW("GRAS_SC_SCREEN_SCISSOR[n].BR.X", "X", 0x8241, 2, 0, 16),
    AROW("GRAS_SC_SCREEN_SCISSOR[n].BR.Y", "Y", 0x8241, 2, 16, 16),
    AROW("GRAS_SC_VIEWPORT_SCISSOR[n].TL.X", "X", 0x8270, 2, 0, 16),
    AROW("GRAS_SC_VIEWPORT_SCISSOR[n].TL.Y", "Y", 0x8270, 2, 16, 16),
    AROW("GRAS_SC_VIEWPORT_SCISSOR[n].BR.X", "X", 0x8271, 2, 0, 16),
    AROW("GRAS_SC_VIEWPORT_SCISSOR[n].BR.Y", "Y", 0x8271, 2, 16, 16),
    AROW("GRAS_CL_VIEWPORT[n].XOFFSET", nullptr, 0x82d0, 6, 0, 0),
    AROW("GRAS_CL_VIEWPORT[n].XSCALE", nullptr, 0x82d1, 6, 0, 0),
    AROW("GRAS_CL_VIEWPORT[n].YOFFSET", nullptr, 0x82d2, 6, 0, 0),
    AROW("GRAS_CL_VIEWPORT[n].YSCALE", nullptr, 0x82d3, 6, 0, 0),
    AROW("GRAS_CL_VIEWPORT[n].ZOFFSET", nullptr, 0x82d4, 6, 0, 0),
    AROW("GRAS_CL_VIEWPORT[n].ZSCALE", nullptr, 0x82d5, 6, 0, 0),
    AROW("GRAS_CL_VIEWPORT_ZCLAMP[n].MIN", nullptr, 0x80c0, 2, 0, 0),
    AROW("GRAS_CL_VIEWPORT_ZCLAMP[n].MAX", nullptr, 0x80c1, 2, 0, 0),
    AROW("RB_VIEWPORT_ZCLAMP_MIN[n].REG", nullptr, 0x88b0, 1, 0, 0),
    AROW("RB_VIEWPORT_ZCLAMP_MAX[n].REG", nullptr, 0x88c0, 1, 0, 0),
    AROW("RB_MRT[n].CONTROL.COLOR_BLEND_EN", "COLOR_BLEND_EN", 0x8820, 8, 0, 1),
    AROW("RB_MRT[n].CONTROL.ALPHA_BLEND_EN", "ALPHA_BLEND_EN", 0x8820, 8, 1, 1),
    AROW("RB_MRT[n].CONTROL.COMPONENT_ENABLE", "COMPONENT_ENABLE", 0x8820, 8, 7, 4),
    AROW("RB_MRT[n].BLEND_CONTROL.RGB_SRC_FACTOR", "RGB_SRC_FACTOR", 0x8821, 8, 0, 5),
    AROW("RB_MRT[n].BLEND_CONTROL.RGB_BLEND_OPCODE", "RGB_BLEND_OPCODE", 0x8821, 8, 5, 3),
    AROW("RB_MRT[n].BLEND_CONTROL.RGB_DEST_FACTOR", "RGB_DEST_FACTOR", 0x8821, 8, 8, 5),
    AROW("RB_MRT[n].BLEND_CONTROL.ALPHA_SRC_FACTOR", "ALPHA_SRC_FACTOR", 0x8821, 8, 16, 5),
    AROW("RB_MRT[n].BLEND_CONTROL.ALPHA_BLEND_OPCODE", "ALPHA_BLEND_OPCODE", 0x8821, 8, 21, 3),
    AROW("RB_MRT[n].BLEND_CONTROL.ALPHA_DEST_FACTOR", "ALPHA_DEST_FACTOR", 0x8821, 8, 24, 5),
    AROW("SP_MRT_BLEND_CNTL[n].REG.COLOR_BLEND_EN", "COLOR_BLEND_EN", 0xaa04, 1, 0, 1),
    AROW("SP_MRT_BLEND_CNTL[n].REG.ALPHA_BLEND_EN", "ALPHA_BLEND_EN", 0xaa04, 1, 1, 1),
    AROW("SP_MRT_BLEND_CNTL[n].REG.COMPONENT_WRITE_MASK", "COMPONENT_WRITE_MASK", 0xaa04, 1, 7, 4),
};

struct Located {
    uint32_t address;
    uint32_t stride;
    uint32_t low;
    uint32_t width;
};

Located locate(const char* path)
{
    for (const LayoutRow& row : kLayout)
        if (std::strcmp(row.path, path) == 0)
            return {row.address, row.stride, row.low, row.width};
    throw std::runtime_error(std::string("no layout row for ") + path);
}

// An emitted stream with the kit's plan of it. `bits` reads a field through
// the layout table, so it never goes through the module's decoder.
struct Stream {
    std::vector<uint32_t> words;
    std::vector<AdrenoPM4Packet> plan;

    Stream(const RopState& state, uint32_t groups = kRopAllGroups) : words(emit_rop_state(state, groups))
    {
        plan.assign(words.size() + 1, AdrenoPM4Packet{});
        size_t count = 0;
        REQUIRE(AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count) ==
                AdrenoPM4Success);
        plan.resize(count);
    }
    uint32_t word(uint32_t address) const
    {
        for (const AdrenoPM4Packet& packet : plan) {
            REQUIRE(packet.type == 4);
            if (address >= packet.identifier && address - packet.identifier < packet.payload_words)
                return words[packet.header_word + 1 + address - packet.identifier];
        }
        throw std::runtime_error("register " + std::to_string(address) + " is not written");
    }
    uint32_t bits(const char* path, uint32_t index = 0) const
    {
        const Located at = locate(path);
        const uint32_t value = word(at.address + at.stride * index);
        return at.width ? bits_of(value, at.low, at.width) : value;
    }
    float real(const char* path, uint32_t index = 0) const
    {
        return as_float(bits(path, index));
    }
};

// Emits, runs the full validator and the module decoder on the stream, and
// checks that the kit and a plain walk see the same packets.
struct Checked {
    Stream stream;
    RopRegisters registers;
};

Checked checked(const RopState& state, uint32_t groups = kRopAllGroups)
{
    Checked out{Stream(state, groups), RopRegisters{}};
    std::string error = "unset";
    if (!validate_rop_stream(out.stream.words, state, groups, &error))
        throw std::runtime_error("validate_rop_stream: " + error);
    if (!decode_rop_stream(out.stream.words, out.registers, &error))
        throw std::runtime_error("decode_rop_stream: " + error);
    size_t at = 0;
    size_t packet = 0;
    while (at < out.stream.words.size()) {
        const uint32_t header = out.stream.words[at];
        const uint32_t count = header & 0x7f;
        REQUIRE(packet < out.stream.plan.size());
        same(out.stream.plan[packet].header_word, at, "kit header word");
        same(out.stream.plan[packet].payload_words, count, "kit payload words");
        same(out.stream.plan[packet].identifier, (header >> 8) & 0x3ffff, "kit register index");
        uint32_t rebuilt = 0;
        REQUIRE(AdrenoPM4Type4(out.stream.plan[packet].identifier, count, &rebuilt) ==
                AdrenoPM4Success);
        same(rebuilt, header, "kit rebuilt header");
        at += 1 + count;
        ++packet;
    }
    same(packet, out.stream.plan.size(), "kit packet count");
    return out;
}

// ---- Metal -> hardware, typed apart from the module ------------------------
uint32_t factor_code(BlendFactor factor)
{
    switch (factor) {
    case BlendFactor::Zero: return 0;
    case BlendFactor::One: return 1;
    case BlendFactor::SourceColor: return 4;
    case BlendFactor::OneMinusSourceColor: return 5;
    case BlendFactor::SourceAlpha: return 6;
    case BlendFactor::OneMinusSourceAlpha: return 7;
    case BlendFactor::DestinationColor: return 8;
    case BlendFactor::OneMinusDestinationColor: return 9;
    case BlendFactor::DestinationAlpha: return 10;
    case BlendFactor::OneMinusDestinationAlpha: return 11;
    case BlendFactor::SourceAlphaSaturated: return 16;
    case BlendFactor::BlendColor: return 12;
    case BlendFactor::OneMinusBlendColor: return 13;
    case BlendFactor::BlendAlpha: return 14;
    case BlendFactor::OneMinusBlendAlpha: return 15;
    case BlendFactor::Source1Color: return 20;
    case BlendFactor::OneMinusSource1Color: return 21;
    case BlendFactor::Source1Alpha: return 22;
    case BlendFactor::OneMinusSource1Alpha: return 23;
    }
    throw std::runtime_error("not a Metal blend factor");
}

// Metal's Subtract is source - destination, ReverseSubtract is destination - source.
uint32_t operation_code(BlendOperation operation)
{
    switch (operation) {
    case BlendOperation::Add: return 0;
    case BlendOperation::Subtract: return 1;
    case BlendOperation::ReverseSubtract: return 2;
    case BlendOperation::Min: return 3;
    case BlendOperation::Max: return 4;
    }
    throw std::runtime_error("not a Metal blend operation");
}

const BlendFactor kAllFactors[] = {
    BlendFactor::Zero, BlendFactor::One, BlendFactor::SourceColor, BlendFactor::OneMinusSourceColor,
    BlendFactor::SourceAlpha, BlendFactor::OneMinusSourceAlpha, BlendFactor::DestinationColor,
    BlendFactor::OneMinusDestinationColor, BlendFactor::DestinationAlpha,
    BlendFactor::OneMinusDestinationAlpha, BlendFactor::SourceAlphaSaturated, BlendFactor::BlendColor,
    BlendFactor::OneMinusBlendColor, BlendFactor::BlendAlpha, BlendFactor::OneMinusBlendAlpha,
    BlendFactor::Source1Color, BlendFactor::OneMinusSource1Color, BlendFactor::Source1Alpha,
    BlendFactor::OneMinusSource1Alpha};
// Every factor but SourceAlphaSaturated, which is a source RGB factor only.
const BlendFactor kOperandFactors[] = {
    BlendFactor::Zero, BlendFactor::One, BlendFactor::SourceColor, BlendFactor::OneMinusSourceColor,
    BlendFactor::SourceAlpha, BlendFactor::OneMinusSourceAlpha, BlendFactor::DestinationColor,
    BlendFactor::OneMinusDestinationColor, BlendFactor::DestinationAlpha,
    BlendFactor::OneMinusDestinationAlpha, BlendFactor::BlendColor, BlendFactor::OneMinusBlendColor,
    BlendFactor::BlendAlpha, BlendFactor::OneMinusBlendAlpha, BlendFactor::Source1Color,
    BlendFactor::OneMinusSource1Color, BlendFactor::Source1Alpha,
    BlendFactor::OneMinusSource1Alpha};
const BlendOperation kAllOperations[] = {BlendOperation::Add, BlendOperation::Subtract,
                                         BlendOperation::ReverseSubtract, BlendOperation::Min,
                                         BlendOperation::Max};

// ---- States ---------------------------------------------------------------
RopState plain_state()
{
    RopState s;
    s.framebuffer_width = 1920;
    s.framebuffer_height = 1080;
    s.viewport = Viewport{0.0, 0.0, 1920.0, 1080.0, 0.0, 1.0};
    s.scissor = ScissorRect{0, 0, 1920, 1080};
    s.color_formats = {PixelFormat::BGRA8Unorm, PixelFormat::RGBA16Float, PixelFormat::R8Unorm,
                       PixelFormat::RGBA8Uint, PixelFormat::Invalid, PixelFormat::Invalid,
                       PixelFormat::Invalid, PixelFormat::Invalid};
    s.color_attachment_count = 4;
    s.depth_stencil_format = PixelFormat::Depth32Float_Stencil8;
    DepthStencilState& d = s.depth_stencil;
    d.depth_compare_function = CompareFunction::Less;
    d.depth_write_enabled = true;
    d.has_front_face_stencil = true;
    d.has_back_face_stencil = true;
    d.front_face_stencil = StencilDescriptor{CompareFunction::LessEqual, StencilOperation::Keep,
                                             StencilOperation::IncrementClamp,
                                             StencilOperation::Replace, 0xf0, 0x0f};
    d.back_face_stencil = StencilDescriptor{CompareFunction::Greater, StencilOperation::Invert,
                                            StencilOperation::DecrementWrap,
                                            StencilOperation::Keep, 0x3c, 0xc3};
    s.stencil_reference = 0x5a;
    s.back_stencil_reference = 0xa5;
    BlendState& b = s.blend;
    b.attachments[0] = BlendAttachment{true, BlendOperation::Add, BlendOperation::Add,
                                       BlendFactor::SourceAlpha, BlendFactor::OneMinusSourceAlpha,
                                       BlendFactor::One, BlendFactor::Zero, 0xf};
    b.attachments[1] = BlendAttachment{true, BlendOperation::ReverseSubtract, BlendOperation::Min,
                                       BlendFactor::OneMinusDestinationColor, BlendFactor::BlendColor,
                                       BlendFactor::BlendAlpha, BlendFactor::OneMinusSourceAlpha, 0x3};
    b.attachments[3].blending_enabled = true;    // integer target: bypassed
    b.attachments[3].write_mask = 0x5;
    b.blend_color = {0.25f, 0.5f, 0.75f, 1.0f};
    // A plain opaque pass: the fragment stage kills nothing and writes no depth.
    s.shader = ShaderHazards{false, false, false, false};
    return s;
}

// The same pass without its depth-stencil attachment and with one colour target.
RopState color_only_state()
{
    RopState s = plain_state();
    s.depth_stencil_format = PixelFormat::Invalid;
    s.color_formats = {PixelFormat::BGRA8Unorm, PixelFormat::Invalid, PixelFormat::Invalid,
                       PixelFormat::Invalid, PixelFormat::Invalid, PixelFormat::Invalid,
                       PixelFormat::Invalid, PixelFormat::Invalid};
    s.color_attachment_count = 1;
    return s;
}

bool dual_factor(BlendFactor factor)
{
    return factor >= BlendFactor::Source1Color && factor <= BlendFactor::OneMinusSource1Alpha;
}

// ---- Metal math, written from the Metal definitions ------------------------
template<class Value>
bool metal_compare(CompareFunction function, Value incoming, Value stored)
{
    switch (function) {
    case CompareFunction::Never: return false;
    case CompareFunction::Less: return incoming < stored;
    case CompareFunction::Equal: return incoming == stored;
    case CompareFunction::LessEqual: return incoming <= stored;
    case CompareFunction::Greater: return incoming > stored;
    case CompareFunction::NotEqual: return incoming != stored;
    case CompareFunction::GreaterEqual: return incoming >= stored;
    case CompareFunction::Always: return true;
    }
    return false;
}

uint8_t metal_stencil(StencilOperation operation, uint8_t value, uint8_t reference)
{
    switch (operation) {
    case StencilOperation::Keep: return value;
    case StencilOperation::Zero: return 0;
    case StencilOperation::Replace: return reference;
    case StencilOperation::IncrementClamp: return uint8_t(std::min(unsigned(value) + 1, 255u));
    case StencilOperation::DecrementClamp: return uint8_t(value ? value - 1 : 0);
    case StencilOperation::Invert: return uint8_t(255 - value);
    case StencilOperation::IncrementWrap: return uint8_t((value + 1) % 256);
    case StencilOperation::DecrementWrap: return uint8_t((value + 255) % 256);
    }
    return value;
}

using Float4 = std::array<float, 4>;

Float4 metal_factor(BlendFactor factor, const Float4& source, const Float4& source1,
                    const Float4& destination, const Float4& blend_color)
{
    const auto minus = [](const Float4& c) {
        return Float4{1.0f - c[0], 1.0f - c[1], 1.0f - c[2], 1.0f - c[3]};
    };
    const auto alpha = [](const Float4& c) {
        return Float4{c[3], c[3], c[3], c[3]};
    };
    switch (factor) {
    case BlendFactor::Zero: return Float4{0.0f, 0.0f, 0.0f, 0.0f};
    case BlendFactor::One: return Float4{1.0f, 1.0f, 1.0f, 1.0f};
    case BlendFactor::SourceColor: return source;
    case BlendFactor::OneMinusSourceColor: return minus(source);
    case BlendFactor::SourceAlpha: return alpha(source);
    case BlendFactor::OneMinusSourceAlpha: return minus(alpha(source));
    case BlendFactor::DestinationColor: return destination;
    case BlendFactor::OneMinusDestinationColor: return minus(destination);
    case BlendFactor::DestinationAlpha: return alpha(destination);
    case BlendFactor::OneMinusDestinationAlpha: return minus(alpha(destination));
    case BlendFactor::SourceAlphaSaturated: {
        const float f = std::min(source[3], 1.0f - destination[3]);
        return Float4{f, f, f, 1.0f};
    }
    case BlendFactor::BlendColor: return blend_color;
    case BlendFactor::OneMinusBlendColor: return minus(blend_color);
    case BlendFactor::BlendAlpha: return alpha(blend_color);
    case BlendFactor::OneMinusBlendAlpha: return minus(alpha(blend_color));
    case BlendFactor::Source1Color: return source1;
    case BlendFactor::OneMinusSource1Color: return minus(source1);
    case BlendFactor::Source1Alpha: return alpha(source1);
    case BlendFactor::OneMinusSource1Alpha: return minus(alpha(source1));
    }
    return Float4{0.0f, 0.0f, 0.0f, 0.0f};
}

// Min and Max take the operands unscaled.
float metal_blend_value(BlendOperation operation, float source, float destination)
{
    switch (operation) {
    case BlendOperation::Add: return source + destination;
    case BlendOperation::Subtract: return source - destination;
    case BlendOperation::ReverseSubtract: return destination - source;
    case BlendOperation::Min: return std::min(source, destination);
    case BlendOperation::Max: return std::max(source, destination);
    }
    return 0.0f;
}

float metal_operand(BlendOperation operation, float value, float factor)
{
    return operation == BlendOperation::Min || operation == BlendOperation::Max ? value
                                                                                : value * factor;
}

Float4 metal_blend(const BlendAttachment& attachment, Float4 source, const Float4& source1,
                   const Float4& destination, const Float4& blend_color)
{
    Float4 out = source;
    if (!attachment.blending_enabled)
        return out;
    const Float4 scale = metal_factor(attachment.source_rgb_blend_factor, source, source1,
                                      destination, blend_color);
    const Float4 factor = metal_factor(attachment.destination_rgb_blend_factor, source, source1,
                                       destination, blend_color);
    for (uint32_t c = 0; c < 3; ++c)
        out[c] = metal_blend_value(attachment.rgb_blend_operation,
                                   metal_operand(attachment.rgb_blend_operation, source[c], scale[c]),
                                   metal_operand(attachment.rgb_blend_operation, destination[c],
                                                 factor[c]));
    const float scale_a = metal_factor(attachment.source_alpha_blend_factor, source, source1,
                                       destination, blend_color)[3];
    const float factor_a = metal_factor(attachment.destination_alpha_blend_factor, source, source1,
                                        destination, blend_color)[3];
    out[3] = metal_blend_value(attachment.alpha_blend_operation,
                               metal_operand(attachment.alpha_blend_operation, source[3], scale_a),
                               metal_operand(attachment.alpha_blend_operation, destination[3],
                                             factor_a));
    return out;
}

float metal_srgb_encode(float linear)
{
    return linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
}

float metal_srgb_decode(float code)
{
    return code <= 0.04045f ? code / 12.92f : std::pow((code + 0.055f) / 1.055f, 2.4f);
}

float metal_unorm(float value, uint32_t codes)
{
    return std::round(std::clamp(value, 0.0f, 1.0f) * float(codes)) / float(codes);
}

// What a color format stores for a linear value.
float metal_stored(float value, PixelFormat format, uint32_t component)
{
    switch (format) {
    case PixelFormat::R16Float:
    case PixelFormat::RG16Float:
    case PixelFormat::RGBA16Float: {
        const _Float16 half = _Float16(value);
        return float(half);
    }
    case PixelFormat::R32Float:
    case PixelFormat::RG32Float:
    case PixelFormat::RGBA32Float:
        return value;
    case PixelFormat::RGBA8Unorm_sRGB:
    case PixelFormat::BGRA8Unorm_sRGB: {
        const float encoded = metal_srgb_encode(std::clamp(value, 0.0f, 1.0f));
        return metal_srgb_decode(metal_unorm(encoded, 255));
    }
    case PixelFormat::BGR10A2Unorm:
        return metal_unorm(value, component == 3 ? 3u : 1023u);
    default:
        return metal_unorm(value, 255);
    }
}

uint32_t metal_components(PixelFormat format)
{
    switch (format) {
    case PixelFormat::R8Unorm:
    case PixelFormat::R8Uint:
    case PixelFormat::R8Sint:
    case PixelFormat::R16Float:
    case PixelFormat::R32Float:
        return 1;
    case PixelFormat::RG8Unorm:
    case PixelFormat::RG8Uint:
    case PixelFormat::RG8Sint:
    case PixelFormat::RG16Float:
    case PixelFormat::RG32Float:
        return 2;
    default:
        return 4;
    }
}

// A fragment at a clip position, w = 1.
SimPoint clip_point(double x, double y, double z)
{
    return SimPoint{x, y, z, 1.0};
}

SimPixel start_pixel()
{
    SimPixel pixel;
    pixel.depth = 0.5f;
    pixel.stencil = 0x20;
    pixel.color = {0.2f, 0.4f, 0.6f, 0.8f};
    return pixel;
}

// A colour target with a depth-stencil attachment.
const SimTarget kDepthPass{PixelFormat::BGRA8Unorm, PixelFormat::Depth32Float_Stencil8};

// ---- Tests ---------------------------------------------------------------
void test_stream_layout()
{
    const RopState s = plain_state();
    const Checked c = checked(s);
    same(c.stream.words.size(), 113u, "stream dwords");
    same(c.stream.plan.size(), 40u, "stream packets");
    struct Group {
        uint32_t bit;
        size_t dwords;
    };
    const Group groups[] = {{kRopRasterizer, 25}, {kRopViewport, 19}, {kRopScissor, 3},
                            {kRopDepthStencil, 18}, {kRopStencilReference, 2}, {kRopBlend, 41},
                            {kRopBlendColor, 5}};
    size_t at = 0;
    std::vector<uint32_t> joined;
    for (const Group& group : groups) {
        const Checked alone = checked(s, group.bit);
        same(alone.stream.words.size(), group.dwords, "group dwords");
        REQUIRE(std::equal(alone.stream.words.begin(), alone.stream.words.end(),
                           c.stream.words.begin() + at));
        joined.insert(joined.end(), alone.stream.words.begin(), alone.stream.words.end());
        at += group.dwords;
    }
    REQUIRE(joined == c.stream.words);
    // Every header carries odd parity over its count and its register index.
    for (const AdrenoPM4Packet& packet : c.stream.plan) {
        const uint32_t header = c.stream.words[packet.header_word];
        REQUIRE(((std::popcount(header & 0x7fu) + ((header >> 7) & 1u)) & 1u) == 1u);
        REQUIRE(((std::popcount((header >> 8) & 0x3ffffu) + ((header >> 27) & 1u)) & 1u) == 1u);
        REQUIRE((header & 0x50000000u) == 0x40000000u);
    }
    // Hand-reckoned headers of the first packet of each group: each parity
    // bit completes an odd population of its field.
    same(c.stream.words[0], 0x48820901u, "GRAS_SU_CNTL header");
    same(c.stream.words[25], 0x4082d086u, "GRAS_CL_VIEWPORT header");
    same(c.stream.words[44], 0x40824002u, "GRAS_SC_SCREEN_SCISSOR header");
    same(c.stream.words[47], 0x48887101u, "RB_DEPTH_CNTL header");
    same(c.stream.words[65], 0x48888701u, "RB_STENCIL_REF_CNTL header");
    same(c.stream.words[93], 0x40a98901u, "SP_BLEND_CNTL header");
    same(c.stream.words[108], 0x48886004u, "RB_BLEND_CONSTANT_RED header");
}

void test_group_selection()
{
    const RopState s = plain_state();
    // Every subset of the seven groups is a prefix-free concatenation in
    // RopGroup order and validates alone.
    const Checked all = checked(s);
    const size_t offsets[] = {0, 25, 44, 47, 65, 67, 108, 113};
    const uint32_t bits[] = {kRopRasterizer, kRopViewport, kRopScissor, kRopDepthStencil,
                             kRopStencilReference, kRopBlend, kRopBlendColor};
    for (uint32_t mask = 0; mask < 128; ++mask) {
        const Stream stream(s, mask);
        std::vector<uint32_t> expected;
        for (uint32_t i = 0; i < 7; ++i)
            if (mask & bits[i])
                expected.insert(expected.end(), all.stream.words.begin() + offsets[i],
                                all.stream.words.begin() + offsets[i + 1]);
        REQUIRE(stream.words == expected);
        std::string error = "unset";
        if (!validate_rop_stream(stream.words, s, mask, &error))
            throw std::runtime_error("subset " + std::to_string(mask) + ": " + error);
        RopRegisters registers;
        REQUIRE(decode_rop_stream(stream.words, registers, &error));
        // The empty stream decodes to the all-zero image.
        if (mask == 0)
            REQUIRE(stream.words.empty());
    }
    // A dynamic stencil reference or blend color alone is the common re-emit.
    const Checked reference = checked(s, kRopStencilReference);
    same(reference.stream.bits("RB_STENCIL_REF_CNTL.REF"), 0x5au, "front reference");
    same(reference.stream.bits("RB_STENCIL_REF_CNTL.BFREF"), 0xa5u, "back reference");
    const Checked color = checked(s, kRopBlendColor);
    REQUIRE(color.stream.real("RB_BLEND_CONSTANT_GREEN_FP32") == 0.5f);
    REQUIRE(contains(refusal([&] { (void)emit_rop_state(s, kRopAllGroups | (1u << 7)); }),
                     "group bit"));
    REQUIRE(contains(refusal([&] { (void)emit_rop_state(s, 0x80000000u); }), "group bit"));
    REQUIRE(emit_rop_state(s, 0).empty());
}

// fd_calc_guardband (freedreno_guardband.h): 3.6 floating point, rounded
// down, transcribed apart from the module.
uint32_t turnip_guardband(float offset, float scale)
{
    const float low = float((-32768.0 - offset) / std::abs(double(scale)));
    const float high = float((32767.0 - offset) / std::abs(double(scale)));
    const float adjust = std::min(-low, high);
    if (adjust < 1.0f || std::isinf(adjust))
        return 0x1ff;
    int exponent = 0;
    const float mantissa = std::frexp(adjust, &exponent);
    if (exponent <= 0 || exponent > 8)
        return 0x1ff;
    return uint32_t(((exponent - 1) << 6) | (unsigned(std::trunc(mantissa * 128.0f)) - 64));
}

// The viewport registers follow from Metal's viewport through the documented
// float pipeline: x = originX, y = originY + height, height negated.
void check_viewport_registers(const Viewport& v)
{
    RopState s = plain_state();
    s.viewport = v;
    const Checked c = checked(s, kRopViewport | kRopRasterizer);
    const float vx = float(v.origin_x);
    const float vy = float(v.origin_y + v.height);
    const float vw = float(v.width);
    const float vh = float(-v.height);
    close_float(c.stream.real("GRAS_CL_VIEWPORT[n].XSCALE"), vw / 2.0f, "xscale");
    close_float(c.stream.real("GRAS_CL_VIEWPORT[n].XOFFSET"), vx + vw / 2.0f, "xoffset");
    close_float(c.stream.real("GRAS_CL_VIEWPORT[n].YSCALE"), vh / 2.0f, "yscale");
    close_float(c.stream.real("GRAS_CL_VIEWPORT[n].YOFFSET"), vy + vh / 2.0f, "yoffset");
    close_float(c.stream.real("GRAS_CL_VIEWPORT[n].ZOFFSET"), float(v.znear), "zoffset");
    close_float(c.stream.real("GRAS_CL_VIEWPORT[n].ZSCALE"), float(v.zfar) - float(v.znear), "zscale");
    REQUIRE(c.stream.real("GRAS_CL_VIEWPORT[n].ZOFFSET") >= 0.0f);
    same(c.stream.bits("GRAS_CL_VIEWPORT[n].ZSCALE"), as_bits(float(v.zfar) - float(v.znear)),
         "zscale bits");
    same(c.stream.bits("GRAS_CL_VIEWPORT_ZCLAMP[n].MIN"), as_bits(float(v.znear)), "zclamp min bits");
    same(c.stream.bits("GRAS_CL_VIEWPORT_ZCLAMP[n].MAX"), as_bits(float(v.zfar)), "zclamp max bits");
    same(c.stream.bits("RB_VIEWPORT_ZCLAMP_MIN[n].REG"), as_bits(float(v.znear)), "RB zclamp min bits");
    same(c.stream.bits("RB_VIEWPORT_ZCLAMP_MAX[n].REG"), as_bits(float(v.zfar)), "RB zclamp max bits");
    same(c.stream.bits("GRAS_CL_CNTL.ZNEAR_CLIP_DISABLE"),
         uint32_t(s.rasterizer.depth_clip_mode == DepthClipMode::Clamp), "near clip disabled");
    same(c.stream.bits("GRAS_CL_CNTL.ZFAR_CLIP_DISABLE"),
         uint32_t(s.rasterizer.depth_clip_mode == DepthClipMode::Clamp), "far clip disabled");
    // The module's image agrees with the words read through the layout.
    close_float(c.registers.x_scale, vw / 2.0f, "decoded xscale");
    close_float(c.registers.y_offset, vy + vh / 2.0f, "decoded yoffset");
    same(c.registers.z_clamp_min, float(v.znear), "decoded z clamp min");
    same(c.registers.z_clamp_max, float(v.zfar), "decoded z clamp max");
    // The guardband is Turnip's, in 3.6 bits.
    same(c.stream.bits("GRAS_CL_GUARDBAND_CLIP_ADJ.HORZ"),
         turnip_guardband(vx + vw / 2.0f, vw / 2.0f), "horizontal guardband");
    same(c.stream.bits("GRAS_CL_GUARDBAND_CLIP_ADJ.VERT"),
         turnip_guardband(vy + vh / 2.0f, vh / 2.0f), "vertical guardband");
}

void test_viewport_registers()
{
    // Hand-reckoned guardbands: (0, 0, 2, 2) saturates both fields to 0x1ff,
    // (0, 0, 16384, 16384) gives 95 | 95 << 10, and the 1920 x 1080 viewport
    // gives 322 | 375 << 10.
    RopState s = plain_state();
    s.viewport = Viewport{0.0, 0.0, 2.0, 2.0, 0.0, 1.0};
    same(checked(s, kRopViewport).stream.word(0x8205), 0x7fdffu, "guardband of a 2 x 2 viewport");
    s.viewport = Viewport{0.0, 0.0, 16384.0, 16384.0, 0.0, 1.0};
    same(checked(s, kRopViewport).stream.word(0x8205), 0x17c5fu,
         "guardband of a 16384 x 16384 viewport");
    s.viewport = Viewport{0.0, 0.0, 1920.0, 1080.0, 0.0, 1.0};
    same(checked(s, kRopViewport).stream.word(0x8205), 0x5dd42u,
         "guardband of a 1920 x 1080 viewport");
    const Viewport cases[] = {
        Viewport{0.0, 0.0, 1920.0, 1080.0, 0.0, 1.0},
        Viewport{100.5, 50.25, 300.5, 200.75, 0.0, 1.0},
        Viewport{-100.0, -50.0, 500.0, 400.0, 0.1, 0.9},
        Viewport{10.0, 20.0, 0.0, 100.0, 0.0, 1.0},
        Viewport{10.0, 20.0, 100.0, 0.0, 0.0, 1.0},
        Viewport{0.0, 0.0, 16384.0, 16384.0, 0.0, 1.0},
        Viewport{16383.0, 16383.0, 1.0, 1.0, 0.0, 1.0},
        Viewport{-32768.0, 0.0, 16384.0, 1.0, 0.0, 1.0},
        Viewport{0.0, 0.0, 1.0, 1.0, 1.0, 1.0},
        Viewport{0.0, 0.0, 7.0, 3.0, 0.25, 0.75},
        // OpenGL's frames: the whole render area and a part of it, through a negative height.
        Viewport{0.0, 1080.0, 1920.0, -1080.0, 0.0, 1.0},
        Viewport{100.5, 250.75, 300.5, -200.75, 0.0, 1.0},
        Viewport{-100.0, -50.0, 500.0, -400.0, 0.1, 0.9},
        Viewport{0.0, 8.0, 8.0, -8.0, 0.0, 1.0},
        Viewport{10.0, 20.0, -100.0, 50.0, 0.0, 1.0},
        Viewport{10.0, 20.0, 0.0, -100.0, 0.0, 1.0},
    };
    for (const Viewport& v : cases) {
        check_viewport_registers(v);
        s = plain_state();
        s.viewport = v;
        s.rasterizer.depth_clip_mode = DepthClipMode::Clamp;
        (void)checked(s, kRopViewport);
    }
}

// The simulator's viewport transform is Metal's: pixel x = originX + (x + 1)
// width / 2, pixel y = originY + (1 - y) height / 2, depth = znear + z (zfar - znear).
void test_viewport_mapping()
{
    uint32_t seed = 0x9e3779b9u;
    const auto next = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return double(seed) / 4294967296.0;
    };
    const double spans[] = {1.0, 37.0, 1920.0, 16384.0};
    const double weights[] = {1.0, 2.5, 0.125};
    for (uint32_t step = 0; step < 6000; ++step) {
        RopState s = plain_state();
        Viewport& v = s.viewport;
        v.width = next() * spans[step % 4];
        v.height = next() * spans[(step + 1) % 4];
        v.origin_x = -32768.0 + next() * (32767.0 - 16384.0 + 32768.0);
        v.origin_y = -32768.0 + next() * (32767.0 - 16384.0 + 32768.0);
        v.znear = next();
        v.zfar = v.znear + (1.0 - v.znear) * next();
        const Checked c = checked(s);
        // The registers are floats, so the tolerance grows with the magnitudes.
        const double tolerance_x = 2e-6 * (1.0 + std::abs(v.origin_x) + v.width);
        const double tolerance_y = 2e-6 * (1.0 + std::abs(v.origin_y) + v.height);
        // The eight corners of clip space land on the viewport rectangle.
        for (uint32_t corner = 0; corner < 8; ++corner) {
            const double x = (corner & 1) ? 1.0 : -1.0;
            const double y = (corner & 2) ? 1.0 : -1.0;
            const double z = (corner & 4) ? 1.0 : 0.0;
            SimFragment fragment;
            fragment.position = clip_point(x, y, z);
            const SimOutcome outcome = simulate_rop_pixel(c.registers, SimTarget{}, 0, fragment,
                                                          start_pixel());
            close(outcome.window[0], v.origin_x + (x + 1.0) * v.width / 2.0, "corner x",
                  tolerance_x);
            close(outcome.window[1], v.origin_y + (1.0 - y) * v.height / 2.0, "corner y",
                  tolerance_y);
            close(outcome.window[2], v.znear + z * (v.zfar - v.znear), "corner z", 1e-6);
        }
        // A random position, with and without a perspective divide.
        for (double weight : weights) {
            const double x = next() * 2.0 - 1.0;
            const double y = next() * 2.0 - 1.0;
            const double z = next();
            SimFragment fragment;
            fragment.position = SimPoint{x * weight, y * weight, z * weight, weight};
            const SimOutcome outcome = simulate_rop_pixel(c.registers, SimTarget{}, 0, fragment,
                                                          start_pixel());
            close(outcome.window[0], v.origin_x + (x + 1.0) * v.width / 2.0, "window x",
                  tolerance_x);
            close(outcome.window[1], v.origin_y + (1.0 - y) * v.height / 2.0, "window y",
                  tolerance_y);
            close(outcome.window[2], v.znear + z * (v.zfar - v.znear), "window z", 1e-6);
            // The viewport scissor is the whole pixels the viewport covers,
            // cut to the render area; the screen scissor is that cut again.
            const int64_t left = std::max<int64_t>(int64_t(float(v.origin_x)), 0);
            const int64_t top = std::max<int64_t>(int64_t(float(v.origin_y + v.height) + float(-v.height)), 0);
            const int64_t right = std::max<int64_t>(int64_t(std::ceilf(float(v.origin_x) + float(v.width))), 1);
            const int64_t bottom = std::max<int64_t>(int64_t(std::ceilf(float(v.origin_y + v.height))), 1);
            const int64_t pixel_x = int64_t(std::floor(outcome.window[0]));
            const int64_t pixel_y = int64_t(std::floor(outcome.window[1]));
            const bool inside_viewport = v.width > 0.0 && v.height > 0.0 && pixel_x >= left &&
                                         pixel_x < std::min<int64_t>(right, 1920) && pixel_y >= top &&
                                         pixel_y < std::min<int64_t>(bottom, 1080);
            same(outcome.in_viewport, inside_viewport, "viewport scissor");
            same(outcome.in_scissor, inside_viewport, "screen scissor");
        }
    }
}

// The screen scissor is Metal's rectangle cut to the viewport's pixels and to
// the render area; an empty cut is Turnip's empty scissor (1, 1, 0, 0).
void test_scissor_clamping()
{
    struct Case {
        Viewport viewport;
        ScissorRect scissor;
        uint32_t left, top, right, bottom;     // inclusive, as emitted
    };
    const Viewport full = Viewport{0.0, 0.0, 1920.0, 1080.0, 0.0, 1.0};
    const Case cases[] = {
        {full, ScissorRect{0, 0, 1920, 1080}, 0, 0, 1919, 1079},
        {full, ScissorRect{10, 20, 100, 50}, 10, 20, 109, 69},
        {full, ScissorRect{1919, 1079, 500, 500}, 1919, 1079, 1919, 1079},
        {full, ScissorRect{-50, -50, 100, 100}, 0, 0, 49, 49},
        {full, ScissorRect{10, 10, 0, 50}, 1, 1, 0, 0},
        {full, ScissorRect{10, 10, 50, 0}, 1, 1, 0, 0},
        {Viewport{100.0, 100.0, 200.0, 200.0, 0.0, 1.0}, ScissorRect{0, 0, 50, 50}, 1, 1, 0, 0},
        {Viewport{10.0, 10.0, 0.0, 50.0, 0.0, 1.0}, ScissorRect{0, 0, 1920, 1080}, 1, 1, 0, 0},
        {Viewport{10.5, 20.25, 100.5, 50.75, 0.0, 1.0}, ScissorRect{0, 0, 1920, 1080}, 10, 20, 110, 70},
        {Viewport{-100.0, -100.0, 500.0, 500.0, 0.0, 1.0}, ScissorRect{0, 0, 1920, 1080}, 0, 0, 399, 399},
        {Viewport{0.0, 0.0, 100.0, 100.0, 0.0, 1.0}, ScissorRect{200, 200, 50, 50}, 1, 1, 0, 0},
        {full, ScissorRect{100, 100, 100, 100}, 100, 100, 199, 199},
        // The same rectangles through a backwards (GL's) and a mirrored viewport.
        {Viewport{0.0, 1080.0, 1920.0, -1080.0, 0.0, 1.0}, ScissorRect{0, 0, 1920, 1080}, 0, 0, 1919, 1079},
        {Viewport{100.0, 300.0, 200.0, -200.0, 0.0, 1.0}, ScissorRect{0, 0, 1920, 1080}, 100, 100, 299, 299},
        {Viewport{300.0, 100.0, -200.0, 200.0, 0.0, 1.0}, ScissorRect{0, 0, 1920, 1080}, 100, 100, 299, 299},
        {Viewport{10.5, 20.25, 100.5, -50.75, 0.0, 1.0}, ScissorRect{0, 0, 1920, 1080}, 10, 0, 110, 20},
        {Viewport{100.0, 300.0, 200.0, -200.0, 0.0, 1.0}, ScissorRect{150, 150, 200, 200}, 150, 150, 299, 299},
    };
    for (const Case& item : cases) {
        RopState s = plain_state();
        s.viewport = item.viewport;
        s.scissor = item.scissor;
        const Checked c = checked(s, kRopViewport | kRopScissor);
        same(c.stream.bits("GRAS_SC_SCREEN_SCISSOR[n].TL.X"), item.left, "scissor left");
        same(c.stream.bits("GRAS_SC_SCREEN_SCISSOR[n].TL.Y"), item.top, "scissor top");
        same(c.stream.bits("GRAS_SC_SCREEN_SCISSOR[n].BR.X"), item.right, "scissor right");
        same(c.stream.bits("GRAS_SC_SCREEN_SCISSOR[n].BR.Y"), item.bottom, "scissor bottom");
        REQUIRE((c.stream.bits("GRAS_SC_SCREEN_SCISSOR[n].TL.X") & 0xc000u) == 0);
        // The viewport scissor is the whole pixels the viewport covers.
        const Viewport& v = item.viewport;
        if (v.width > 0.0 && v.height > 0.0) {
            const int64_t left = std::max<int64_t>(int64_t(float(v.origin_x)), 0);
            const int64_t top = std::max<int64_t>(int64_t(float(v.origin_y + v.height) + float(-v.height)), 0);
            const int64_t right = std::max<int64_t>(int64_t(std::ceilf(float(v.origin_x) + float(v.width))), 1);
            const int64_t bottom = std::max<int64_t>(int64_t(std::ceilf(float(v.origin_y + v.height))), 1);
            same(c.registers.viewport_scissor.left, uint16_t(left), "viewport scissor left");
            same(c.registers.viewport_scissor.top, uint16_t(top), "viewport scissor top");
            same(c.registers.viewport_scissor.right, uint16_t(std::min<int64_t>(right, 1920) - 1),
                 "viewport scissor right");
            same(c.registers.viewport_scissor.bottom, uint16_t(std::min<int64_t>(bottom, 1080) - 1),
                 "viewport scissor bottom");
        }
        // The simulator keeps exactly the pixels inside the emitted rectangle.
        const bool empty = item.left > item.right || item.top > item.bottom;
        const double inverse_width = v.width > 0.0 ? 1.0 / v.width : 0.0;
        const double inverse_height = v.height > 0.0 ? 1.0 / v.height : 0.0;
        const auto probe = [&](double x, double y) {
            // A clip position that lands on the pixel centre of (x, y).
            SimFragment fragment;
            fragment.position = SimPoint{((x + 0.5) - v.origin_x) * inverse_width * 2.0 - 1.0,
                                         1.0 - ((y + 0.5) - v.origin_y) * inverse_height * 2.0, 0.5,
                                         1.0};
            return simulate_rop_pixel(c.registers, SimTarget{}, 0, fragment, start_pixel());
        };
        if (!empty && v.width > 0.0 && v.height > 0.0) {
            REQUIRE(probe(item.left, item.top).in_scissor);
            REQUIRE(probe(item.right, item.bottom).in_scissor);
            if (item.left > 0)
                REQUIRE(!probe(item.left - 1, item.top).in_scissor);
            if (item.right < 1919)
                REQUIRE(!probe(item.right + 1, item.top).in_scissor);
            if (item.top > 0)
                REQUIRE(!probe(item.left, item.top - 1).in_scissor);
            if (item.bottom < 1079)
                REQUIRE(!probe(item.left, item.bottom + 1).in_scissor);
        } else {
            REQUIRE(!probe(5, 5).in_scissor);
            REQUIRE(!probe(960, 540).in_scissor);
        }
    }
    // A scissor past the representable range is refused, never truncated.
    RopState s = plain_state();
    s.scissor = ScissorRect{0, 0, 1920, 1080};
    s.scissor.width = -1;
    REQUIRE(contains(refused_state(s), "scissor width is negative"));
    s.scissor = ScissorRect{0, 0, 1920, -1};
    REQUIRE(contains(refused_state(s), "scissor height is negative"));
}

// Every depth compare function, with and without the write, on both depth
// formats, read from the registers and run through the simulator.
void test_depth_compare()
{
    const CompareFunction functions[] = {
        CompareFunction::Never, CompareFunction::Less, CompareFunction::Equal,
        CompareFunction::LessEqual, CompareFunction::Greater, CompareFunction::NotEqual,
        CompareFunction::GreaterEqual, CompareFunction::Always};
    const float depths[] = {0.25f, 0.5f, 0.75f};
    for (PixelFormat format : {PixelFormat::Depth32Float, PixelFormat::Depth16Unorm}) {
        for (CompareFunction function : functions) {
            for (bool write : {false, true}) {
                RopState s = plain_state();
                s.depth_stencil_format = format;
                s.depth_stencil.depth_compare_function = function;
                s.depth_stencil.depth_write_enabled = write;
                s.depth_stencil.has_front_face_stencil = false;
                s.depth_stencil.has_back_face_stencil = false;
                const Checked c = checked(s);
                same(c.stream.bits("RB_DEPTH_CNTL.Z_TEST_ENABLE"), 1u, "depth test enable");
                same(c.stream.bits("RB_DEPTH_CNTL.Z_WRITE_ENABLE"), uint32_t(write), "depth write enable");
                same(c.stream.bits("RB_DEPTH_CNTL.ZFUNC"), uint32_t(function), "depth function");
                const bool reads = function != CompareFunction::Never && function != CompareFunction::Always;
                same(c.stream.bits("RB_DEPTH_CNTL.Z_READ_ENABLE"), uint32_t(reads), "depth read enable");
                same(c.stream.bits("RB_DEPTH_CNTL.Z_CLAMP_ENABLE"), 1u, "depth clamp enable");
                same(c.stream.bits("RB_DEPTH_CNTL.O_DEPTH_01_CLAMP_EN"), 1u, "shader depth clamp");
                same(bits_of(c.stream.word(0x8871), 7, 1), 0u, "depth bounds test stays off");
                same(c.stream.word(0x8086), 1u, "GRAS depth test enable");
                same(c.registers.z_compare, HwCompare(uint32_t(function)), "decoded depth function");
                for (float stored : depths) {
                    for (float incoming : depths) {
                        // The stored value is already in the attachment's precision.
                        const float kept = format == PixelFormat::Depth16Unorm
                                               ? metal_unorm(stored, 65535)
                                               : stored;
                        SimPixel pixel = start_pixel();
                        pixel.depth = kept;
                        SimFragment fragment;
                        fragment.position = clip_point(0.0, 0.0, double(incoming));
                        const SimOutcome outcome = simulate_rop_pixel(
                            c.registers, SimTarget{PixelFormat::BGRA8Unorm, format}, 0, fragment,
                            pixel);
                        const bool expected = metal_compare(function, incoming, stored);
                        const float written = format == PixelFormat::Depth16Unorm
                                                  ? metal_unorm(incoming, 65535)
                                                  : incoming;
                        same(outcome.depth_test, expected, "depth test result");
                        same(outcome.depth_written, expected && write, "depth write");
                        same(outcome.pixel.depth, expected && write ? written : kept, "stored depth");
                        same(outcome.color_written, expected, "color follows the depth test");
                    }
                }
            }
        }
    }
    // Without a depth attachment there is no depth test and no depth write.
    RopState s = plain_state();
    s.depth_stencil_format = PixelFormat::Invalid;
    const Checked c = checked(s);
    same(c.stream.bits("RB_DEPTH_CNTL.Z_TEST_ENABLE"), 0u, "no attachment: no test");
    same(c.stream.bits("RB_DEPTH_CNTL.Z_WRITE_ENABLE"), 0u, "no attachment: no write");
    same(c.stream.word(0x8086), 0u, "no attachment: GRAS off");
    // Stencil on a stencil-only attachment always takes the late plane.
    RopState stencil_only = plain_state();
    stencil_only.depth_stencil_format = PixelFormat::Stencil8;
    const Checked late = checked(stencil_only);
    same(late.registers.depth_mode, HwDepthMode::LateZ, "stencil-only takes late Z");
    same(late.stream.bits("RB_DEPTH_CNTL.Z_TEST_ENABLE"), 0u, "stencil-only: no depth test");
    REQUIRE(late.registers.stencil);
}

// Every stencil operation lands in its own field: the three operations of a
// face are three different values, and the back face three others.
void test_stencil_registers()
{
    for (uint32_t i = 0; i < 8; ++i) {
        RopState s = plain_state();
        s.depth_stencil.front_face_stencil = StencilDescriptor{
            CompareFunction(i), StencilOperation(i), StencilOperation((i + 1) % 8),
            StencilOperation((i + 2) % 8), 0xa5, 0x5a};
        s.depth_stencil.back_face_stencil = StencilDescriptor{
            CompareFunction(7 - i), StencilOperation((i + 3) % 8), StencilOperation((i + 4) % 8),
            StencilOperation((i + 5) % 8), 0x3c, 0xc3};
        s.stencil_reference = 0x11;
        s.back_stencil_reference = 0x22;
        const Checked c = checked(s, kRopDepthStencil | kRopStencilReference);
        same(c.stream.bits("RB_STENCIL_CNTL.STENCIL_ENABLE"), 1u, "stencil enable");
        same(c.stream.bits("RB_STENCIL_CNTL.STENCIL_ENABLE_BF"), 1u, "back stencil enable");
        same(c.stream.bits("RB_STENCIL_CNTL.STENCIL_READ"), 1u, "stencil read");
        same(c.stream.bits("RB_STENCIL_CNTL.FUNC"), i, "front compare");
        same(c.stream.bits("RB_STENCIL_CNTL.FAIL"), i, "front stencil fail");
        same(c.stream.bits("RB_STENCIL_CNTL.ZFAIL"), (i + 1) % 8, "front depth fail");
        same(c.stream.bits("RB_STENCIL_CNTL.ZPASS"), (i + 2) % 8, "front depth pass");
        same(c.stream.bits("RB_STENCIL_CNTL.FUNC_BF"), 7 - i, "back compare");
        same(c.stream.bits("RB_STENCIL_CNTL.FAIL_BF"), (i + 3) % 8, "back stencil fail");
        same(c.stream.bits("RB_STENCIL_CNTL.ZFAIL_BF"), (i + 4) % 8, "back depth fail");
        same(c.stream.bits("RB_STENCIL_CNTL.ZPASS_BF"), (i + 5) % 8, "back depth pass");
        same(c.stream.word(0x8087), 1u, "GRAS stencil enable");
        same(c.stream.bits("RB_STENCIL_MASK.MASK"), 0xa5u, "front read mask");
        same(c.stream.bits("RB_STENCIL_MASK.BFMASK"), 0x3cu, "back read mask");
        same(c.stream.bits("RB_STENCIL_WRITE_MASK.WRMASK"), 0x5au, "front write mask");
        same(c.stream.bits("RB_STENCIL_WRITE_MASK.BFWRMASK"), 0xc3u, "back write mask");
        same(c.stream.bits("RB_STENCIL_REF_CNTL.REF"), 0x11u, "front reference");
        same(c.stream.bits("RB_STENCIL_REF_CNTL.BFREF"), 0x22u, "back reference");
        same(c.registers.stencil_front.compare, HwCompare(i), "decoded front compare");
        same(c.registers.stencil_front.stencil_fail, HwStencilOp(i), "decoded front stencil fail");
        same(c.registers.stencil_front.depth_fail, HwStencilOp((i + 1) % 8), "decoded front depth fail");
        same(c.registers.stencil_front.depth_pass, HwStencilOp((i + 2) % 8), "decoded front depth pass");
        same(c.registers.stencil_back_face.compare, HwCompare(7 - i), "decoded back compare");
        same(c.registers.stencil_back_face.stencil_fail, HwStencilOp((i + 3) % 8), "decoded back fail");
        same(c.registers.stencil_back_face.depth_fail, HwStencilOp((i + 4) % 8), "decoded back depth fail");
        same(c.registers.stencil_back_face.depth_pass, HwStencilOp((i + 5) % 8), "decoded back depth pass");
        same(c.registers.stencil_reference, 0x11, "decoded front reference");
        same(c.registers.stencil_back_reference, 0x22, "decoded back reference");
        same(c.registers.stencil_back_write_mask, 0xc3, "decoded back write mask");
    }
}

// Every stencil operation on each of its three paths, for both faces, with
// the write mask applied: the compare is Equal against the reference, so the
// test passes exactly for the reference value.
void test_stencil_pixels()
{
    const uint8_t values[] = {0, 1, 0x7f, 0xfe, 0xff};
    const uint8_t write_masks[] = {0xff, 0x0f, 0xf0, 0x00};
    for (uint32_t op = 0; op < 8; ++op) {
        for (int path = 0; path < 3; ++path) {
            for (bool back : {false, true}) {
                for (uint8_t value : values) {
                    for (uint8_t write_mask : write_masks) {
                        RopState s = plain_state();
                        const uint8_t reference = back ? 0x7f : 0x01;
                        StencilDescriptor& face = back ? s.depth_stencil.back_face_stencil
                                                       : s.depth_stencil.front_face_stencil;
                        if (back)
                            s.back_stencil_reference = reference;
                        else
                            s.stencil_reference = reference;
                        StencilOperation operations[3];     // stencil fail, depth fail, depth pass
                        for (uint32_t k = 0, other = 0; k < 3; ++k)
                            operations[k] = int(k) == path ? StencilOperation(op)
                                                           : StencilOperation((op + 1 + other++ * 4) % 8);
                        face = StencilDescriptor{CompareFunction::Equal, operations[0], operations[1],
                                                 operations[2], 0xff, write_mask};
                        s.depth_stencil.depth_compare_function =
                            path == 1 ? CompareFunction::Never : CompareFunction::Always;
                        const Checked c = checked(s);
                        SimPixel pixel = start_pixel();
                        pixel.stencil = value;
                        SimFragment fragment;
                        fragment.front_facing = !back;
                        fragment.position = clip_point(0.0, 0.0, 0.5);
                        const SimOutcome outcome = simulate_rop_pixel(
                            c.registers, kDepthPass,
                            0, fragment, pixel);
                        const bool stencil_passes = value == reference;
                        same(outcome.stencil_test, stencil_passes, "stencil test");
                        same(outcome.depth_test, path != 1, "depth test");
                        const StencilOperation applied =
                            !stencil_passes ? operations[0]
                                            : path == 1 ? operations[1] : operations[2];
                        const uint8_t expected = uint8_t(
                            (value & uint8_t(~write_mask)) |
                            (metal_stencil(applied, value, reference) & write_mask));
                        same(outcome.pixel.stencil, expected, "stencil update");
                        same(outcome.color_written, stencil_passes && path != 1,
                             "color follows both tests");
                        same(outcome.depth_written, stencil_passes && path != 1,
                             "depth follows both tests");
                    }
                }
            }
        }
    }
    // The compare sees both values through the read mask.
    for (uint8_t read_mask : {uint8_t(0x0f), uint8_t(0xf0), uint8_t(0x3c)}) {
        for (uint8_t value : {uint8_t(0x3c), uint8_t(0x34), uint8_t(0x30), uint8_t(0x0c)}) {
            RopState s = plain_state();
            s.stencil_reference = 0x3c;
            s.depth_stencil.depth_compare_function = CompareFunction::Always;
            s.depth_stencil.front_face_stencil = StencilDescriptor{
                CompareFunction::Equal, StencilOperation::Keep, StencilOperation::Keep,
                StencilOperation::Replace, read_mask, 0xff};
            const Checked c = checked(s);
            SimPixel pixel = start_pixel();
            pixel.stencil = value;
            SimFragment fragment;
            fragment.position = clip_point(0.0, 0.0, 0.5);
            const SimOutcome outcome = simulate_rop_pixel(
                c.registers, kDepthPass, 0,
                fragment, pixel);
            const bool passes = (0x3c & read_mask) == (value & read_mask);
            same(outcome.stencil_test, passes, "masked compare");
            same(outcome.pixel.stencil, uint8_t(passes ? 0x3c : value), "replace writes the reference");
        }
    }
    // A face without a descriptor gets a test that always passes and writes nothing.
    RopState s = plain_state();
    s.depth_stencil.has_back_face_stencil = false;
    s.depth_stencil.depth_compare_function = CompareFunction::Always;
    s.depth_stencil.front_face_stencil = StencilDescriptor{
        CompareFunction::Always, StencilOperation::Keep, StencilOperation::Keep,
        StencilOperation::Replace, 0xff, 0xff};
    const Checked c = checked(s);
    same(c.stream.bits("RB_STENCIL_CNTL.ZFAIL_BF"), uint32_t(HwStencilOp::Keep), "idle back depth fail");
    same(c.stream.bits("RB_STENCIL_CNTL.ZPASS_BF"), uint32_t(HwStencilOp::Keep), "idle back depth pass");
    same(c.stream.bits("RB_STENCIL_CNTL.FAIL_BF"), uint32_t(HwStencilOp::Keep), "idle back stencil fail");
    same(c.stream.bits("RB_STENCIL_CNTL.FUNC_BF"), uint32_t(HwCompare::Always), "idle back compare");
    same(c.stream.bits("RB_STENCIL_WRITE_MASK.BFWRMASK"), 0u, "idle back write mask");
    same(c.stream.bits("RB_STENCIL_MASK.BFMASK"), 0u, "idle back read mask");
    for (bool front : {true, false}) {
        SimPixel pixel = start_pixel();
        SimFragment fragment;
        fragment.front_facing = front;
        fragment.position = clip_point(0.0, 0.0, 0.5);
        const SimOutcome outcome = simulate_rop_pixel(
            c.registers, kDepthPass, 0,
            fragment, pixel);
        REQUIRE(outcome.stencil_test);
        same(outcome.pixel.stencil, uint8_t(front ? 0x5a : 0x20), "only the described face writes");
    }
}

// The depth plane follows Turnip's selection from what the fragment stage does.
void test_depth_plane()
{
    const auto mode_of = [](const RopState& s) { return checked(s).registers.depth_mode; };
    const RopState base = plain_state();
    RopState clean = base;                    // depth test and write, no stencil
    clean.depth_stencil.has_front_face_stencil = false;
    clean.depth_stencil.has_back_face_stencil = false;
    same(mode_of(clean), HwDepthMode::EarlyZ, "nothing to undo: early Z");

    RopState s = clean;
    s.shader.kills_fragments = true;
    same(mode_of(s), HwDepthMode::EarlyZLateZ, "discard with a depth write");
    s.shader.per_sample_shading = true;
    same(mode_of(s), HwDepthMode::LateZ, "per-sample shading needs the late plane alone");
    s = clean;
    s.shader.writes_depth = true;
    same(mode_of(s), HwDepthMode::EarlyZLateZ, "a shader depth output is tested late");
    s.depth_stencil.depth_write_enabled = false;
    same(mode_of(s), HwDepthMode::EarlyZLateZ, "a shader depth output is tested late without a write");
    s = clean;
    s.blend.alpha_to_coverage = true;
    same(mode_of(s), HwDepthMode::EarlyZLateZ, "alpha-to-coverage behaves like a discard");
    s = clean;
    s.shader.reads_depth_stencil = true;
    same(mode_of(s), HwDepthMode::EarlyZLateZ, "a depth-stencil input attachment");
    s = clean;
    s.depth_stencil.depth_write_enabled = false;
    s.shader.kills_fragments = true;
    same(mode_of(s), HwDepthMode::EarlyZ, "nothing written: a discard harms nothing");

    s = base;
    s.shader.kills_fragments = true;
    same(mode_of(s), HwDepthMode::LateZ, "a stencil write on depth failure needs the late plane");
    s.depth_stencil.front_face_stencil.stencil_failure_operation = StencilOperation::Keep;
    s.depth_stencil.front_face_stencil.depth_failure_operation = StencilOperation::Keep;
    s.depth_stencil.back_face_stencil.stencil_failure_operation = StencilOperation::Keep;
    s.depth_stencil.back_face_stencil.depth_failure_operation = StencilOperation::Keep;
    same(mode_of(s), HwDepthMode::EarlyZLateZ, "depth and stencil writes on pass: early and late Z");

    s = base;
    s.depth_stencil_format = PixelFormat::Stencil8;
    same(mode_of(s), HwDepthMode::LateZ, "a stencil-only attachment takes the late plane");
    s.shader.disable_fs = true;
    same(mode_of(s), HwDepthMode::EarlyZ, "FS bypass requires early Z even on stencil-only");
    s.shader.kills_fragments = true;
    REQUIRE(contains(refused_state(s), "FS bypass is unsafe"));
    s = base;
    s.depth_stencil_format = PixelFormat::Invalid;
    same(mode_of(s), HwDepthMode::EarlyZ, "no depth or stencil attachment: early Z");

    s = base;
    s.rasterizer.depth_plane = DepthPlaneMode::ForceEarlyZ;
    same(mode_of(s), HwDepthMode::EarlyZ, "forced early Z on a safe state");
    s.shader.kills_fragments = true;
    REQUIRE(contains(refused_state(s), "early depth plane is unsafe"));
    s.rasterizer.depth_plane = DepthPlaneMode(3);
    REQUIRE(contains(refused_state(s), "depth plane mode"));
    s.rasterizer.depth_plane = DepthPlaneMode::ForceLateZ;
    same(mode_of(s), HwDepthMode::LateZ, "forced late Z");
}

void test_rasterizer()
{
    const CullMode culls[] = {CullMode::None, CullMode::Front, CullMode::Back};
    const Winding windings[] = {Winding::Clockwise, Winding::CounterClockwise};
    const TriangleFillMode fills[] = {TriangleFillMode::Fill, TriangleFillMode::Lines};
    for (CullMode cull : culls) {
        for (Winding winding : windings) {
            for (TriangleFillMode fill : fills) {
                for (DepthClipMode clip : {DepthClipMode::Clip, DepthClipMode::Clamp}) {
                    RopState s = plain_state();
                    s.rasterizer.cull_mode = cull;
                    s.rasterizer.front_face_winding = winding;
                    s.rasterizer.triangle_fill_mode = fill;
                    s.rasterizer.depth_clip_mode = clip;
                    const Checked c = checked(s, kRopRasterizer | kRopViewport);
                    const uint32_t control = uint32_t(cull == CullMode::Front) |
                                             uint32_t(cull == CullMode::Back) << 1 |
                                             uint32_t(winding == Winding::Clockwise) << 2 |
                                             1u << 3 | 1u << 13;
                    same(c.stream.word(0x8209), control, "GRAS_SU_CNTL");
                    same(c.stream.word(0x8200), clip == DepthClipMode::Clip ? 0xe0u : 0xe6u,
                         "GRAS_CL_CNTL");
                    for (uint32_t address : {0x8211u, 0x9306u, 0x930eu})
                        same(c.stream.word(address), fill == TriangleFillMode::Fill ? 3u : 2u,
                             "polygon mode");
                    same(c.stream.word(0x9812), 2u, "PC degenerate raster mode");
                    same(c.registers.cull_front, cull == CullMode::Front, "decoded front cull");
                    same(c.registers.cull_back, cull == CullMode::Back, "decoded back cull");
                    same(c.registers.front_cw, winding == Winding::Clockwise, "decoded winding");
                    same(c.registers.near_clip_disabled, clip == DepthClipMode::Clamp, "near clip");
                    same(c.registers.far_clip_disabled, clip == DepthClipMode::Clamp, "far clip");
                    same(c.registers.polygon_mode,
                         fill == TriangleFillMode::Fill ? HwPolygonMode::Triangles
                                                        : HwPolygonMode::Lines, "decoded fill");
                    // Facing: top-left, top-right, bottom-left is clockwise on
                    // the framebuffer whatever the viewport's y flip does.
                    const auto at = [](double x, double y) {
                        return SimPoint{(x + 0.5) / 1920.0 * 2.0 - 1.0,
                                        1.0 - (y + 0.5) / 1080.0 * 2.0, 0.0, 1.0};
                    };
                    const bool front_is = winding == Winding::Clockwise;
                    const SimPoint clockwise[3] = {at(100, 100), at(500, 100), at(100, 500)};
                    const SimPoint counter[3] = {at(100, 100), at(100, 500), at(500, 100)};
                    SimTriangle triangle = simulate_rop_triangle(c.registers, {clockwise[0], clockwise[1], clockwise[2]});
                    same(triangle.front_facing, front_is, "a clockwise triangle");
                    same(triangle.culled, front_is ? cull == CullMode::Front : cull == CullMode::Back,
                         "culling a clockwise triangle");
                    REQUIRE(!triangle.degenerate);
                    triangle = simulate_rop_triangle(c.registers, {counter[0], counter[1], counter[2]});
                    same(triangle.front_facing, !front_is, "a counter-clockwise triangle");
                    same(triangle.culled, !front_is ? cull == CullMode::Front : cull == CullMode::Back,
                         "culling a counter-clockwise triangle");
                    const SimPoint point = at(10, 10);
                    triangle = simulate_rop_triangle(c.registers, {point, point, at(50, 50)});
                    REQUIRE(triangle.degenerate);
                    REQUIRE(!triangle.culled);
                }
            }
        }
    }
    // Depth bias: Metal's three values go to the three registers verbatim.
    RopState s = plain_state();
    s.rasterizer.depth_bias_enabled = true;
    s.rasterizer.depth_bias = -0.02f;
    s.rasterizer.slope_scale = 1.5f;
    s.rasterizer.clamp = 0.01f;
    Checked c = checked(s, kRopRasterizer);
    same(c.stream.bits("GRAS_SU_CNTL.POLY_OFFSET"), 1u, "bias enabled");
    same(c.stream.bits("GRAS_SU_POLY_OFFSET_SCALE"), as_bits(1.5f), "slope scale");
    same(c.stream.bits("GRAS_SU_POLY_OFFSET_OFFSET"), as_bits(-0.02f), "depth bias");
    same(c.stream.bits("GRAS_SU_POLY_OFFSET_OFFSET_CLAMP"), as_bits(0.01f), "bias clamp");
    s.rasterizer.depth_bias_enabled = false;    // a line draw keeps the values and drops the enable
    c = checked(s, kRopRasterizer);
    same(c.stream.bits("GRAS_SU_CNTL.POLY_OFFSET"), 0u, "bias disabled");
    same(c.stream.bits("GRAS_SU_POLY_OFFSET_SCALE"), as_bits(1.5f), "slope scale kept");
}

// Points: the rasterizer group carries Turnip's point clamp and size in the
// binning pass's group set and the rendering pass's, and a point covers the
// square of its clamped size, cut at the viewport's edge. A stream without
// the pair is the reset state: every point clamps to size 0 and draws nothing.
void test_points()
{
    const RopState s = plain_state();
    const uint32_t binning = kRopRasterizer | kRopViewport | kRopScissor | kRopDepthStencil;
    for (const uint32_t groups : {binning, uint32_t(kRopAllGroups)}) {
        const Checked c = checked(s, groups);
        same(c.stream.bits("GRAS_SU_POINT_MINMAX.MIN"), 1u, "MIN: 1/16 pixel");
        same(c.stream.bits("GRAS_SU_POINT_MINMAX.MAX"), 511u * 16u, "MAX: maxPointSize");
        same(c.stream.bits("GRAS_SU_POINT_SIZE"), 16u, "size without an export: one pixel");
        same(c.registers.point_size_min, 0.0625f, "decoded MIN");
        same(c.registers.point_size_max, kMaxPointSize, "decoded MAX");
        same(c.registers.point_size, 1.0f, "decoded size");
        // Window position (x, y) of plain_state's 1920 x 1080 viewport.
        const auto at = [](double x, double y) {
            return SimPoint{x / 1920.0 * 2.0 - 1.0, 1.0 - y / 1080.0 * 2.0, 0.5, 1.0};
        };
        struct Case {
            double x, y;
            float size;              // < 0: the vertex shader exports no size
            HwScissor pixels;
            uint64_t count;
            const char* what;
        };
        const Case cases[] = {
            {100.5, 200.5, 1.0f, {100, 200, 100, 200}, 1, "size 1 covers its pixel"},
            {100.5, 200.5, -1.0f, {100, 200, 100, 200}, 1, "no size export: GRAS_SU_POINT_SIZE"},
            {100.0, 200.0, 4.0f, {98, 198, 101, 201}, 16, "size 4 covers 4 x 4"},
            {0.0, 0.0, 4.0f, {0, 0, 1, 1}, 4, "top-left corner: the scissor cuts the square"},
            {1920.0, 1080.0, 4.0f, {1918, 1078, 1919, 1079}, 4, "bottom-right corner"},
            {0.0, 540.5, 3.0f, {0, 539, 0, 541}, 3, "left edge, odd size"},
            {960.5, 540.5, 600.0f, {705, 285, 1215, 795}, 511u * 511u, "600 clamps to 511"},
        };
        for (const Case& item : cases) {
            const SimPointCoverage point = simulate_rop_point(c.registers, at(item.x, item.y), item.size);
            same(point.count(), item.count, item.what);
            same(point.pixels.left, item.pixels.left, item.what);
            same(point.pixels.top, item.pixels.top, item.what);
            same(point.pixels.right, item.pixels.right, item.what);
            same(point.pixels.bottom, item.pixels.bottom, item.what);
        }
        same(simulate_rop_point(c.registers, at(-3.0, 540.5), 4.0f).count(), uint64_t(0),
             "a point wholly left of the viewport");
        RopRegisters reset = c.registers;
        reset.point_size_min = reset.point_size_max = reset.point_size = 0.0f;
        same(simulate_rop_point(reset, at(100.5, 200.5), 4.0f).count(), uint64_t(0),
             "reset point registers draw nothing");
    }
    // The pair is rasterizer state: no other group writes it.
    for (const uint32_t group : {kRopViewport, kRopScissor, kRopDepthStencil, kRopStencilReference,
                                 kRopBlend, kRopBlendColor}) {
        const Checked c = checked(s, group);
        same(c.registers.point_size_max, 0.0f, "point MAX outside the rasterizer group");
    }
}

// Clip drops what lies outside the viewport depth range, Clamp keeps it
// clamped to the range; the near and far planes are that range.
void test_depth_clip()
{
    const double ranges[][2] = {{0.0, 1.0}, {0.2, 0.9}};
    const double depths[] = {-0.1, 0.1, 0.5, 0.85, 1.5};
    for (DepthClipMode mode : {DepthClipMode::Clip, DepthClipMode::Clamp}) {
        for (const double(&range)[2] : ranges) {
            for (double depth : depths) {
                RopState s = plain_state();
                s.rasterizer.depth_clip_mode = mode;
                s.viewport.znear = range[0];
                s.viewport.zfar = range[1];
                s.depth_stencil.depth_compare_function = CompareFunction::Always;
                s.depth_stencil.has_front_face_stencil = false;
                s.depth_stencil.has_back_face_stencil = false;
                const Checked c = checked(s);
                const SimTarget target{PixelFormat::Invalid, PixelFormat::Depth32Float};
                SimFragment fragment;
                fragment.position =
                    clip_point(0.0, 0.0, (depth - range[0]) / (range[1] - range[0]));
                const SimOutcome outcome =
                    simulate_rop_pixel(c.registers, target, 0, fragment, start_pixel());
                const double got = outcome.window[2];
                const bool inside = got >= range[0] - 1e-6 && got <= range[1] + 1e-6;
                same(outcome.depth_clipped, mode == DepthClipMode::Clip && !inside, "depth clip");
                // A kept fragment stores its clamped depth; a clipped one leaves the pixel alone.
                const bool written = mode == DepthClipMode::Clamp || inside;
                close(outcome.pixel.depth, written ? std::clamp(got, range[0], range[1]) : 0.5,
                      "clamped depth", 1e-6);
                same(outcome.depth_written, written, "depth write");
            }
        }
    }
    RopState s = plain_state();    // a reversed range has no safe encoding
    s.viewport.znear = 1.0;
    s.viewport.zfar = 0.0;
    REQUIRE(contains(refused_state(s), "reversed depth range"));
}

void test_msaa()
{
    const SampleCount counts[] = {SampleCount::Count1, SampleCount::Count2, SampleCount::Count4};
    for (uint32_t i = 0; i < 3; ++i) {
        RopState s = color_only_state();
        s.rasterizer.sample_count = counts[i];
        s.blend.sample_mask = 0x5;
        const Checked c = checked(s, kRopRasterizer | kRopBlend);
        for (const char* path : {"GRAS_SC_RAS_MSAA_CNTL.SAMPLES", "GRAS_SC_DEST_MSAA_CNTL.SAMPLES",
                                 "RB_RAS_MSAA_CNTL.SAMPLES", "RB_DEST_MSAA_CNTL.SAMPLES"})
            same(c.stream.bits(path), i, path);
        for (const char* path : {"GRAS_SC_DEST_MSAA_CNTL.MSAA_DISABLE",
                                 "RB_DEST_MSAA_CNTL.MSAA_DISABLE"})
            same(c.stream.bits(path), uint32_t(i == 0), path);
        same(c.stream.bits("RB_BLEND_CNTL.SAMPLE_MASK"), 0x5u, "sample mask");
        same(c.registers.samples, HwSamples(i), "decoded samples");
        same(c.registers.sample_mask, 0x5, "decoded sample mask");
        for (uint32_t sample = 0; sample < 6; ++sample) {
            SimFragment fragment;
            fragment.sample = sample;
            fragment.position = clip_point(0.0, 0.0, 0.5);
            const SimOutcome outcome =
                simulate_rop_pixel(c.registers, SimTarget{}, 0, fragment, start_pixel());
            same(outcome.sample_enabled, sample < (1u << i) && ((0x5u >> sample) & 1u) != 0,
                 "sample enabled");
        }
    }
    for (SampleCount bad : {SampleCount(0), SampleCount(3), SampleCount(8), SampleCount(255)}) {
        RopState s = color_only_state();
        s.rasterizer.sample_count = bad;
        REQUIRE(contains(refused_state(s), "sample count"));
    }
}

// Every blend factor in every slot it may take, and every operation in both
// slots, read through the layout and through the module's decoder.
void test_blend_table()
{
    const auto check = [&](const BlendAttachment& attachment) {
        RopState s = color_only_state();
        s.color_attachment_count = 1;
        s.blend.attachments[0] = attachment;
        const Checked c = checked(s, kRopBlend);
        const uint32_t src_rgb = factor_code(attachment.source_rgb_blend_factor);
        const uint32_t dst_rgb = factor_code(attachment.destination_rgb_blend_factor);
        const uint32_t src_alpha = factor_code(attachment.source_alpha_blend_factor);
        const uint32_t dst_alpha = factor_code(attachment.destination_alpha_blend_factor);
        same(c.stream.bits("RB_MRT[n].CONTROL.COLOR_BLEND_EN", 0), 1u, "color blend enable");
        same(c.stream.bits("RB_MRT[n].CONTROL.ALPHA_BLEND_EN", 0), 1u, "alpha blend enable");
        same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.RGB_SRC_FACTOR", 0), src_rgb, "rgb source");
        same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.RGB_BLEND_OPCODE", 0),
             operation_code(attachment.rgb_blend_operation), "rgb operation");
        same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.RGB_DEST_FACTOR", 0), dst_rgb, "rgb destination");
        same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.ALPHA_SRC_FACTOR", 0), src_alpha, "alpha source");
        same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.ALPHA_BLEND_OPCODE", 0),
             operation_code(attachment.alpha_blend_operation), "alpha operation");
        same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.ALPHA_DEST_FACTOR", 0), dst_alpha,
             "alpha destination");
        const bool dual = dual_factor(attachment.source_rgb_blend_factor) ||
                          dual_factor(attachment.destination_rgb_blend_factor) ||
                          dual_factor(attachment.source_alpha_blend_factor) ||
                          dual_factor(attachment.destination_alpha_blend_factor);
        same(c.stream.bits("RB_BLEND_CNTL.BLEND_READS_DEST"), 1u, "blend reads destination");
        same(c.stream.bits("RB_BLEND_CNTL.DUAL_COLOR_IN_ENABLE"), uint32_t(dual), "dual source");
        same(c.stream.bits("SP_BLEND_CNTL.ENABLE_BLEND"), 1u, "SP blend enable");
        same(c.stream.bits("SP_BLEND_CNTL.DUAL_COLOR_IN_ENABLE"), uint32_t(dual), "SP dual source");
        same(c.stream.word(0xaa04), 0x783u, "SP mirror: both blends, full mask");
        for (uint32_t i = 1; i < 8; ++i) {
            same(c.stream.word(0x8820 + 8 * i), 0u, "idle render target control");
            same(c.stream.word(0x8821 + 8 * i), 0u, "idle render target blend");
            same(c.stream.word(0xaa04 + i), 0u, "idle SP mirror");
        }
        const HwMrt& m = c.registers.mrt[0];
        same(m.rgb_source, HwBlendFactor(src_rgb), "decoded rgb source");
        same(m.rgb_destination, HwBlendFactor(dst_rgb), "decoded rgb destination");
        same(m.alpha_source, HwBlendFactor(src_alpha), "decoded alpha source");
        same(m.alpha_destination, HwBlendFactor(dst_alpha), "decoded alpha destination");
        same(m.rgb_operation, HwBlendOp(operation_code(attachment.rgb_blend_operation)),
             "decoded rgb operation");
        same(m.alpha_operation, HwBlendOp(operation_code(attachment.alpha_blend_operation)),
             "decoded alpha operation");
        same(c.registers.blend_reads_dest, 1, "decoded blend mask");
    };
    BlendAttachment a{true, BlendOperation::Add, BlendOperation::Add, BlendFactor::One,
                      BlendFactor::Zero, BlendFactor::One, BlendFactor::Zero, 0xf};
    for (BlendFactor factor : kAllFactors) {
        a.source_rgb_blend_factor = factor;
        check(a);
    }
    a.source_rgb_blend_factor = BlendFactor::One;
    for (int slot = 0; slot < 3; ++slot) {
        for (BlendFactor factor : kOperandFactors) {
            BlendAttachment b = a;
            if (slot == 0)
                b.destination_rgb_blend_factor = factor;
            else if (slot == 1)
                b.source_alpha_blend_factor = factor;
            else
                b.destination_alpha_blend_factor = factor;
            check(b);
        }
    }
    for (BlendOperation operation : kAllOperations) {
        a.rgb_blend_operation = operation;
        check(a);
        a.alpha_blend_operation = operation;
        check(a);
    }
}

// A stored color component: exact for the unorm and sRGB formats, within two
// units of the last place for the float formats.
void same_component(float got, float want, PixelFormat format, const char* what)
{
    const bool floating = format == PixelFormat::R16Float || format == PixelFormat::RG16Float ||
                          format == PixelFormat::RGBA16Float || format == PixelFormat::R32Float ||
                          format == PixelFormat::RG32Float || format == PixelFormat::RGBA32Float;
    ++checks;
    const double tolerance =
        floating ? std::max(std::abs(want), std::numeric_limits<float>::min()) *
                       std::numeric_limits<float>::epsilon() * 2.0
                 : 0.0;
    if (std::isnan(got) || std::abs(double(got) - want) > tolerance)
        throw std::runtime_error(std::string(what) + ": got " + std::to_string(got) + " want " +
                                 std::to_string(want) + " on " + format_name(format));
}

// The blend equations of the simulator against Metal's, for every operation
// and every factor pair on both the RGB and the alpha channel, on each kind
// of renderable format.
void test_blend_pixels()
{
    const PixelFormat formats[] = {
        PixelFormat::BGRA8Unorm,     PixelFormat::RGBA8Unorm_sRGB,
        PixelFormat::BGR10A2Unorm,   PixelFormat::RGBA16Float,
        PixelFormat::RG16Float,      PixelFormat::R16Float,
        PixelFormat::RGBA32Float,    PixelFormat::R32Float,
        PixelFormat::RG8Unorm,       PixelFormat::R8Unorm};
    const Float4 source{0.6f, 0.3f, 0.9f, 0.4f};
    const Float4 source1{0.1f, 0.2f, 0.3f, 0.05f};
    const Float4 destinations[2] = {Float4{0.2f, 0.7f, 0.1f, 0.8f},
                                    Float4{0.0f, 0.0f, 0.0f, 0.0f}};
    const Float4 color{0.25f, 0.5f, 0.75f, 1.0f};
    uint64_t pixels = 0;
    for (PixelFormat format : formats) {
        RopState s = color_only_state();
        s.color_attachment_count = 1;
        s.color_formats[0] = format;
        s.blend.blend_color = color;
        s.blend.attachments[0].blending_enabled = true;
        const auto run = [&](const BlendAttachment& attachment) {
            const Checked c = checked(s, kRopBlend | kRopBlendColor);
            const SimTarget target{format, PixelFormat::Invalid};
            for (const Float4& stored : destinations) {
                SimPixel pixel = start_pixel();
                pixel.color = stored;
                SimFragment fragment;
                fragment.source = source;
                fragment.source1 = source1;
                fragment.position = clip_point(0.0, 0.0, 0.5);
                const SimOutcome outcome =
                    simulate_rop_pixel(c.registers, target, 0, fragment, pixel);
                const Float4 want = metal_blend(attachment, source, source1, stored, color);
                const uint32_t components = metal_components(format);
                for (uint32_t component = 0; component < 4; ++component) {
                    const float expected =
                        component < components ? metal_stored(want[component], format, component)
                                               : stored[component];
                    same_component(outcome.pixel.color[component], expected, format,
                                   "blended component");
                }
                REQUIRE(outcome.color_written);
                ++pixels;
            }
        };
        for (BlendOperation operation : kAllOperations) {
            for (BlendFactor source_factor : kOperandFactors) {
                for (BlendFactor destination_factor : kOperandFactors) {
                    s.blend.attachments[0] = BlendAttachment{
                        true, operation, BlendOperation::Add, source_factor, destination_factor,
                        BlendFactor::One, BlendFactor::Zero, 0xf};
                    run(s.blend.attachments[0]);
                    s.blend.attachments[0] = BlendAttachment{
                        true, BlendOperation::Add, operation, BlendFactor::One, BlendFactor::Zero,
                        source_factor, destination_factor, 0xf};
                    run(s.blend.attachments[0]);
                }
            }
        }
    }
    std::cout << "RESULT blend pixels " << pixels << '\n';
}

// Write masks, the integer bypass, alpha-to-one, alpha-to-coverage, the blend
// color, dual-source blending and independent blending.
void test_blend_options()
{
    const Float4 source{0.6f, 0.3f, 0.9f, 0.4f};
    const Float4 source1{0.1f, 0.2f, 0.3f, 0.05f};
    for (uint32_t mask = 0; mask < 16; ++mask) {
        RopState s = color_only_state();
        s.blend.attachments[0].blending_enabled = false;
        s.blend.attachments[0].write_mask = uint8_t(mask);
        const Checked c = checked(s, kRopBlend);
        same(c.stream.bits("RB_MRT[n].CONTROL.COLOR_BLEND_EN", 0), 0u, "no blend");
        same(c.stream.bits("RB_MRT[n].CONTROL.COMPONENT_ENABLE", 0), mask, "write mask");
        same(c.stream.bits("SP_MRT_BLEND_CNTL[n].REG.COMPONENT_WRITE_MASK", 0), mask, "SP write mask");
        same(c.stream.word(0x8821), 0u, "no factor reaches a register");
        same(c.stream.bits("RB_BLEND_CNTL.BLEND_READS_DEST"), 0u, "no destination read");
        SimPixel pixel = start_pixel();
        SimFragment fragment;
        fragment.source = source;
        fragment.position = clip_point(0.0, 0.0, 0.5);
        const SimOutcome outcome = simulate_rop_pixel(
            c.registers, SimTarget{PixelFormat::BGRA8Unorm, PixelFormat::Invalid}, 0, fragment, pixel);
        for (uint32_t component = 0; component < 4; ++component)
            same(outcome.pixel.color[component],
                 (mask >> component) & 1u ? metal_unorm(source[component], 255)
                                          : start_pixel().color[component],
                 "write mask component");
        same(outcome.color_written, mask != 0, "color written");
    }

    // Blending off: the descriptor's factors are never encoded, however exotic.
    RopState s = color_only_state();
    s.color_attachment_count = 1;
    s.blend.attachments[0] = BlendAttachment{false, BlendOperation::Min, BlendOperation::Max,
                                             BlendFactor::SourceAlphaSaturated,
                                             BlendFactor::SourceAlphaSaturated,
                                             BlendFactor::Source1Alpha, BlendFactor::Source1Color, 0xf};
    Checked c = checked(s, kRopBlend);
    same(c.stream.word(0x8821), 0u, "idle blend control");
    same(c.stream.bits("RB_BLEND_CNTL.DUAL_COLOR_IN_ENABLE"), 0u, "no dual source");

    // A pass with four targets: two blend, one writes only, the integer one
    // asked for a blend and gets none.
    c = checked(plain_state(), kRopBlend);
    same(c.stream.bits("SP_PS_MRT_CNTL.MRT"), 4u, "SP render target count");
    same(c.stream.bits("RB_PS_MRT_CNTL.MRT"), 4u, "RB render target count");
    same(c.stream.bits("RB_BLEND_CNTL.BLEND_READS_DEST"), 3u, "two blending targets");
    same(c.stream.word(0x8820 + 24), 0x280u, "integer target: write mask kept, blend dropped");
    same(c.stream.word(0x8821 + 24), 0u, "integer target: no factors");
    same(c.stream.bits("RB_MRT[n].CONTROL.COMPONENT_ENABLE", 3), 0x5u, "integer write mask");
    REQUIRE(!c.registers.mrt[3].color_blend);
    same(c.registers.mrt[3].write_mask, 5, "decoded integer write mask");
    REQUIRE(!c.registers.mrt[2].color_blend);
    same(c.registers.mrt[1].rgb_operation, HwBlendOp::DstMinusSrc, "decoded ReverseSubtract");
    same(c.registers.mrt[1].alpha_operation, HwBlendOp::Min, "decoded alpha Min");
    same(c.registers.mrt[1].rgb_source, HwBlendFactor::OneMinusDstColor, "decoded source factor");
    same(c.registers.mrt[1].rgb_destination, HwBlendFactor::ConstantColor, "decoded destination factor");
    REQUIRE(contains(refusal([&] {
        (void)simulate_rop_pixel(c.registers, SimTarget{PixelFormat::RGBA8Uint, PixelFormat::Invalid},
                                 0, SimFragment{}, start_pixel());
    }), "not a float or unorm"));

    // Alpha-to-one replaces the source alpha before blending: with a zero
    // destination factor the stored alpha is 1, not the source's 0.4.
    s = color_only_state();
    s.blend.attachments[0] = BlendAttachment{true, BlendOperation::Add, BlendOperation::Add,
                                             BlendFactor::One, BlendFactor::Zero, BlendFactor::One,
                                             BlendFactor::Zero, 0xf};
    s.blend.alpha_to_one = true;
    c = checked(s, kRopBlend);
    same(c.stream.bits("RB_BLEND_CNTL.ALPHA_TO_ONE"), 1u, "alpha to one");
    same(c.stream.bits("SP_BLEND_CNTL.ALPHA_TO_ONE"), 1u, "SP alpha to one");
    SimPixel pixel = start_pixel();
    SimFragment fragment;
    fragment.source = source;
    fragment.position = clip_point(0.0, 0.0, 0.5);
    SimOutcome outcome = simulate_rop_pixel(
        c.registers, SimTarget{PixelFormat::BGRA8Unorm, PixelFormat::Invalid}, 0, fragment, pixel);
    for (uint32_t component = 0; component < 3; ++component)
        same(outcome.pixel.color[component], metal_unorm(source[component], 255), "alpha to one rgb");
    same(outcome.pixel.color[3], 1.0f, "alpha to one alpha");

    // Alpha-to-coverage without a color target still names one render target.
    s = color_only_state();
    s.color_attachment_count = 0;
    s.color_formats[0] = PixelFormat::Invalid;
    s.blend.alpha_to_coverage = true;
    c = checked(s, kRopBlend);
    same(c.stream.bits("RB_BLEND_CNTL.ALPHA_TO_COVERAGE"), 1u, "alpha to coverage");
    same(c.stream.bits("SP_BLEND_CNTL.ALPHA_TO_COVERAGE"), 1u, "SP alpha to coverage");
    same(c.stream.bits("SP_PS_MRT_CNTL.MRT"), 1u, "one render target for alpha to coverage");
    same(c.stream.bits("RB_BLEND_CNTL.BLEND_READS_DEST"), 0u, "nothing blends");

        // The blend color reaches its four registers verbatim, finite or refused.
    s = color_only_state();
    s.blend.blend_color = {0.25f, 0.5f, 0.75f, 1.0f};
    c = checked(s, kRopBlendColor);
    same(c.stream.word(0x8860), as_bits(0.25f), "blend red");
    same(c.stream.word(0x8861), as_bits(0.5f), "blend green");
    same(c.stream.word(0x8862), as_bits(0.75f), "blend blue");
    same(c.stream.word(0x8863), as_bits(1.0f), "blend alpha");
    s.blend.blend_color = {-0.5f, 2.0f, 1e-30f, -3.0f};
    c = checked(s, kRopBlendColor);
    same(c.stream.word(0x8860), as_bits(-0.5f), "blend red verbatim");
    same(c.stream.word(0x8863), as_bits(-3.0f), "blend alpha verbatim");
    for (float bad : {std::numeric_limits<float>::quiet_NaN(),
                      std::numeric_limits<float>::infinity(),
                      -std::numeric_limits<float>::infinity()}) {
        s.blend.blend_color = {0.0f, 0.0f, bad, 0.0f};
        REQUIRE(contains(refused_state(s), "blend color must be finite"));
    }

    // Dual-source blending: the second fragment output feeds the factors.
    const Float4 color{0.25f, 0.5f, 0.75f, 1.0f};
    s = color_only_state();
    s.color_attachment_count = 1;
    s.color_formats[0] = PixelFormat::RGBA16Float;
    s.blend.blend_color = color;
    s.blend.attachments[0] = BlendAttachment{true, BlendOperation::Add, BlendOperation::Add,
                                             BlendFactor::Source1Color,
                                             BlendFactor::OneMinusSource1Alpha, BlendFactor::Zero,
                                             BlendFactor::One, 0xf};
    c = checked(s, kRopBlend);
    same(c.stream.bits("RB_BLEND_CNTL.DUAL_COLOR_IN_ENABLE"), 1u, "dual source");
    same(c.stream.bits("SP_BLEND_CNTL.DUAL_COLOR_IN_ENABLE"), 1u, "SP dual source");
    same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.RGB_SRC_FACTOR", 0), 20u, "Source1Color code");
    same(c.stream.bits("RB_MRT[n].BLEND_CONTROL.RGB_DEST_FACTOR", 0), 23u, "code of the last factor");
    fragment.source1 = source1;
    const struct {
        const char* name;
        BlendAttachment attachment;
    } special[] = {
        {"dual source", s.blend.attachments[0]},
        {"blend color factors",
         BlendAttachment{true, BlendOperation::Add, BlendOperation::Add, BlendFactor::BlendColor,
                         BlendFactor::OneMinusBlendColor, BlendFactor::BlendAlpha,
                         BlendFactor::OneMinusBlendAlpha, 0xf}},
        {"source alpha saturated",
         BlendAttachment{true, BlendOperation::Add, BlendOperation::Add,
                         BlendFactor::SourceAlphaSaturated, BlendFactor::One, BlendFactor::One,
                         BlendFactor::Zero, 0xf}},
    };
    for (const auto& item : special) {
        s.blend.attachments[0] = item.attachment;
        const Checked d = checked(s, kRopBlend | kRopBlendColor);
        const SimOutcome mixed = simulate_rop_pixel(
            d.registers, SimTarget{PixelFormat::RGBA16Float, PixelFormat::Invalid}, 0, fragment,
            pixel);
        const Float4 want = metal_blend(item.attachment, source, source1, pixel.color, color);
        for (uint32_t component = 0; component < 4; ++component)
            same_component(mixed.pixel.color[component],
                           metal_stored(want[component], PixelFormat::RGBA16Float, component),
                           PixelFormat::RGBA16Float, item.name);
    }

    // Without independent blending the operations and factors are shared,
    // the write masks are not.
    s = color_only_state();
    s.color_attachment_count = 2;
    s.color_formats[1] = PixelFormat::BGRA8Unorm;
    s.blend.attachments[0] = BlendAttachment{true, BlendOperation::Add, BlendOperation::Add,
                                             BlendFactor::One, BlendFactor::Zero, BlendFactor::One,
                                             BlendFactor::Zero, 0x1};
    s.blend.attachments[1] = BlendAttachment{true, BlendOperation::Subtract, BlendOperation::Add,
                                             BlendFactor::One, BlendFactor::Zero, BlendFactor::One,
                                             BlendFactor::Zero, 0x2};
    (void)checked(s, kRopBlend);
    s.caps.independent_blend = false;
    REQUIRE(contains(refused_state(s), "without independent blending"));
    s.blend.attachments[1] = s.blend.attachments[0];
    s.blend.attachments[1].write_mask = 0x2;
    (void)checked(s, kRopBlend);
    s.blend.attachments[1].source_alpha_blend_factor = BlendFactor::Zero;
    REQUIRE(contains(refused_state(s), "without independent blending"));
    s.blend.attachments[1] = s.blend.attachments[0];
    s.blend.attachments[1].rgb_blend_operation = BlendOperation::Min;
    REQUIRE(contains(refused_state(s), "without independent blending"));

    // R and RG targets store only their own components.
    const PixelFormat narrow[] = {PixelFormat::R8Unorm, PixelFormat::RG16Float,
                                  PixelFormat::RG8Unorm};
    const uint32_t widths[] = {1, 2, 2};
    for (uint32_t i = 0; i < 3; ++i) {
        s = color_only_state();
        s.color_attachment_count = 1;
        s.color_formats[0] = narrow[i];
        s.blend.attachments[0] = BlendAttachment{true, BlendOperation::Add, BlendOperation::Add,
                                                 BlendFactor::One, BlendFactor::Zero,
                                                 BlendFactor::One, BlendFactor::Zero, 0xf};
        const Checked d = checked(s, kRopBlend);
        const SimOutcome narrowed = simulate_rop_pixel(
            d.registers, SimTarget{narrow[i], PixelFormat::Invalid}, 0, fragment, start_pixel());
        for (uint32_t component = 0; component < 4; ++component)
            same(narrowed.pixel.color[component],
                 component < widths[i] ? metal_stored(source[component], narrow[i], component)
                                       : start_pixel().color[component],
                 "narrow target component");
    }
}

// Each renderable format with its Mesa code (the `rb` column of
// fd6_format_table.c and FMT6_*, or DEPTH6_* for depth), typed apart from the module.
struct FormatRow {
    PixelFormat format;
    const char* mesa;
    uint32_t adreno;
    uint32_t swap;
    uint32_t bytes;
    FormatClass format_class;
};

const FormatRow kFormatRows[] = {
    {PixelFormat::R8Unorm, "FMT6_8_UNORM", 0x03, 0, 1, FormatClass::Unorm},
    {PixelFormat::R8Uint, "FMT6_8_UINT", 0x05, 0, 1, FormatClass::Uint},
    {PixelFormat::R8Sint, "FMT6_8_SINT", 0x06, 0, 1, FormatClass::Sint},
    {PixelFormat::R16Float, "FMT6_16_FLOAT", 0x17, 0, 2, FormatClass::Float},
    {PixelFormat::RG8Unorm, "FMT6_8_8_UNORM", 0x0f, 0, 2, FormatClass::Unorm},
    {PixelFormat::RG8Uint, "FMT6_8_8_UINT", 0x11, 0, 2, FormatClass::Uint},
    {PixelFormat::RG8Sint, "FMT6_8_8_SINT", 0x12, 0, 2, FormatClass::Sint},
    {PixelFormat::R32Uint, "FMT6_32_UINT", 0x4b, 0, 4, FormatClass::Uint},
    {PixelFormat::R32Sint, "FMT6_32_SINT", 0x4c, 0, 4, FormatClass::Sint},
    {PixelFormat::R32Float, "FMT6_32_FLOAT", 0x4a, 0, 4, FormatClass::Float},
    {PixelFormat::RG16Float, "FMT6_16_16_FLOAT", 0x45, 0, 4, FormatClass::Float},
    {PixelFormat::RG32Float, "FMT6_32_32_FLOAT", 0x67, 0, 8, FormatClass::Float},
    {PixelFormat::RGBA8Unorm, "FMT6_8_8_8_8_UNORM", 0x30, 0, 4, FormatClass::Unorm},
    {PixelFormat::RGBA8Unorm_sRGB, "FMT6_8_8_8_8_UNORM", 0x30, 0, 4, FormatClass::Srgb},
    {PixelFormat::RGBA8Uint, "FMT6_8_8_8_8_UINT", 0x33, 0, 4, FormatClass::Uint},
    {PixelFormat::RGBA8Sint, "FMT6_8_8_8_8_SINT", 0x34, 0, 4, FormatClass::Sint},
    {PixelFormat::BGRA8Unorm, "FMT6_8_8_8_8_UNORM", 0x30, 1, 4, FormatClass::Unorm},
    {PixelFormat::BGRA8Unorm_sRGB, "FMT6_8_8_8_8_UNORM", 0x30, 1, 4, FormatClass::Srgb},
    {PixelFormat::BGR10A2Unorm, "FMT6_10_10_10_2_UNORM_DEST", 0x37, 1, 4, FormatClass::Unorm},
    {PixelFormat::RGBA16Uint, "FMT6_16_16_16_16_UINT", 0x63, 0, 8, FormatClass::Uint},
    {PixelFormat::RGBA16Sint, "FMT6_16_16_16_16_SINT", 0x64, 0, 8, FormatClass::Sint},
    {PixelFormat::RGBA16Float, "FMT6_16_16_16_16_FLOAT", 0x62, 0, 8, FormatClass::Float},
    {PixelFormat::RGBA32Uint, "FMT6_32_32_32_32_UINT", 0x83, 0, 16, FormatClass::Uint},
    {PixelFormat::RGBA32Sint, "FMT6_32_32_32_32_SINT", 0x84, 0, 16, FormatClass::Sint},
    {PixelFormat::RGBA32Float, "FMT6_32_32_32_32_FLOAT", 0x82, 0, 16, FormatClass::Float},
    {PixelFormat::Depth16Unorm, "DEPTH6_16", 1, 0, 0, FormatClass::None},
    {PixelFormat::Depth32Float, "DEPTH6_32", 4, 0, 0, FormatClass::None},
    {PixelFormat::Stencil8, "DEPTH6_32", 4, 0, 0, FormatClass::None},
    {PixelFormat::Depth32Float_Stencil8, "DEPTH6_32", 4, 0, 0, FormatClass::None},
};

void test_formats()
{
    using F = piano::a830::tex::Format;
    for (const auto& row : piano::a830::tex::format_table) {
        if (!row.color()) continue;
        const auto format = from_metal(uint32_t(row.format));
        const auto result = format_info(format);
        REQUIRE(result.blendable == row.blend());
        REQUIRE(result.adreno_format == row.rb());
        REQUIRE(result.color_swap == row.rb_swap());
        REQUIRE(result.bytes_per_pixel == row.bytes);
        REQUIRE(pack_clear(row.format, {}) == ClearWords{});
        REQUIRE(pack_clear(row.format, {1, 1, 1, 1})[0] != 0);
    }
    REQUIRE(depth_clear(F::depth16_unorm, .5, 0) == 0x8000);
    REQUIRE(depth_clear(F::depth24_stencil8, .5, 0x6a) == 0x6a800000);
    REQUIRE(depth_clear(F::depth32_stencil8, .5, 0) == 0x3f000000);
    REQUIRE(format_info(PixelFormat::Depth24Unorm_Stencil8).depth_bits == 24);
    REQUIRE(pack_clear(F::a8_unorm, {0, 0, 0, .5})[0] == 128);
    REQUIRE(pack_clear(F::rg8_srgb, {.5, 1})[0] == 0xffbc);
    REQUIRE(pack_clear(F::rg16_unorm, {1, .5})[0] == 0x8000ffff);
    REQUIRE(pack_clear(F::rgba16_snorm, {0, 0, -1, 1})[1] == 0x7fff8001);
    REQUIRE(pack_clear(F::rgb10a2_uint, {1, 2, 3, 8})[0] == 0xc0300801);
    REQUIRE(pack_clear(F::rgba8_sint, {-129, 256, -1, 0})[0] == 0xff7f80);
    REQUIRE(pack_clear(F::b5g6r5_unorm, {1, 1, 0})[0] == 0x7ff);
    REQUIRE(pack_clear(F::a1bgr5_unorm, {1, 0, 0, 1})[0] == 0x801f);
    REQUIRE(pack_clear(F::abgr4_unorm, {1, 0, 1, 0})[0] == 0xf0f);
    REQUIRE(pack_clear(F::rg11b10_float, {1, 0, 0})[0] == 0x3c0);
    REQUIRE(pack_clear(F::rgb9e5_float, {1, 0, 0})[0] == 0x80000100);
    for (const FormatRow& row : kFormatRows) {
        const FormatInfo info = format_info(row.format);
        same(info.adreno_format, row.adreno, row.mesa);
        same(info.color_swap, row.swap, "color swap");
        same(info.bytes_per_pixel, row.bytes, "bytes per pixel");
        same(uint8_t(info.format_class), uint8_t(row.format_class), "format class");
        const bool blending = row.format_class == FormatClass::Unorm ||
                              row.format_class == FormatClass::Srgb ||
                              row.format_class == FormatClass::Float;
        same(info.blendable, blending, "blendable");
        const bool depth = row.format == PixelFormat::Depth16Unorm ||
                           row.format == PixelFormat::Depth32Float ||
                           row.format == PixelFormat::Depth32Float_Stencil8;
        const bool stencil = row.format == PixelFormat::Stencil8 ||
                             row.format == PixelFormat::Depth32Float_Stencil8;
        same(info.has_depth, depth, "has depth");
        same(info.has_stencil, stencil, "has stencil");
        same(info.depth_bits, depth ? (row.format == PixelFormat::Depth16Unorm ? 16 : 32) : 0,
             "depth bits");
        REQUIRE(std::strcmp(format_name(row.format), "unknown pixel format") != 0);
    }
    // A8Unorm (1), B5G6R5Unorm (40), X32_Stencil8-like gaps and garbage are no attachment here.
    for (PixelFormat bad : {PixelFormat(0), PixelFormat(1), PixelFormat(40), PixelFormat(0xffff)})
        REQUIRE(contains(refusal([&] { (void)format_info(bad); }), "unknown pixel format"));
}

// Every parameter rule: a refused state emits nothing and names its rule.
void test_refusals()
{
    struct Case {
        const char* name;
        const char* message;
        void (*mutate)(RopState&);
    };
    const Case cases[] = {
        {"viewport NaN origin", "not finite", [](RopState& s) { s.viewport.origin_x = nan; }},
        {"viewport infinite width", "not finite", [](RopState& s) { s.viewport.width = double(infinity); }},
        {"viewport NaN depth", "not finite", [](RopState& s) { s.viewport.zfar = nan; }},
        {"viewport width past 16384", "exceeds 16384", [](RopState& s) { s.viewport.width = 16385.0; }},
        {"viewport height past 16384", "exceeds 16384", [](RopState& s) { s.viewport.height = 16384.5; }},
        {"viewport width below -16384", "exceeds 16384", [](RopState& s) { s.viewport.width = -16385.0; }},
        {"viewport height below -16384", "exceeds 16384", [](RopState& s) { s.viewport.height = -16384.5; }},
        {"viewport origin below the guardband", "guardband", [](RopState& s) { s.viewport.origin_x = -40000.0; }},
        {"a mirrored viewport below the guardband", "guardband", [](RopState& s) { s.viewport.origin_x = -32768.0; s.viewport.width = -1.0; }},
        {"a backwards viewport below the guardband", "guardband", [](RopState& s) { s.viewport.origin_y = -32768.0; s.viewport.height = -1.0; }},
        {"a mirrored viewport past the guardband", "guardband", [](RopState& s) { s.viewport.origin_x = 32767.0; s.viewport.width = 1.0; }},

        {"viewport end past the guardband", "guardband", [](RopState& s) { s.viewport.origin_x = 20000.0; s.viewport.width = 16384.0; }},
        {"viewport start past the guardband", "guardband", [](RopState& s) { s.viewport.origin_x = 40000.0; s.viewport.width = -100.0; }},
        {"viewport end below the guardband", "guardband", [](RopState& s) { s.viewport.origin_y = -40000.0; s.viewport.height = 100.0; }},
        {"reversed depth range", "reversed depth range", [](RopState& s) { s.viewport.znear = 0.75; s.viewport.zfar = 0.25; }},
        {"scissor negative width", "scissor width is negative", [](RopState& s) { s.scissor.width = -1; }},
        {"scissor negative height", "scissor height is negative", [](RopState& s) { s.scissor.height = -1; }},
        {"nine color attachments", "exceeds 8 render targets", [](RopState& s) { s.color_attachment_count = 9; }},
        {"a format past the count", "past color_attachment_count", [](RopState& s) { s.color_formats[4] = PixelFormat::R8Unorm; }},
        {"an unknown color format", "unknown pixel format", [](RopState& s) { s.color_formats[0] = PixelFormat(1); }},
        {"a depth format as a color attachment", "not a color attachment format", [](RopState& s) { s.color_formats[0] = PixelFormat::Depth32Float; }},
        {"a color format as the depth attachment", "not a depth or stencil attachment format", [](RopState& s) { s.depth_stencil_format = PixelFormat::RGBA8Unorm; }},
        {"framebuffer width 0", "in [1, 16384]", [](RopState& s) { s.framebuffer_width = 0; }},
        {"framebuffer height 16385", "in [1, 16384]", [](RopState& s) { s.framebuffer_height = 16385; }},
        {"cull mode 3", "not a Metal cull mode", [](RopState& s) { s.rasterizer.cull_mode = CullMode(3); }},
        {"winding 2", "not a Metal winding", [](RopState& s) { s.rasterizer.front_face_winding = Winding(2); }},
        {"fill mode 2", "not a Metal triangle fill mode", [](RopState& s) { s.rasterizer.triangle_fill_mode = TriangleFillMode(2); }},
        {"depth clip mode 2", "not a Metal depth clip mode", [](RopState& s) { s.rasterizer.depth_clip_mode = DepthClipMode(2); }},
        {"depth plane mode 3", "depth plane mode", [](RopState& s) { s.rasterizer.depth_plane = DepthPlaneMode(3); }},
        {"depth bias NaN", "must be finite", [](RopState& s) { s.rasterizer.depth_bias = nan; }},
        {"slope scale infinite", "must be finite", [](RopState& s) { s.rasterizer.slope_scale = infinity; }},
        {"depth bias clamp NaN", "must be finite", [](RopState& s) { s.rasterizer.clamp = nan; }},
        {"depth compare 8", "not a Metal compare function", [](RopState& s) { s.depth_stencil.depth_compare_function = CompareFunction(8); }},
        {"front stencil compare 8", "not a Metal compare function", [](RopState& s) { s.depth_stencil.front_face_stencil.stencil_compare = CompareFunction(8); }},
        {"back stencil operation 8", "not a Metal stencil operation", [](RopState& s) { s.depth_stencil.back_face_stencil.depth_stencil_pass_operation = StencilOperation(8); }},
        {"blend operation 5", "not a Metal blend operation", [](RopState& s) { s.blend.attachments[0].rgb_blend_operation = BlendOperation(5); }},
        {"alpha blend operation 5", "not a Metal blend operation", [](RopState& s) { s.blend.attachments[0].alpha_blend_operation = BlendOperation(5); }},
        {"blend factor 19", "not a Metal blend factor", [](RopState& s) { s.blend.attachments[0].source_rgb_blend_factor = BlendFactor(19); }},
        {"destination blend factor 99", "not a Metal blend factor", [](RopState& s) { s.blend.attachments[0].destination_rgb_blend_factor = BlendFactor(99); }},
        {"write mask 0x10", "beyond red, green, blue and alpha", [](RopState& s) { s.blend.attachments[0].write_mask = 0x10; }},
        {"SourceAlphaSaturated as the RGB destination", "SourceAlphaSaturated outside the source RGB factor", [](RopState& s) { s.blend.attachments[0].destination_rgb_blend_factor = BlendFactor::SourceAlphaSaturated; }},
        {"SourceAlphaSaturated as the alpha source", "SourceAlphaSaturated outside the source RGB factor", [](RopState& s) { s.blend.attachments[0].source_alpha_blend_factor = BlendFactor::SourceAlphaSaturated; }},
        {"SourceAlphaSaturated as the alpha destination", "SourceAlphaSaturated outside the source RGB factor", [](RopState& s) { s.blend.attachments[0].destination_alpha_blend_factor = BlendFactor::SourceAlphaSaturated; }},
        {"another operation without independent blending", "without independent blending", [](RopState& s) { s.caps.independent_blend = false; s.blend.attachments[1].alpha_blend_operation = BlendOperation::Max; }},
        {"another factor without independent blending", "without independent blending", [](RopState& s) { s.caps.independent_blend = false; s.blend.attachments[1].source_rgb_blend_factor = BlendFactor::One; }},
        {"forced early depth plane with a discard and depth writes", "early depth plane is unsafe", [](RopState& s) { s.rasterizer.depth_plane = DepthPlaneMode::ForceEarlyZ; s.shader.kills_fragments = true; s.shader.writes_depth = false; s.shader.per_sample_shading = false; s.shader.reads_depth_stencil = false; }},
        {"infinite blend color", "blend color must be finite", [](RopState& s) { s.blend.blend_color[0] = infinity; }},
        {"eighth attachment unset", "unknown pixel format", [](RopState& s) { s.color_attachment_count = 8; }},
    };
    for (const Case& item : cases) {
        RopState s = plain_state();
        item.mutate(s);
        ++mutations;
        const std::string message = refused_state(s);
        if (!contains(message, item.message))
            throw std::runtime_error(std::string(item.name) + ": the refusal says: " + message);
    }
    REQUIRE(contains(refusal([&] { (void)emit_rop_state(plain_state(), 1u << 7); }), "group bit"));
}

size_t word_index(const Stream& stream, uint32_t address)
{
    for (const AdrenoPM4Packet& packet : stream.plan)
        if (address >= packet.identifier && address - packet.identifier < packet.payload_words)
            return packet.header_word + 1 + address - packet.identifier;
    throw std::runtime_error("register " + std::to_string(address) + " is not written");
}

size_t header_index(const Stream& stream, uint32_t address)
{
    for (const AdrenoPM4Packet& packet : stream.plan)
        if (address >= packet.identifier && address - packet.identifier < packet.payload_words)
            return packet.header_word;
    throw std::runtime_error("register " + std::to_string(address) + " is not written");
}

// Adversarial stream mutants. Each must be refused by the decoder, with the
// message of the rule it breaks, and by the full validator.
void test_stream_mutations()
{
    const RopState s = plain_state();
    const Stream base(s);
    RopState four_samples = plain_state();
    four_samples.rasterizer.sample_count = SampleCount::Count4;
    const Stream msaa(four_samples);
    const uint32_t nan_bits = 0x7fc00000u;
    const uint32_t infinity_bits = 0x7f800000u;
    const auto kit_header = [](uint32_t reg, uint32_t count) {
        uint32_t header = 0;
        REQUIRE(AdrenoPM4Type4(reg, count, &header) == AdrenoPM4Success);
        return header;
    };
    uint32_t kit7 = 0;
    REQUIRE(AdrenoPM4Type7(0x10, 0, &kit7) == AdrenoPM4Success);
    const auto mutant = [&](const char* name, const char* expected, const Stream& from,
                            auto&& mutate) {
        std::vector<uint32_t> words = from.words;
        mutate(words);
        RopRegisters registers;
        std::string error = "no error";
        ++mutations;
        if (decode_rop_stream(words, registers, &error))
            throw std::runtime_error(std::string("the decoder accepted mutant ") + name);
        if (!contains(error, expected))
            throw std::runtime_error(std::string(name) + ": the refusal says: " + error);
        REQUIRE(!validate_rop_stream(words, s, kRopAllGroups, &error));
    };
    const auto set = [&](std::vector<uint32_t>& words, uint32_t address, uint32_t value) {
        words[word_index(base, address)] = value;
    };
    const auto get = [&](uint32_t address) { return base.words[word_index(base, address)]; };

    mutant("header parity", "parity", base, [&](auto& w) { w[0] ^= 0x80u; });
    mutant("header type", "not PKT4", base, [&](auto& w) { w[0] ^= 0x10000000u; });
    mutant("a PKT7 header", "not PKT4", base, [&](auto& w) { w[0] = kit7; });
    mutant("truncated stream", "truncated", base, [&](auto& w) { w.pop_back(); });
    mutant("empty packet", "empty", base, [&](auto& w) { w[0] = 0x48820980u; });
    mutant("register one past GRAS_SU_POINT_SIZE", "outside the ROP profile", base, [&](auto& w) {
        w[header_index(base, 0x8209)] = kit_header(0x820c, 1);
    });
    mutant("render target buffer info", "outside the ROP profile", base, [&](auto& w) {
        w[header_index(base, 0x8820)] = kit_header(0x8822, 2);
    });
    mutant("GRAS_SU_CNTL bit 12", "bits outside", base,
           [&](auto& w) { set(w, 0x8209, get(0x8209) | 0x1000u); });
    mutant("GRAS_SU_CNTL multiview", "bits outside", base,
           [&](auto& w) { set(w, 0x8209, get(0x8209) | 0x20000u); });
    mutant("point size range at reset", "clamps every point to nothing", base,
           [&](auto& w) { set(w, 0x820a, 0); });
    mutant("point MIN above MAX", "clamps every point to nothing", base,
           [&](auto& w) { set(w, 0x820a, 0x00010002u); });
    mutant("point size past 16 bits", "bits outside", base,
           [&](auto& w) { set(w, 0x820b, 0x10010u); });
    mutant("depth bounds test", "bits outside", base,
           [&](auto& w) { set(w, 0x8871, get(0x8871) | 0x80u); });
    mutant("depth clamp off", "depth clamp", base,
           [&](auto& w) { set(w, 0x8871, get(0x8871) & ~0x20u); });
    mutant("shader depth clamp off", "shader depth clamp", base,
           [&](auto& w) { set(w, 0x8871, get(0x8871) & ~0x100u); });
    mutant("near z not zero", "zero near z", base,
           [&](auto& w) { set(w, 0x8200, get(0x8200) & ~0x40u); });
    mutant("clip codes not ignored", "ignore clip codes", base,
           [&](auto& w) { set(w, 0x8200, get(0x8200) & ~0x80u); });
    mutant("polygon mode zero", "not POINTS, LINES or TRIANGLES", base,
           [&](auto& w) { set(w, 0x8211, 0); });
    mutant("polygon modes disagree", "polygon mode registers disagree", base,
           [&](auto& w) { set(w, 0x930e, 2); });
    mutant("depth planes disagree", "disagree on the depth plane", base,
           [&](auto& w) { set(w, 0x8870, 1); });
    mutant("depth plane 3", "out of range", base,
           [&](auto& w) { set(w, 0x8870, 3); set(w, 0x8089, 3); });
    mutant("MSAA_DISABLE at four samples", "MSAA_DISABLE for a multisampled", msaa, [&](auto& w) {
        w[word_index(msaa, 0x8233)] |= 4u;
    });
    mutant("RAS sample counts disagree", "RAS_MSAA_CNTL registers disagree", base,
           [&](auto& w) { set(w, 0x8802, 1); });
    mutant("DEST sample count disagrees", "disagrees on the sample count", base,
           [&](auto& w) { set(w, 0x8803, 5); });
    mutant("z clamp swapped", "min is greater than max", base, [&](auto& w) {
        std::swap(w[word_index(base, 0x80c0)], w[word_index(base, 0x80c1)]);
    });
    mutant("RB z clamp reversed", "ZCLAMP_MIN is greater", base,
           [&](auto& w) { set(w, 0x88b0, as_bits(2.0f)); });
    mutant("RB z clamp disagrees", "GRAS and RB viewport z clamps disagree", base,
           [&](auto& w) { set(w, 0x88c0, as_bits(0.5f)); });
    mutant("negative ZSCALE", "negative GRAS_CL_VIEWPORT ZSCALE", base,
           [&](auto& w) { set(w, 0x82d5, as_bits(-1.0f)); });
    mutant("ZOFFSET off the clamp", "ZOFFSET is not the z clamp minimum", base,
           [&](auto& w) { set(w, 0x82d4, as_bits(0.25f)); });
    mutant("NaN viewport scale", "not finite", base, [&](auto& w) { set(w, 0x82d1, nan_bits); });
    mutant("infinite blend constant", "not finite", base,
           [&](auto& w) { set(w, 0x8861, infinity_bits); });
    mutant("NaN depth bias", "not finite", base, [&](auto& w) { set(w, 0x808b, nan_bits); });
    mutant("back stencil enable off", "switch the stencil test", base,
           [&](auto& w) { set(w, 0x8880, get(0x8880) & ~2u); });
    mutant("stencil read off", "switch the stencil test", base,
           [&](auto& w) { set(w, 0x8880, get(0x8880) & ~4u); });
    mutant("GRAS stencil off", "does not follow RB_STENCIL_CNTL", base,
           [&](auto& w) { set(w, 0x8087, 0); });
    mutant("blend factor code 2", "not an adreno_rb_blend_factor", base,
           [&](auto& w) { set(w, 0x8821, 2); });
    mutant("blend factor code 17", "not an adreno_rb_blend_factor", base,
           [&](auto& w) { set(w, 0x8821, 17); });
    mutant("blend opcode 5", "not an a3xx_rb_blend_opcode", base,
           [&](auto& w) { set(w, 0x8821, 5u << 5); });
    mutant("color blend without alpha", "color and alpha blending separately", base,
           [&](auto& w) { set(w, 0x8820, get(0x8820) & ~2u); });
    mutant("logic op", "bits outside", base, [&](auto& w) { set(w, 0x8820, get(0x8820) | 4u); });
    mutant("SP mirror off", "does not mirror RB_MRT_CONTROL", base,
           [&](auto& w) { set(w, 0xaa04, 0); });
    mutant("blending target without its bit", "missing its BLEND_READS_DEST bit", base,
           [&](auto& w) { set(w, 0x8865, get(0x8865) & ~1u); set(w, 0xa989, get(0xa989) & ~1u); });
    mutant("target past the count blends", "past the render target count blends", base,
           [&](auto& w) { set(w, 0x8865, get(0x8865) | 0x10u); set(w, 0xa989, get(0xa989) | 0x10u); });
    mutant("saturated destination factor", "SourceAlphaSaturated", base,
           [&](auto& w) { set(w, 0x8821, (get(0x8821) & ~0x1f00u) | (16u << 8)); });
    mutant("dual-source factor without enable", "dual-source blend factor without", base,
           [&](auto& w) { set(w, 0x8821, (get(0x8821) & ~0x1fu) | 20u); });
    mutant("dual-source enable without factor", "DUAL_COLOR_IN_ENABLE without", base, [&](auto& w) {
        set(w, 0x8865, get(0x8865) | 0x200u);
        set(w, 0xa989, get(0xa989) | 0x200u);
    });
    mutant("SP_BLEND_CNTL differs", "does not mirror RB_BLEND_CNTL", base,
           [&](auto& w) { set(w, 0xa989, get(0xa989) ^ 1u); });
    mutant("counts differ", "disagree on the render target count", base,
           [&](auto& w) { set(w, 0xa98d, 3); });
    mutant("count 9", "out of range", base, [&](auto& w) { set(w, 0x880c, 9); set(w, 0xa98d, 9); });
    mutant("independent blend off", "must set INDEPENDENT_BLEND", base,
           [&](auto& w) { set(w, 0x8865, get(0x8865) & ~0x100u); });
    mutant("scissor coordinate past 14 bits", "bits outside", base,
           [&](auto& w) { set(w, 0x8240, get(0x8240) | 0x4000u); });
    mutant("depth test disagree", "disagree on the depth test", base,
           [&](auto& w) { set(w, 0x8086, 0); });
    mutant("write mask past four bits", "bits outside", base,
           [&](auto& w) { set(w, 0x8820, get(0x8820) | 0x800u); });
    mutant("SP blend enable past eight bits", "bits outside", base,
           [&](auto& w) { set(w, 0xa989, get(0xa989) | 0x8000u); });
    mutant("SP mirror logic op", "bits outside", base,
           [&](auto& w) { set(w, 0xaa04, get(0xaa04) | 0x10u); });

    // What the decoder cannot know: a legal field with another value decodes,
    // and only the comparison with the canonical encoding refuses it.
    const auto benign = [&](const char* name, auto&& mutate) {
        std::vector<uint32_t> words = base.words;
        mutate(words);
        RopRegisters registers;
        std::string error;
        ++mutations;
        if (!decode_rop_stream(words, registers, &error))
            throw std::runtime_error(std::string(name) + ": the decoder refused a legal encoding: " +
                                     error);
        REQUIRE(!validate_rop_stream(words, s, kRopAllGroups, &error));
    };
    benign("another factor", [&](auto& w) { set(w, 0x8821, 0); });
    benign("another write mask", [&](auto& w) {
        set(w, 0x8820, (get(0x8820) & ~0x780u) | 0x80u);
        set(w, 0xaa04, (get(0xaa04) & ~0x780u) | 0x80u);
    });
    benign("another stencil reference", [&](auto& w) { set(w, 0x8887, 0); });
    benign("another guardband", [&](auto& w) { set(w, 0x8205, 0x8080u); });
    benign("another depth bias", [&](auto& w) { set(w, 0x808a, as_bits(2.0f)); });
    benign("another point size", [&](auto& w) { set(w, 0x820b, 32); });
    benign("another point MAX", [&](auto& w) { set(w, 0x820a, 0xffc00001u); });
}

// Every single-bit flip of a full stream: the full validator refuses all of
// them; the count the decoder alone refuses is reported with the results.
void test_bit_sweep()
{
    const RopState s = plain_state();
    const Stream base(s);
    uint64_t flips = 0;
    uint64_t decoder_refusals = 0;
    for (size_t word = 0; word < base.words.size(); ++word) {
        for (uint32_t bit = 0; bit < 32; ++bit) {
            std::vector<uint32_t> words = base.words;
            words[word] ^= 1u << bit;
            RopRegisters registers;
            std::string error;
            ++mutations;
            if (!decode_rop_stream(words, registers, &error))
                ++decoder_refusals;
            if (validate_rop_stream(words, s, kRopAllGroups, &error))
                throw std::runtime_error("the bit " + std::to_string(bit) + " of word " +
                                         std::to_string(word) + " passed the full validator");
            ++flips;
        }
    }
    std::cout << "RESULT bit flips " << flips << ": decoder refuses " << decoder_refusals
              << ", validator refuses " << flips << '\n';
}

// The layout and the enum tables for check_rop_xml.py: `reg`, `field`, `enum`
// and `fmt` rows against a6xx.xml, a6xx_enums.xml and adreno_common.xml.
std::string indexed(const char* path)
{
    std::string out;
    for (const char* at = path; *at; ++at) {
        if (at[0] == '[' && at[1] == 'n' && at[2] == ']') {
            out += "[0]";
            at += 2;
        } else {
            out.push_back(*at);
        }
    }
    return out;
}

void print_registers()
{
    for (const LayoutRow& row : kLayout) {
        const std::string path = indexed(row.path);
        const size_t dot = row.field ? path.rfind('.') : std::string::npos;
        std::cout << "reg " << path.substr(0, dot) << " 0x" << std::hex << row.address << std::dec
                  << '\n';
        if (row.field)
            std::cout << "field " << path.substr(0, dot) << ' ' << row.field << ' '
                      << unsigned(row.low) << ' ' << unsigned(row.low + row.width - 1) << '\n';
    }
    const char* const compare[] = {"FUNC_NEVER",    "FUNC_LESS",     "FUNC_EQUAL",  "FUNC_LEQUAL",
                                   "FUNC_GREATER",  "FUNC_NOTEQUAL", "FUNC_GEQUAL", "FUNC_ALWAYS"};
    const char* const stencil[] = {"STENCIL_KEEP",     "STENCIL_ZERO",       "STENCIL_REPLACE",
                                   "STENCIL_INCR_CLAMP", "STENCIL_DECR_CLAMP", "STENCIL_INVERT",
                                   "STENCIL_INCR_WRAP", "STENCIL_DECR_WRAP"};
    for (uint32_t i = 0; i < 8; ++i) {
        std::cout << "enum adreno_compare_func " << compare[i] << ' ' << i << '\n';
        std::cout << "enum adreno_stencil_op " << stencil[i] << ' ' << i << '\n';
    }
    const struct { const char* mesa; BlendOperation operation; } operations[] = {
        {"BLEND_DST_PLUS_SRC", BlendOperation::Add},
        {"BLEND_SRC_MINUS_DST", BlendOperation::Subtract},
        {"BLEND_DST_MINUS_SRC", BlendOperation::ReverseSubtract},
        {"BLEND_MIN_DST_SRC", BlendOperation::Min},
        {"BLEND_MAX_DST_SRC", BlendOperation::Max}};
    for (const auto& item : operations)
        std::cout << "enum a3xx_rb_blend_opcode " << item.mesa << ' '
                  << operation_code(item.operation) << '\n';
    const struct { const char* mesa; BlendFactor factor; } factors[] = {
        {"FACTOR_ZERO", BlendFactor::Zero},
        {"FACTOR_ONE", BlendFactor::One},
        {"FACTOR_SRC_COLOR", BlendFactor::SourceColor},
        {"FACTOR_ONE_MINUS_SRC_COLOR", BlendFactor::OneMinusSourceColor},
        {"FACTOR_SRC_ALPHA", BlendFactor::SourceAlpha},
        {"FACTOR_ONE_MINUS_SRC_ALPHA", BlendFactor::OneMinusSourceAlpha},
        {"FACTOR_DST_COLOR", BlendFactor::DestinationColor},
        {"FACTOR_ONE_MINUS_DST_COLOR", BlendFactor::OneMinusDestinationColor},
        {"FACTOR_DST_ALPHA", BlendFactor::DestinationAlpha},
        {"FACTOR_ONE_MINUS_DST_ALPHA", BlendFactor::OneMinusDestinationAlpha},
        {"FACTOR_SRC_ALPHA_SATURATE", BlendFactor::SourceAlphaSaturated},
        {"FACTOR_CONSTANT_COLOR", BlendFactor::BlendColor},
        {"FACTOR_ONE_MINUS_CONSTANT_COLOR", BlendFactor::OneMinusBlendColor},
        {"FACTOR_CONSTANT_ALPHA", BlendFactor::BlendAlpha},
        {"FACTOR_ONE_MINUS_CONSTANT_ALPHA", BlendFactor::OneMinusBlendAlpha},
        {"FACTOR_SRC1_COLOR", BlendFactor::Source1Color},
        {"FACTOR_ONE_MINUS_SRC1_COLOR", BlendFactor::OneMinusSource1Color},
        {"FACTOR_SRC1_ALPHA", BlendFactor::Source1Alpha},
        {"FACTOR_ONE_MINUS_SRC1_ALPHA", BlendFactor::OneMinusSource1Alpha}};
    for (const auto& item : factors)
        std::cout << "enum adreno_rb_blend_factor " << item.mesa << ' '
                  << factor_code(item.factor) << '\n';
    std::cout << "enum a3xx_msaa_samples MSAA_ONE 0\nenum a3xx_msaa_samples MSAA_TWO 1\n"
                 "enum a3xx_msaa_samples MSAA_FOUR 2\n";
    std::cout << "enum a6xx_polygon_mode POLYMODE6_LINES " << uint32_t(HwPolygonMode::Lines)
              << "\nenum a6xx_polygon_mode POLYMODE6_TRIANGLES "
              << uint32_t(HwPolygonMode::Triangles) << '\n';
    std::cout << "enum a6xx_ztest_mode A6XX_EARLY_Z " << uint32_t(HwDepthMode::EarlyZ)
              << "\nenum a6xx_ztest_mode A6XX_LATE_Z " << uint32_t(HwDepthMode::LateZ)
              << "\nenum a6xx_ztest_mode A6XX_EARLY_Z_LATE_Z " << uint32_t(HwDepthMode::EarlyZLateZ)
              << '\n';
    std::cout << "enum a3xx_color_swap WZYX 0\nenum a3xx_color_swap WXYZ 1\n";
    std::cout << "enum a5xx_line_mode RECTANGULAR 1\n";
    for (const FormatRow& row : kFormatRows)
        if (row.format_class == FormatClass::None)
            std::cout << "enum a6xx_depth_format " << row.mesa << ' ' << row.adreno << '\n';
    for (const FormatRow& row : kFormatRows)
        if (row.format_class != FormatClass::None)
            std::cout << "fmt " << row.mesa << " 0x" << std::hex << row.adreno << std::dec << '\n';
}

struct Test {
    const char* name;
    void (*run)();
};

const Test kTests[] = {
    {"stream layout", test_stream_layout},
    {"group selection", test_group_selection},
    {"viewport registers", test_viewport_registers},
    {"viewport mapping", test_viewport_mapping},
    {"scissor clamping", test_scissor_clamping},
    {"depth compare", test_depth_compare},
    {"stencil registers", test_stencil_registers},
    {"stencil pixels", test_stencil_pixels},
    {"depth plane", test_depth_plane},
    {"rasterizer and winding", test_rasterizer},
    {"points", test_points},
    {"depth clip", test_depth_clip},
    {"multisampling", test_msaa},
    {"blend table", test_blend_table},
    {"blend pixels", test_blend_pixels},
    {"blend options", test_blend_options},
    {"pixel formats", test_formats},
    {"parameter refusals", test_refusals},
    {"stream mutations", test_stream_mutations},
    {"bit sweep", test_bit_sweep},
};

} // namespace

int main(int argc, char** argv)
{
    if (argc > 1 && std::strcmp(argv[1], "--registers") == 0) {
        print_registers();
        return 0;
    }
    for (const Test& test : kTests) {
        const uint64_t before = checks;
        try {
            test.run();
        } catch (const std::exception& e) {
            std::cout << "RESULT fail " << test.name << ": " << e.what() << '\n';
            std::cerr << "FAIL " << test.name << ": " << e.what() << '\n';
            return 1;
        }
        std::cout << "RESULT pass " << test.name << " checks " << checks - before << '\n';
    }
    std::cout << "RESULT tests " << std::size(kTests) << " checks " << checks << " mutants "
              << mutations << '\n';
    return 0;
}
