/* SPDX-License-Identifier: MIT */
/* Vertex fetch, primitive and draw PM4 for Adreno 830 (Gen8). Register,
 * packet and format numbers are the Mesa cecc0e96 values named in the header;
 * the header parity is the one package/PianoA830/kits/AdrenoPM4 decodes. */
#include "DirectVfdPm4.hpp"
#include "../PacketWriter.hpp"

#include "AdrenoPM4.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace piano::a830::vfd {

namespace {

std::string hex(uint64_t value)
{
    std::string out = "0x";
    for (int shift = 60; shift >= 0; shift -= 4)
        out.push_back("0123456789abcdef"[(value >> shift) & 0xf]);
    return out;
}

[[noreturn]] void refuse(const std::string& what)
{
    throw std::invalid_argument(what);
}

[[noreturn]] void refuse_indexed(const char* what, size_t draw)
{
    refuse(std::string(what) + " (draw " + std::to_string(draw) + ")");
}

struct FormatRow {
    VertexFormat format;
    uint32_t hw_format;
    FormatKind kind;
    uint8_t components;
    uint8_t bytes;
    uint8_t swap;
};

// fd6_format_table.c at cecc0e96: the .vtx (vertex) column, and the swap of
// the same row. The 24 rows of one-component and 2/3/4-component families
// share their hw format; only UChar4Normalized_Bgra swaps (B8G8R8A8 -> WXYZ).
constexpr FormatRow kFormatRows[] = {
    {VertexFormat::UChar2, 0x11, FormatKind::UInt, 2, 1, 0},
    {VertexFormat::UChar3, 0x23, FormatKind::UInt, 3, 1, 0},
    {VertexFormat::UChar4, 0x33, FormatKind::UInt, 4, 1, 0},
    {VertexFormat::Char2, 0x12, FormatKind::SInt, 2, 1, 0},
    {VertexFormat::Char3, 0x24, FormatKind::SInt, 3, 1, 0},
    {VertexFormat::Char4, 0x34, FormatKind::SInt, 4, 1, 0},
    {VertexFormat::UChar2Normalized, 0x0f, FormatKind::Unorm, 2, 1, 0},
    {VertexFormat::UChar3Normalized, 0x21, FormatKind::Unorm, 3, 1, 0},
    {VertexFormat::UChar4Normalized, 0x30, FormatKind::Unorm, 4, 1, 0},
    {VertexFormat::Char2Normalized, 0x10, FormatKind::Snorm, 2, 1, 0},
    {VertexFormat::Char3Normalized, 0x22, FormatKind::Snorm, 3, 1, 0},
    {VertexFormat::Char4Normalized, 0x32, FormatKind::Snorm, 4, 1, 0},
    {VertexFormat::UShort2, 0x46, FormatKind::UInt, 2, 2, 0},
    {VertexFormat::UShort3, 0x5b, FormatKind::UInt, 3, 2, 0},
    {VertexFormat::UShort4, 0x63, FormatKind::UInt, 4, 2, 0},
    {VertexFormat::Short2, 0x47, FormatKind::SInt, 2, 2, 0},
    {VertexFormat::Short3, 0x5c, FormatKind::SInt, 3, 2, 0},
    {VertexFormat::Short4, 0x64, FormatKind::SInt, 4, 2, 0},
    {VertexFormat::UShort2Normalized, 0x43, FormatKind::Unorm, 2, 2, 0},
    {VertexFormat::UShort3Normalized, 0x58, FormatKind::Unorm, 3, 2, 0},
    {VertexFormat::UShort4Normalized, 0x60, FormatKind::Unorm, 4, 2, 0},
    {VertexFormat::Short2Normalized, 0x44, FormatKind::Snorm, 2, 2, 0},
    {VertexFormat::Short3Normalized, 0x59, FormatKind::Snorm, 3, 2, 0},
    {VertexFormat::Short4Normalized, 0x61, FormatKind::Snorm, 4, 2, 0},
    {VertexFormat::Half2, 0x45, FormatKind::Half, 2, 2, 0},
    {VertexFormat::Half3, 0x5a, FormatKind::Half, 3, 2, 0},
    {VertexFormat::Half4, 0x62, FormatKind::Half, 4, 2, 0},
    {VertexFormat::Float, 0x4a, FormatKind::Float, 1, 4, 0},
    {VertexFormat::Float2, 0x67, FormatKind::Float, 2, 4, 0},
    {VertexFormat::Float3, 0x74, FormatKind::Float, 3, 4, 0},
    {VertexFormat::Float4, 0x82, FormatKind::Float, 4, 4, 0},
    {VertexFormat::Int, 0x4c, FormatKind::SInt, 1, 4, 0},
    {VertexFormat::Int2, 0x69, FormatKind::SInt, 2, 4, 0},
    {VertexFormat::Int3, 0x73, FormatKind::SInt, 3, 4, 0},
    {VertexFormat::Int4, 0x84, FormatKind::SInt, 4, 4, 0},
    {VertexFormat::UInt, 0x4b, FormatKind::UInt, 1, 4, 0},
    {VertexFormat::UInt2, 0x68, FormatKind::UInt, 2, 4, 0},
    {VertexFormat::UInt3, 0x72, FormatKind::UInt, 3, 4, 0},
    {VertexFormat::UInt4, 0x83, FormatKind::UInt, 4, 4, 0},
    {VertexFormat::Int1010102Normalized, 0x39, FormatKind::PackedSnorm1010102, 4, 1, 0},
    {VertexFormat::UInt1010102Normalized, 0x36, FormatKind::PackedUnorm1010102, 4, 1, 0},
    {VertexFormat::UChar4NormalizedBgra, 0x30, FormatKind::Unorm, 4, 1, 1},
    {VertexFormat::UChar, 0x05, FormatKind::UInt, 1, 1, 0},
    {VertexFormat::Char, 0x06, FormatKind::SInt, 1, 1, 0},
    {VertexFormat::UCharNormalized, 0x03, FormatKind::Unorm, 1, 1, 0},
    {VertexFormat::CharNormalized, 0x04, FormatKind::Snorm, 1, 1, 0},
    {VertexFormat::UShort, 0x18, FormatKind::UInt, 1, 2, 0},
    {VertexFormat::Short, 0x19, FormatKind::SInt, 1, 2, 0},
    {VertexFormat::UShortNormalized, 0x15, FormatKind::Unorm, 1, 2, 0},
    {VertexFormat::ShortNormalized, 0x16, FormatKind::Snorm, 1, 2, 0},
    {VertexFormat::Half, 0x17, FormatKind::Half, 1, 2, 0},
    // VTC(R11G11B10_FLOAT, 11_11_10_FLOAT, WZYX): three unsigned floats in one word, R in bits 10:0.
    {VertexFormat::FloatRG11B10, 0x42, FormatKind::PackedFloat111110, 3, 4, 0},
};

const FormatRow* find_row(VertexFormat format)
{
    for (const FormatRow& row : kFormatRows)
        if (row.format == format)
            return &row;
    return nullptr;
}

} // namespace

// PKT7: count [13:0] with odd parity at bit 15, opcode [22:16] with odd
// parity at bit 23. PKT4: count [6:0] with odd parity at bit 7, register
// [25:8] with odd parity at bit 27. Both equal the kit's builders.
uint32_t pkt7_header(uint32_t opcode, uint32_t payload_words)
{
    return 0x70000000u | payload_words | (((std::popcount(payload_words) + 1) & 1) << 15) |
           (opcode << 16) | (((std::popcount(opcode) + 1) & 1) << 23);
}

uint32_t pkt4_header(uint32_t reg, uint32_t payload_words)
{
    return 0x40000000u | payload_words | (((std::popcount(payload_words) + 1) & 1) << 7) |
           (reg << 8) | (((std::popcount(reg) + 1) & 1) << 27);
}

FormatInfo format_info(VertexFormat format) noexcept
{
    FormatInfo info;
    const FormatRow* row = find_row(format);
    if (!row)
        return info;
    info.hw_format = row->hw_format;
    info.swap = row->swap;
    info.components = row->components;
    info.bytes = row->bytes;
    info.size = row->kind == FormatKind::PackedFloat111110 ? 4u : uint32_t(row->components) * row->bytes;
    info.kind = row->kind;
    info.is_int = row->kind == FormatKind::UInt || row->kind == FormatKind::SInt;
    return info;
}

bool vertex_format_supported(VertexFormat format) noexcept
{
    return find_row(format) != nullptr;
}

const char* format_name(VertexFormat format) noexcept
{
    switch (format) {
    case VertexFormat::kInvalid: return "Invalid";
    case VertexFormat::UChar2: return "UChar2";
    case VertexFormat::UChar3: return "UChar3";
    case VertexFormat::UChar4: return "UChar4";
    case VertexFormat::Char2: return "Char2";
    case VertexFormat::Char3: return "Char3";
    case VertexFormat::Char4: return "Char4";
    case VertexFormat::UChar2Normalized: return "UChar2Normalized";
    case VertexFormat::UChar3Normalized: return "UChar3Normalized";
    case VertexFormat::UChar4Normalized: return "UChar4Normalized";
    case VertexFormat::Char2Normalized: return "Char2Normalized";
    case VertexFormat::Char3Normalized: return "Char3Normalized";
    case VertexFormat::Char4Normalized: return "Char4Normalized";
    case VertexFormat::UShort2: return "UShort2";
    case VertexFormat::UShort3: return "UShort3";
    case VertexFormat::UShort4: return "UShort4";
    case VertexFormat::Short2: return "Short2";
    case VertexFormat::Short3: return "Short3";
    case VertexFormat::Short4: return "Short4";
    case VertexFormat::UShort2Normalized: return "UShort2Normalized";
    case VertexFormat::UShort3Normalized: return "UShort3Normalized";
    case VertexFormat::UShort4Normalized: return "UShort4Normalized";
    case VertexFormat::Short2Normalized: return "Short2Normalized";
    case VertexFormat::Short3Normalized: return "Short3Normalized";
    case VertexFormat::Short4Normalized: return "Short4Normalized";
    case VertexFormat::Half2: return "Half2";
    case VertexFormat::Half3: return "Half3";
    case VertexFormat::Half4: return "Half4";
    case VertexFormat::Float: return "Float";
    case VertexFormat::Float2: return "Float2";
    case VertexFormat::Float3: return "Float3";
    case VertexFormat::Float4: return "Float4";
    case VertexFormat::Int: return "Int";
    case VertexFormat::Int2: return "Int2";
    case VertexFormat::Int3: return "Int3";
    case VertexFormat::Int4: return "Int4";
    case VertexFormat::UInt: return "UInt";
    case VertexFormat::UInt2: return "UInt2";
    case VertexFormat::UInt3: return "UInt3";
    case VertexFormat::UInt4: return "UInt4";
    case VertexFormat::Int1010102Normalized: return "Int1010102Normalized";
    case VertexFormat::UInt1010102Normalized: return "UInt1010102Normalized";
    case VertexFormat::UChar4NormalizedBgra: return "UChar4Normalized_BGRA";
    case VertexFormat::UChar: return "UChar";
    case VertexFormat::Char: return "Char";
    case VertexFormat::UCharNormalized: return "UCharNormalized";
    case VertexFormat::CharNormalized: return "CharNormalized";
    case VertexFormat::UShort: return "UShort";
    case VertexFormat::Short: return "Short";
    case VertexFormat::UShortNormalized: return "UShortNormalized";
    case VertexFormat::ShortNormalized: return "ShortNormalized";
    case VertexFormat::Half: return "Half";
    case VertexFormat::FloatRG11B10: return "FloatRG11B10";
    case VertexFormat::FloatRGB9E5: return "FloatRGB9E5";
    }
    return "?";
}

std::span<const VertexFormat> supported_vertex_formats() noexcept
{
    static constexpr VertexFormat formats[] = {
        VertexFormat::UChar2, VertexFormat::UChar3, VertexFormat::UChar4,
        VertexFormat::Char2, VertexFormat::Char3, VertexFormat::Char4,
        VertexFormat::UChar2Normalized, VertexFormat::UChar3Normalized, VertexFormat::UChar4Normalized,
        VertexFormat::Char2Normalized, VertexFormat::Char3Normalized, VertexFormat::Char4Normalized,
        VertexFormat::UShort2, VertexFormat::UShort3, VertexFormat::UShort4,
        VertexFormat::Short2, VertexFormat::Short3, VertexFormat::Short4,
        VertexFormat::UShort2Normalized, VertexFormat::UShort3Normalized, VertexFormat::UShort4Normalized,
        VertexFormat::Short2Normalized, VertexFormat::Short3Normalized, VertexFormat::Short4Normalized,
        VertexFormat::Half2, VertexFormat::Half3, VertexFormat::Half4,
        VertexFormat::Float, VertexFormat::Float2, VertexFormat::Float3, VertexFormat::Float4,
        VertexFormat::Int, VertexFormat::Int2, VertexFormat::Int3, VertexFormat::Int4,
        VertexFormat::UInt, VertexFormat::UInt2, VertexFormat::UInt3, VertexFormat::UInt4,
        VertexFormat::Int1010102Normalized, VertexFormat::UInt1010102Normalized,
        VertexFormat::UChar4NormalizedBgra,
        VertexFormat::UChar, VertexFormat::Char, VertexFormat::UCharNormalized, VertexFormat::CharNormalized,
        VertexFormat::UShort, VertexFormat::Short, VertexFormat::UShortNormalized, VertexFormat::ShortNormalized,
        VertexFormat::Half, VertexFormat::FloatRG11B10,
    };
    static_assert(std::size(formats) == std::size(kFormatRows));
    return formats;
}

uint32_t index_size(IndexType type) noexcept
{
    return type == IndexType::UInt16 ? 2 : type == IndexType::UInt32 ? 4 : 0;
}

uint32_t restart_index(IndexType type) noexcept
{
    return type == IndexType::UInt16 ? 0xffffu : type == IndexType::UInt32 ? 0xffffffffu : 0;
}

bool valid_gpu_range(uint64_t iova, uint64_t byte_size, uint32_t alignment) noexcept
{
    return iova && byte_size && !(iova % alignment) && iova < kIovaLimit &&
           byte_size <= kIovaLimit - iova;
}

namespace {

// The end of an attribute inside its vertex: offset plus the bytes of one fetch.
uint64_t attribute_end(const VertexAttribute& attr, const FormatInfo& info)
{
    return uint64_t(attr.offset) + info.size;
}

// What the encoder needs from a state that passed every check.
struct Plan {
    uint32_t slot_count = 0;      // VFD decodes: one per attribute location
    uint32_t binding_count = 0;   // vertex buffers written
    std::array<uint8_t, kMaxAttributes> writemask{};
};

struct RegisterUse {
    uint32_t first;
    uint32_t count;
    int kind; // >= 0: attribute index; -1: vertex_id; -2: instance_id
};

// One VS input register range per input: two inputs on one range is a bug.
void check_registers(const VertexState& state)
{
    std::array<RegisterUse, kMaxAttributes + 2> uses{};
    size_t count = 0;
    for (uint32_t i = 0; i < kMaxAttributes; ++i)
        if (state.attributes[i].enabled)
            uses[count++] = {state.attributes[i].shader_regid, 4, int(i)};
    const SystemValues& sys = state.system_values;
    if (sys.vertex_id)
        uses[count++] = {sys.vertex_id_regid, 1, -1};
    if (sys.instance_id)
        uses[count++] = {sys.instance_id_regid, 1, -2};
    std::sort(uses.begin(), uses.begin() + count,
              [](const RegisterUse& a, const RegisterUse& b) { return a.first < b.first; });
    auto use_name = [](int kind) -> std::string {
        if (kind >= 0)
            return "attribute " + std::to_string(kind);
        return kind == -1 ? "vertex_id" : "instance_id";
    };
    for (size_t i = 1; i < count; ++i) {
        if (uses[i].first < uses[i - 1].first + uses[i - 1].count)
            refuse(use_name(uses[i].kind) + " overlaps " + use_name(uses[i - 1].kind) + " on r" +
                   std::to_string(uses[i].first >> 3));
    }
}

// The most a draw can fetch: vertex number + base, instance number + base.
struct Bounds {
    uint64_t fetch_max = 0;
    uint64_t instance_max = 0;
};

Bounds check_draw(const VertexState& state, const Draw& draw, size_t at)
{
    switch (draw.index_type) {
    case IndexType::None:
    case IndexType::UInt16:
    case IndexType::UInt32: break;
    default: refuse_indexed("index type is not None, UInt16 or UInt32", at);
    }
    switch (draw.primitive) {
    case PrimitiveType::Point:
    case PrimitiveType::Line:
    case PrimitiveType::LineStrip:
    case PrimitiveType::Triangle:
    case PrimitiveType::TriangleStrip: break;
    default: refuse_indexed("primitive is not Point, Line, LineStrip, Triangle or TriangleStrip", at);
    }
    const bool metal_indirect = draw.indirect && draw.indirect_multi;
    if (!metal_indirect && !draw.instance_count)
        refuse_indexed("has no instances", at);

    const bool indexed = draw.index_type != IndexType::None;
    if (draw.runtime_index_bounds && (!indexed || draw.indirect))
        refuse_indexed("live index bounds require a direct indexed draw", at);
    uint32_t max_indices = 0;
    if (indexed) {
        const uint32_t size = index_size(draw.index_type);
        if (!valid_gpu_range(state.index_buffer.iova, state.index_buffer.byte_size, size))
            refuse_indexed("index buffer is not a range aligned to its index size below 2^48", at);
        if (state.index_buffer.byte_size / size > 0xffffffffull)
            refuse_indexed("index buffer holds more indices than MAX_INDICES", at);
        max_indices = uint32_t(state.index_buffer.byte_size / size);
        if (!draw.runtime_index_bounds && draw.max_index > restart_index(draw.index_type))
            refuse_indexed("max_index is larger than the index type holds", at);
    }

    Bounds bounds;
    if (draw.indirect) {
        if (draw.base_vertex || draw.base_instance || draw.first_index)
            refuse_indexed("indirect draw carries base values: they are read from memory", at);
        if (state.system_values.base_vertex || state.system_values.base_instance)
            refuse_indexed("base_vertex or base_instance inputs need CP_DRAW_INDIRECT_MULTI", at);
        const uint32_t bytes = (indexed ? 16 : 12) + (metal_indirect ? 4 : 0);
        const GpuRange& args = state.indirect_args;
        if (!args.iova || args.iova >= kIovaLimit || !args.byte_size ||
            args.byte_size > kIovaLimit - args.iova)
            refuse_indexed("indirect arguments are not a range below 2^48", at);
        if ((args.iova + draw.args_offset) % 4)
            refuse_indexed("indirect arguments offset is not 4-byte aligned", at);
        if (uint64_t(draw.args_offset) + bytes > args.byte_size)
            refuse_indexed("indirect arguments end past their buffer", at);
        if (metal_indirect)
            return bounds;
        if (indexed) {
            if (draw.vertex_count)
                refuse_indexed("an indirect indexed draw bounds its fetches with max_index", at);
            bounds.fetch_max = draw.max_index;
        } else {
            if (!draw.vertex_count)
                refuse_indexed("an indirect draw needs the most vertices it can name", at);
            bounds.fetch_max = uint64_t(draw.vertex_count) - 1;
        }
        bounds.instance_max = uint64_t(draw.instance_count) - 1;
    } else {
        if (!draw.vertex_count)
            refuse_indexed("has no vertices", at);
        // A count that is not a whole number of primitives is Metal's to draw, not to refuse:
        // the complete primitives are drawn and the incomplete one dropped (measured on the
        // system device with API validation: a triangle list of four, a line list of three and
        // a triangle strip of two complete without error). The PC drops the incomplete
        // primitive, as it does for Turnip; the fetch bound below keeps the requested count.
        if (!indexed) {
            if (draw.first_index || draw.max_index)
                refuse_indexed("is not indexed but names index fields", at);
            bounds.fetch_max = uint64_t(draw.base_vertex) + draw.vertex_count - 1;
        } else {
            if (uint64_t(draw.first_index) + draw.vertex_count > max_indices)
                refuse_indexed("index count runs past the index buffer", at);
            if (!draw.runtime_index_bounds)
                bounds.fetch_max = uint64_t(draw.max_index) + draw.base_vertex;
        }
        bounds.instance_max = uint64_t(draw.base_instance) + draw.instance_count - 1;
    }
    return bounds;
}

Plan plan_state(const VertexState& state)
{
    Plan plan;
    std::array<uint64_t, kMaxBindings> attrib_end{};
    std::array<bool, kMaxBindings> referenced{};

    auto vb_name = [](uint32_t idx) { return "vertex buffer " + std::to_string(idx); };
    auto attr_name = [](uint32_t idx) { return "attribute " + std::to_string(idx); };

    for (uint32_t i = 0; i < kMaxBindings; ++i) {
        const VertexBuffer& buffer = state.buffers[i];
        if (!buffer.bound)
            continue;
        if (!buffer.iova || !buffer.byte_size || buffer.iova >= kIovaLimit ||
            buffer.byte_size > kIovaLimit - buffer.iova)
            refuse(vb_name(i) + " is not a non-empty range below 2^48");
        if (buffer.byte_size > 0xffffffffu)
            refuse(vb_name(i) + " is longer than the 32-bit VFD_FETCH_SIZE");
        if (buffer.stride > kMaxStride)
            refuse(vb_name(i) + " stride does not fit VFD_BINDING_STRIDE");
        switch (buffer.step_function) {
        case StepFunction::Constant: break;   // fetched once: the stream gets stride 0, whatever Metal's layout says
        case StepFunction::PerVertex: break;
        case StepFunction::PerInstance:
            if (!buffer.step_rate)
                refuse(vb_name(i) + " has a per-instance step rate of zero");
            break;
        default: refuse(vb_name(i) + " step function is not Constant, PerVertex or PerInstance");
        }
        plan.binding_count = std::max(plan.binding_count, i + 1);
    }

    for (uint32_t i = 0; i < kMaxAttributes; ++i) {
        const VertexAttribute& attr = state.attributes[i];
        if (!attr.enabled)
            continue;
        if (!vertex_format_supported(attr.format))
            refuse(attr_name(i) + ": " + format_name(attr.format) + " has no Gen8 vertex fetch");
        const FormatInfo info = format_info(attr.format);
        if (attr.offset > kMaxAttributeOffset)
            refuse(attr_name(i) + " offset does not fit VFD_DECODE OFFSET");
        const VertexBuffer& buffer = state.buffers[attr.buffer_index];
        if (!buffer.bound)
            refuse(attr_name(i) + " reads the unbound " + vb_name(attr.buffer_index));
        const uint64_t end = attribute_end(attr, info);
        if (end > buffer.byte_size)
            refuse(attr_name(i) + " ends past its " + vb_name(attr.buffer_index));
        // An attribute may be wider than the stride (consecutive vertices overlap), as Metal and Vulkan allow
        // (tu_pipeline.cc tu6_emit_vertex_input has no such check): each draw's last fetch is bounded below.
        // a3xx_regid: register * 8 + component. A VS input starts at .x.
        if (attr.shader_regid % 8 || attr.shader_regid + 4 > kRegisters)
            refuse(attr_name(i) + " shader_regid is not the x component of a register below r32");
        // The VS may read more components than the format has (a float4 from an RG32F stream): as Turnip does
        // (tu_shader.cc tu6_emit_vertex_input: VFD_DEST_CNTL writemask = the VS input compmask, whatever the
        // VFD_DECODE format), the write mask is the shader's and the fetch supplies 0 for missing y/z and 1 for w.
        const uint32_t full = (1u << info.components) - 1;
        const uint32_t mask = attr.used_mask ? attr.used_mask : full;
        if (mask & ~0xfu)
            refuse(attr_name(i) + " used_mask names more than four components");
        plan.writemask[i] = uint8_t(mask);
        plan.slot_count = std::max(plan.slot_count, i + 1);
        referenced[attr.buffer_index] = true;
        attrib_end[attr.buffer_index] = std::max(attrib_end[attr.buffer_index], end);
    }

    const SystemValues& sys = state.system_values;
    if (sys.vertex_id && sys.vertex_id_regid >= kRegisters)
        refuse("vertex_id_regid does not fit the 8-bit REGID4VTX field");
    if (sys.instance_id && sys.instance_id_regid >= kRegisters)
        refuse("instance_id_regid does not fit the 8-bit REGID4INST field");
    if ((sys.base_vertex || sys.base_instance) && sys.base_params_offset > kMaxBaseParamsOffset)
        refuse("base parameters: VS constant offset does not fit CP_LOAD_STATE6 DST_OFF");
    check_registers(state);

    for (size_t at = 0; at < state.draws.size(); ++at) {
        const Draw& draw = state.draws[at];
        const Bounds bounds = check_draw(state, draw, at);
        // The CP reads mutable arguments at execution. An earlier CPU snapshot
        // cannot prove their bounds. Use the index and vertex ranges sent to
        // hardware, which were checked above and are encoded with their sizes.
        if (draw.indirect && draw.indirect_multi)
            continue;
        for (uint32_t i = 0; i < kMaxBindings; ++i) {
            if (!referenced[i])
                continue;
            const VertexBuffer& buffer = state.buffers[i];
            uint64_t need = attrib_end[i];
            // For live indices only the VFD knows the effective vertex number,
            // including the base vertex. Its binding carries the mapped byte
            // range. The instance range is still known on the CPU.
            if (buffer.step_function == StepFunction::PerVertex && !draw.runtime_index_bounds)
                need += bounds.fetch_max * buffer.stride;
            else if (buffer.step_function == StepFunction::PerInstance)
                need += (bounds.instance_max / buffer.step_rate) * buffer.stride;
            if (need > buffer.byte_size)
                refuse("draw " + std::to_string(at) + ": vertex buffer " + std::to_string(i) +
                       " is fetched past its end (" + hex(need) + " > " + hex(buffer.byte_size) + ")");
        }
    }
    return plan;
}

uint32_t low(uint64_t value) { return uint32_t(value); }
uint32_t high(uint64_t value) { return uint32_t(value >> 32); }

bool is_indexed(const Draw& draw) { return draw.index_type != IndexType::None; }

// vgt_draw_initiator_a4xx: pc_di_primtype, pc_di_src_sel (DMA for an index
// buffer, AUTO_INDEX otherwise), USE_VISIBILITY as Turnip's draws have it,
// and a4xx_index_size (16 bit 1, 32 bit 2).
uint32_t draw_initiator(const Draw& draw)
{
    uint32_t primtype;
    switch (draw.primitive) {
    case PrimitiveType::Point: primtype = 9; break;             // DI_PT_POINTLIST
    case PrimitiveType::Line: primtype = 2; break;              // DI_PT_LINELIST
    case PrimitiveType::LineStrip: primtype = 3; break;         // DI_PT_LINESTRIP
    case PrimitiveType::Triangle: primtype = 4; break;          // DI_PT_TRILIST
    case PrimitiveType::TriangleStrip: primtype = 6; break;     // DI_PT_TRISTRIP
    default: primtype = 0;
    }
    const uint32_t source = is_indexed(draw) ? 0 : 2;           // DMA, AUTO_INDEX
    const uint32_t size = !is_indexed(draw) ? 0 : draw.index_type == IndexType::UInt16 ? 1 : 2;
    return primtype | source << 6 | 1u << 8 | size << 10;
}

void emit_stream(detail::PacketWriter w, const VertexState& state, const Plan& plan,
                 const ShaderRegisters* shader = nullptr)
{
    const SystemValues& sys = state.system_values;
    w.packet(kOpcodeWaitForIdle);

    const uint32_t sidebands = (sys.vertex_id ? 1u : 0u) + (sys.instance_id ? 1u : 0u);
    const std::array<uint32_t, 7> cntl = {
        // FETCH_CNT and DECODE_CNT: both the decode count, as Turnip writes them.
        plan.slot_count | plan.slot_count << 8,
        shader ? shader->system_values :
            (sys.vertex_id ? sys.vertex_id_regid : kInvalidRegid) |
                (sys.instance_id ? sys.instance_id_regid : kInvalidRegid) << 8 |
                kInvalidRegid << 16 | kInvalidRegid << 24,
        0x0000f8f8u,   // no tessellation header
        0xf8f8f8f8u,   // no domain shader inputs
        0x000000f8u,   // no domain view id
        0x0000f8f8u,   // no geometry shader header
        0,             // no primitive id for the fragment shader
    };
    w.registers(kRegVfdCntl, cntl);
    w.registers(kRegPcVsInputCntl, std::array<uint32_t, 1>{plan.slot_count | sidebands << 6});
    if (plan.slot_count) {
        std::array<uint32_t, kMaxAttributes> dest{};
        std::array<uint32_t, kMaxAttributes * 2> decode{};
        for (uint32_t i = 0; i < plan.slot_count; ++i) {
            const VertexAttribute& attr = state.attributes[i];
            if (!attr.enabled) {
                // Turnip's unused location: a zero fetch and a zero write mask.
                dest[i] = (shader ? shader->destinations[i] : kInvalidRegid) << 4;
                decode[2 * i] = 0;
                decode[2 * i + 1] = 0;
                continue;
            }
            const VertexBuffer& buffer = state.buffers[attr.buffer_index];
            const FormatInfo info = format_info(attr.format);
            const bool instanced = buffer.step_function == StepFunction::PerInstance;
            dest[i] = plan.writemask[i] | (shader ? shader->destinations[i] : attr.shader_regid) << 4;
            decode[2 * i] = attr.buffer_index | attr.offset << 5 |
                            (instanced ? 1u << 17 : 0u) | info.hw_format << 20 |
                            info.swap << 28 | 1u << 30 | (info.is_int ? 0u : 1u << 31);
            decode[2 * i + 1] = instanced ? buffer.step_rate : 1u;
        }
        w.registers(kRegVfdDestCntl, std::span(dest).first(plan.slot_count));
        w.registers(kRegVfdDecode, std::span(decode).first(plan.slot_count * 2));
    }
    w.registers(kRegVfdModeCntl, std::array<uint32_t, 1>{3});   // base vertex, base instance

    for (uint32_t i = 0; i < plan.binding_count; ++i) {
        const VertexBuffer& buffer = state.buffers[i];
        const uint32_t reg = kRegVfdVertexBuffer + 4 * i;
        if (buffer.bound) {
            w.registers(reg, std::array<uint32_t, 3>{low(buffer.iova), high(buffer.iova),
                                                       uint32_t(buffer.byte_size)});
            w.registers(reg + 3, std::array<uint32_t, 1>{
                buffer.step_function == StepFunction::Constant ? 0u : buffer.stride});
        } else {
            w.registers(reg, std::array<uint32_t, 3>{0, 0, 0});
            w.registers(reg + 3, std::array<uint32_t, 1>{0});
        }
    }

    for (const Draw& draw : state.draws) {
        const bool indexed = is_indexed(draw);
        const uint32_t initiator = draw_initiator(draw);
        // PC_CNTL is the same dword in both registers, before every draw:
        // Turnip re-emits it because blits change it.
        const uint32_t pc = (indexed && state.primitive_restart ? 1u : 0u) |
                            (state.provoking_vertex_last ? 2u : 0u);
        w.registers(kRegPcCntl, std::array<uint32_t, 1>{pc});
        w.registers(kRegVpcPcCntl, std::array<uint32_t, 1>{pc});
        w.registers(kRegPcRestartIndex, std::array<uint32_t, 1>{restart_index(draw.index_type)});

        if (draw.indirect) {
            // The indirect opcodes do not wait for a WFI on every firmware
            // (Turnip's draw_wfm): wait for ME before the parameters are read.
            w.packet(kOpcodeWaitForMe);
            const uint64_t args = state.indirect_args.iova + draw.args_offset;
            if (draw.indirect_multi && indexed) {
                // INDIRECT_OP_INDEXED, draw count 1, with no ir3 driver-const
                // destination. Direct fills Metal's shader data separately.
                w.packet(kOpcodeDrawIndirectMulti, {initiator, 4, 1,
                    low(state.index_buffer.iova), high(state.index_buffer.iova),
                    uint32_t(state.index_buffer.byte_size / index_size(draw.index_type)),
                    low(args), high(args), 20});
            } else if (draw.indirect_multi) {
                // INDIRECT_OP_NORMAL.
                w.packet(kOpcodeDrawIndirectMulti, {initiator, 2, 1, low(args), high(args), 16});
            } else if (indexed) {
                w.packet(kOpcodeDrawIndxIndirect, {initiator, low(state.index_buffer.iova),
                                                   high(state.index_buffer.iova),
                                                   uint32_t(state.index_buffer.byte_size /
                                                            index_size(draw.index_type)),
                                                   low(args), high(args)});
            } else {
                w.packet(kOpcodeDrawIndirect, {initiator, low(args), high(args)});
            }
            continue;
        }
        w.registers(kRegVfdIndexOffset, std::array<uint32_t, 2>{draw.base_vertex, draw.base_instance});
        if (sys.base_vertex || sys.base_instance) {
            // The VS driver parameters {0, base_vertex, base_instance, 0}:
            // ST6_CONSTANTS, SS6_DIRECT, SB6_VS_SHADER, one vec4.
            w.packet(kOpcodeLoadState6Geom,
                     {sys.base_params_offset | 1u << 14 | 8u << 18 | 1u << 22, 0, 0, 0,
                      draw.base_vertex, draw.base_instance, 0});
        }
        if (indexed) {
            w.packet(kOpcodeDrawIndxOffset, {initiator, draw.instance_count, draw.vertex_count,
                                             draw.first_index, low(state.index_buffer.iova),
                                             high(state.index_buffer.iova),
                                             uint32_t(state.index_buffer.byte_size /
                                                      index_size(draw.index_type))});
        } else {
            w.packet(kOpcodeDrawIndxOffset, {initiator, draw.instance_count, draw.vertex_count});
        }
    }
}

std::vector<uint32_t> build_stream(const VertexState& state, const Plan& plan)
{
    std::vector<uint32_t> words;
    words.reserve(13 + (plan.slot_count ? (2 + 3 * plan.slot_count) : 0) +
                  plan.binding_count * 6 + state.draws.size() * 25);
    emit_stream(detail::PacketWriter(words), state, plan);
    return words;
}

} // namespace

std::vector<uint32_t> encode_vfd_stream(const VertexState& state)
{
    // plan_state() enforces every input/range/register invariant before any
    // PM4 word is emitted. Full decode+re-encode self-validation remains
    // available via validate_vfd_stream() for tests.
    return build_stream(state, plan_state(state));
}

void encode_vfd_stream(detail::PacketWriter out, const VertexState& state, const ShaderRegisters& registers)
{
    emit_stream(out, state, plan_state(state), &registers);
}

namespace {

bool fail(std::string* error, const std::string& what)
{
    if (error)
        *error = what;
    return false;
}

// The first word whose header the kit would not rebuild: for the message.
size_t bad_header(std::span<const uint32_t> words)
{
    size_t at = 0;
    while (at < words.size()) {
        uint32_t rebuilt = 0;
        bool ok = false;
        if ((words[at] >> 28) == 4)
            ok = AdrenoPM4Type4((words[at] >> 8) & 0x3ffff, words[at] & 127, &rebuilt) ==
                  AdrenoPM4Success;
        else if ((words[at] >> 28) == 7)
            ok = AdrenoPM4Type7((words[at] >> 16) & 127, words[at] & 0x3fff, &rebuilt) ==
                  AdrenoPM4Success;
        if (!ok || rebuilt != words[at])
            return at;
        const uint32_t payload = (words[at] >> 28) == 4 ? words[at] & 127 : words[at] & 0x3fff;
        at += 1 + payload;   // the kit stops on the first wrong or short header
    }
    return words.size();
}

uint64_t qword(const uint32_t* words) { return words[0] | uint64_t(words[1]) << 32; }

// The format table row a decode register names.
bool format_from_hw(uint32_t hw_format, uint32_t swap, FormatInfo* info)
{
    for (const FormatRow& row : kFormatRows) {
        if (row.hw_format == hw_format && row.swap == swap) {
            *info = format_info(row.format);
            return true;
        }
    }
    return false;
}

// One register write into the image. False when the register is not ours.
bool store(VfdRegisters& image, uint32_t reg, uint32_t value)
{
    if (reg >= kRegVfdCntl && reg < kRegVfdCntl + 7) {
        image.cntl[reg - kRegVfdCntl] = value;
        return true;
    }
    if (reg == kRegVfdModeCntl) {
        image.mode_cntl = value;
        return true;
    }
    if (reg == kRegVfdIndexOffset) {
        image.index_offset = value;
        return true;
    }
    if (reg == kRegVfdIndexOffset + 1) {
        image.instance_start_offset = value;
        return true;
    }
    if (reg >= kRegVfdVertexBuffer && reg < kRegVfdVertexBuffer + 4 * kFetchSlots) {
        const uint32_t offset = reg - kRegVfdVertexBuffer;
        VfdRegisters::Binding& binding = image.binding[offset / 4];
        switch (offset % 4) {
        case 0: binding.base = (binding.base & 0xffffffff00000000ull) | value; break;
        case 1: binding.base = (binding.base & 0xffffffffull) | uint64_t(value) << 32; break;
        case 2: binding.size = value;
            break;
        case 3: binding.stride = value;
            break;
        }
        return true;
    }
    if (reg >= kRegVfdDecode && reg < kRegVfdDecode + 2 * kFetchSlots) {
        const uint32_t offset = reg - kRegVfdDecode;
        (offset % 2 ? image.decode[offset / 2].step_rate : image.decode[offset / 2].instr) = value;
        return true;
    }
    if (reg >= kRegVfdDestCntl && reg < kRegVfdDestCntl + kFetchSlots) {
        image.decode[reg - kRegVfdDestCntl].dest = value;
        return true;
    }
    if (reg == kRegPcCntl) {
        image.pc_cntl = value;
        return true;
    }
    if (reg == kRegPcVsInputCntl) {
        image.pc_vs_input_cntl = value;
        return true;
    }
    if (reg == kRegPcRestartIndex) {
        image.restart_index = value;
        return true;
    }
    if (reg == kRegVpcPcCntl) {
        image.vpc_pc_cntl = value;
        return true;
    }
    return false;
}

// The rules of a register image: every field fits, every fetch a decode can
// make starts in a binding that is a non-empty range below 2^48.
bool check_image(const VfdRegisters& regs, std::string* error)
{
    if (regs.cntl[0] & ~0x3f3fu)
        return fail(error, "VFD_CNTL_0 has bits outside FETCH_CNT and DECODE_CNT");
    if (regs.pc_vs_input_cntl & ~0x1ffu)
        return fail(error, "PC_VS_INPUT_CNTL has bits outside INSTR_CNT and SIDEBAND_CNT");
    if (regs.mode_cntl & ~3u)
        return fail(error, "VFD_MODE_CNTL has bits outside VERTEX and INSTANCE");
    if (regs.pc_cntl & ~0xfu)
        return fail(error, "PC_CNTL has bits outside its four switches");

    const uint32_t decodes = (regs.cntl[0] >> 8) & 0x3fu;
    if (decodes > kMaxAttributes)
        return fail(error, "VFD_CNTL_0 DECODE_CNT is over 31");
    for (uint32_t slot = 0; slot < decodes; ++slot) {
        const VfdRegisters::Decode& decode = regs.decode[slot];
        const std::string name = "VFD_DECODE " + std::to_string(slot);
        if (!(decode.dest & 0xfu)) {
            // A disabled location is a zero fetch (Turnip's unused attribute).
            if (decode.instr || decode.step_rate)
                return fail(error, name + " is disabled but its fetch is not zero");
            continue;
        }
        FormatInfo info;
        if (!format_from_hw((decode.instr >> 20) & 0xff, (decode.instr >> 28) & 3u, &info))
            return fail(error, name + " FORMAT is not a Gen8 vertex format");
        const bool to_float = decode.instr >> 31;
        if (!info.is_int && !to_float)
            return fail(error, name + " has FLOAT clear on a float format");
        if (info.swap && info.components != 4)
            return fail(error, name + " swaps a format with fewer than four components");
        if (!(decode.instr & (1u << 30)) || (decode.instr & (3u << 18)))
            return fail(error, name + " has UNK30 clear or bits 19:18 set");
        if ((decode.instr & (1u << 17)) && !decode.step_rate)
            return fail(error, name + " is instanced with a step rate of zero");
        const VfdRegisters::Binding& binding = regs.binding[decode.instr & 0x1fu];
        if (!binding.base || binding.base >= kIovaLimit || !binding.size ||
            binding.size > kIovaLimit - binding.base)
            return fail(error, name + " fetches a binding that is not a range below 2^48");
        if (binding.stride > kMaxStride)
            return fail(error, name + " binding stride does not fit VFD_BINDING_STRIDE");
        const uint32_t regid = (decode.dest >> 4) & 0xffu;
        if (regid + 3 - uint32_t(std::countr_zero(decode.dest & 0xfu)) >= kRegisters)
            return fail(error, name + " writes past register r31");
    }
    for (uint32_t i = 0; i < kFetchSlots; ++i) {
        const VfdRegisters::Binding& binding = regs.binding[i];
        if (!binding.base && !binding.size)
            continue;
        if (!binding.base || binding.base >= kIovaLimit || !binding.size ||
            binding.size > kIovaLimit - binding.base)
            return fail(error, "VFD_VERTEX_BUFFER " + std::to_string(i) +
                               " is not a non-empty range below 2^48");
        if (binding.stride > kMaxStride)
            return fail(error, "VFD_VERTEX_BUFFER " + std::to_string(i) +
                               " stride does not fit VFD_BINDING_STRIDE");
    }
    return true;
}

// Walks the kit's packet plan and holds the place in the stream.
struct Decoder {
    std::span<const AdrenoPM4Packet> packets;
    std::span<const uint32_t> words;
    size_t at = 0;
    std::string* error = nullptr;

    bool refuse(const std::string& what) const { return fail(error, what); }

    const uint32_t* payload(const AdrenoPM4Packet& packet) const
    {
        return words.data() + packet.header_word + 1;
    }

    bool peek(uint32_t type, uint32_t identifier) const
    {
        return at < packets.size() && packets[at].type == type && packets[at].identifier == identifier;
    }

    // The next packet: PKT7 of this opcode with this many payload words.
    const AdrenoPM4Packet* want7(uint32_t opcode, uint32_t size, const std::string& what)
    {
        if (at == packets.size()) {
            refuse("the stream ends before " + what);
            return nullptr;
        }
        const AdrenoPM4Packet& packet = packets[at];
        if (packet.type != 7 || packet.identifier != opcode || packet.payload_words != size) {
            refuse(what + " is not where the grammar has it (word " +
                   std::to_string(packet.header_word) + ")");
            return nullptr;
        }
        ++at;
        return &packet;
    }

    // The next packet: PKT4 of this one register and this many values.
    bool want4(VfdRegisters& image, uint32_t reg, uint32_t size, const std::string& what)
    {
        if (at == packets.size()) {
            refuse("the stream ends before " + what);
            return false;
        }
        const AdrenoPM4Packet& packet = packets[at];
        if (packet.type != 4 || packet.identifier != reg || packet.payload_words != size) {
            refuse(what + " is not where the grammar has it (word " +
                   std::to_string(packet.header_word) + ")");
            return false;
        }
        ++at;
        const uint32_t* values = payload(packet);
        for (uint32_t i = 0; i < size; ++i) {
            if (!store(image, reg + i, values[i])) {
                refuse("register " + hex(reg + i) + " is not vertex fetch state");
                return false;
            }
        }
        return true;
    }
};

} // namespace

bool decode_vfd_stream(std::span<const uint32_t> words, VfdStream& stream, std::string* error)
{
    stream = VfdStream{};
    if (error)
        error->clear();
    if (words.empty())
        return fail(error, "the stream is empty");
    std::vector<AdrenoPM4Packet> plan(words.size());
    size_t count = 0;
    const AdrenoPM4Status status =
        AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count);
    if (status == AdrenoPM4InvalidHeader)
        return fail(error, "AdrenoPM4: PKT header parity is wrong at word " +
                               std::to_string(bad_header(words)));
    if (status == AdrenoPM4Truncated)
        return fail(error, "AdrenoPM4: the last packet is truncated");
    if (status != AdrenoPM4Success)
        return fail(error, "AdrenoPM4: the stream cannot be planned");

    Decoder d{std::span<const AdrenoPM4Packet>(plan.data(), count), words, 0, error};
    if (!d.want7(kOpcodeWaitForIdle, 0, "CP_WAIT_FOR_IDLE"))
        return false;
    VfdRegisters image;
    if (!d.want4(image, kRegVfdCntl, 7, "VFD_CNTL_0..6"))
        return false;
    const uint32_t decodes = (image.cntl[0] >> 8) & 0x3fu;
    if (!d.want4(image, kRegPcVsInputCntl, 1, "PC_VS_INPUT_CNTL"))
        return false;
    if (decodes) {
        if (!d.want4(image, kRegVfdDestCntl, decodes, "VFD_DEST_CNTL"))
            return false;
        if (!d.want4(image, kRegVfdDecode, 2 * decodes, "VFD_DECODE"))
            return false;
    }
    if (!d.want4(image, kRegVfdModeCntl, 1, "VFD_MODE_CNTL"))
        return false;
    uint32_t bindings = 0;
    while (bindings < kFetchSlots && d.peek(4, kRegVfdVertexBuffer + 4 * bindings)) {
        const std::string name = "vertex buffer " + std::to_string(bindings);
        if (!d.want4(image, kRegVfdVertexBuffer + 4 * bindings, 3, name + " base and size"))
            return false;
        if (!d.want4(image, kRegVfdVertexBuffer + 4 * bindings + 3, 1, name + " stride"))
            return false;
        ++bindings;
    }
    if (!check_image(image, error))
        return false;

    while (d.at < d.packets.size()) {
        if (!d.want4(image, kRegPcCntl, 1, "PC_CNTL"))
            return false;
        if (!d.want4(image, kRegVpcPcCntl, 1, "VPC_PC_CNTL"))
            return false;
        if (!d.want4(image, kRegPcRestartIndex, 1, "PC_RESTART_INDEX"))
            return false;
        if (image.pc_cntl != image.vpc_pc_cntl)
            return fail(error, "VPC_PC_CNTL is not the PC_CNTL dword");
        if (image.pc_cntl & ~0xfu)
            return fail(error, "draw " + std::to_string(stream.draws.size()) +
                                ": PC_CNTL has bits outside its four switches");

        const std::string name = "draw " + std::to_string(stream.draws.size());
        VfdDraw draw;
        bool waited = false;
        if (d.peek(7, kOpcodeWaitForMe)) {
            if (!d.want7(kOpcodeWaitForMe, 0, "CP_WAIT_FOR_ME"))
                return false;
            waited = true;
        } else {
            if (!d.want4(image, kRegVfdIndexOffset, 2,
                         "VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET"))
                return false;
            if (d.peek(7, kOpcodeLoadState6Geom)) {
                const AdrenoPM4Packet* load = d.want7(kOpcodeLoadState6Geom, 7, "CP_LOAD_STATE6_GEOM");
                if (!load)
                    return false;
                const uint32_t* p = d.payload(*load);
                if (p[0] != ((p[0] & 0x3fffu) | 1u << 14 | 8u << 18 | 1u << 22) || p[1] || p[2])
                    return d.refuse(name + ": CP_LOAD_STATE6_GEOM is not one direct VS const vec4");
                if (p[3] || p[6])
                    return d.refuse(name + ": the VS driver parameters are not {0, base, base, 0}");
                draw.base_params = true;
                draw.base_vertex = p[4];
                draw.base_instance = p[5];
            }
        }
        if (d.at == d.packets.size())
            return d.refuse("the stream ends before " + name);
        const AdrenoPM4Packet& packet = d.packets[d.at];
        const uint32_t* p = d.payload(packet);
        const bool multi = packet.identifier == kOpcodeDrawIndirectMulti;
        const bool indirect = multi || packet.identifier == kOpcodeDrawIndirect ||
                              packet.identifier == kOpcodeDrawIndxIndirect;
        const bool indexed = (multi && packet.payload_words == 9) || packet.identifier == kOpcodeDrawIndxIndirect ||
                             (packet.identifier == kOpcodeDrawIndxOffset && packet.payload_words == 7);
        const uint32_t size = multi ? (indexed ? 9u : 6u)
                              : packet.identifier == kOpcodeDrawIndirect ? 3
                              : packet.identifier == kOpcodeDrawIndxIndirect ? 6
                              : packet.identifier == kOpcodeDrawIndxOffset ? (indexed ? 7u : 3u) : 0;
        if (packet.type != 7 || !size || packet.payload_words != size)
            return d.refuse(name + ": opcode " + hex(packet.identifier) +
                            " is not CP_DRAW_INDX_OFFSET, CP_DRAW_INDIRECT or CP_DRAW_INDX_INDIRECT "
                            "or CP_DRAW_INDIRECT_MULTI");
        if (multi && (p[1] != (indexed ? 4u : 2u) || p[2] != 1 || p[size - 1] != (indexed ? 20u : 16u)))
            return d.refuse(name + ": CP_DRAW_INDIRECT_MULTI needs one full Metal record");
        ++d.at;
        if (waited != indirect)
            return d.refuse(name + (indirect ? ": CP_WAIT_FOR_ME is missing"
                                             : ": CP_WAIT_FOR_ME is before a direct draw"));
        const uint32_t primtype = p[0] & 0x3fu;
        if ((p[0] >> 12) || (primtype != 2 && primtype != 3 && primtype != 4 && primtype != 6 &&
                             primtype != 9) || ((p[0] >> 8) & 3u) != 1)
            return d.refuse(name + ": the draw initiator is not a plain visible draw");
        const uint32_t source = (p[0] >> 6) & 3u;
        const uint32_t index_code = (p[0] >> 10) & 3u;
        if (indexed) {
            if (source != 0 || index_code == 0 || index_code == 3)
                return d.refuse(name + ": an indexed draw needs DMA and a 16 or 32-bit index size");
            draw.index_bytes = index_code == 1 ? 2 : 4;
        } else if (source != 2 || index_code) {
            return d.refuse(name + ": a non-indexed draw needs AUTO_INDEX and no index size");
        }
        draw.opcode = packet.identifier;
        draw.word = packet.header_word;
        draw.initiator = p[0];
        draw.indexed = indexed;
        draw.indirect = indirect;
        if (!indirect) {
            draw.instances = p[1];
            draw.count = p[2];
            if (!draw.instances || !draw.count)
                return d.refuse(name + ": has no vertices or no instances");
            if (indexed)
                draw.first_index = p[3];
        }
        if (indexed) {
            const uint32_t base = multi ? 3 : indirect ? 1 : 4;
            draw.index_address = qword(p + base);
            draw.max_indices = p[base + 2];
            if (!draw.max_indices)
                return d.refuse(name + ": MAX_INDICES is zero");
            if (!draw.index_address || draw.index_address >= kIovaLimit ||
                draw.index_address % draw.index_bytes)
                return d.refuse(name + ": the index buffer IOVA is not aligned to its index size "
                                      "below 2^48");
            if (!indirect && uint64_t(draw.first_index) + draw.count > draw.max_indices)
                return d.refuse(name + ": the index count runs past MAX_INDICES");
        }
        if (indirect) {
            draw.args_address = qword(p + (indexed ? 4 : 1) + (multi ? 2 : 0));
            if (!draw.args_address || draw.args_address >= kIovaLimit || draw.args_address % 4)
                return d.refuse(name + ": the indirect arguments IOVA is not 4-byte aligned below 2^48");
        }
        draw.regs = image;
        stream.draws.push_back(std::move(draw));
    }
    stream.final = image;
    return true;
}

bool validate_vfd_stream(std::span<const uint32_t> words, const VertexState& state,
                         std::string* error)
{
    VfdStream stream;
    if (!decode_vfd_stream(words, stream, error))
        return false;
    try {
        const std::vector<uint32_t> own = build_stream(state, plan_state(state));
        if (own != std::vector<uint32_t>(words.begin(), words.end()))
            return fail(error, "the stream is not the encoding of its state");
    } catch (const std::invalid_argument& e) {
        return fail(error, std::string("state refused: ") + e.what());
    }
    return true;
}

namespace {

// A draw above this many vertices is not run: the simulator has no use for it.
constexpr uint64_t kMaxSimulatedIndices = 1u << 24;

// The bytes at an address: inside one of the memory regions.
const uint8_t* locate(const VertexMemory& memory, uint64_t iova, size_t bytes, const char* what,
                      std::string* error)
{
    for (const MemoryRegion& region : memory.regions) {
        if (iova < region.iova || iova - region.iova > region.bytes.size())
            continue;
        const size_t at = size_t(iova - region.iova);
        if (bytes <= region.bytes.size() - at)
            return region.bytes.data() + at;
    }
    fail(error, std::string(what) + " faults at " + hex(iova) + ": outside every memory region");
    return nullptr;
}

uint32_t read_le(const uint8_t* bytes, uint32_t count)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < count; ++i)
        value |= uint32_t(bytes[i]) << (8 * i);
    return value;
}

// binary16 to binary32: the sign, the exponent rebased by 112, thirteen zero
// mantissa bits. A subnormal is normalized and inf is kept. A NaN keeps its
// payload and is quieted (bit 22), as the IEEE and arm64 conversions do; what
// Adreno makes of a signalling NaN is not verified on silicon.
uint32_t widen_half(uint32_t bits)
{
    const uint32_t sign = (bits & 0x8000u) << 16;
    const uint32_t exponent = (bits >> 10) & 0x1fu;
    const uint32_t mantissa = bits & 0x3ffu;
    if (!exponent) {
        if (!mantissa)
            return sign;
        const uint32_t lead = 31u - uint32_t(std::countl_zero(mantissa));   // 0..9
        return sign | ((103u + lead) << 23) | ((mantissa << (23u - lead)) & 0x7fffffu);
    }
    if (exponent == 31)
        return sign | 0x7f800000u | (mantissa << 13) | (mantissa ? 0x00400000u : 0u);
    return sign | ((exponent + 112) << 23) | (mantissa << 13);
}

// c / (2^bits - 1), or max(-1, s / (2^(bits-1) - 1)): rounded to nearest.
// The division is rounded to double first: 53 bits round to 24 exactly as a
// single rounding would.
float normalized(uint32_t raw, uint32_t bits, bool snorm)
{
    if (!snorm)
        return float(double(raw) / double((1u << bits) - 1u));
    const uint32_t sign_bit = 1u << (bits - 1);
    const int32_t value = int32_t((raw ^ sign_bit) - sign_bit);
    double out = double(value) / double((1u << (bits - 1)) - 1u);
    if (out < -1.0)
        out = -1.0;
    return float(out);
}

// One component as the register takes it. to_float is the FLOAT bit.
uint32_t decode_component(const FormatInfo& info, uint32_t raw, bool to_float)
{
    const uint32_t bits = info.bytes * 8;
    switch (info.kind) {
    case FormatKind::Float: return raw;
    case FormatKind::Half: return widen_half(raw);
    case FormatKind::UInt:
    case FormatKind::SInt:
        if (!to_float)
            return raw;
        // USCALED and SSCALED: the integer itself as a float.
        return std::bit_cast<uint32_t>(info.kind == FormatKind::UInt
                                           ? float(raw)
                                           : float(int32_t(raw)));
    case FormatKind::Unorm:
    case FormatKind::Snorm:
        return std::bit_cast<uint32_t>(normalized(raw, bits, info.kind == FormatKind::Snorm));
    case FormatKind::PackedUnorm1010102:
    case FormatKind::PackedSnorm1010102:
    case FormatKind::PackedFloat111110:
        break;
    }
    return raw;
}

// An unsigned float of five exponent bits and `bits` mantissa bits (the 11 and 10 bit fields of
// FMT6_11_11_10_FLOAT) widened to binary32: the half widening without a sign.
uint32_t widen_small_float(uint32_t value, uint32_t bits)
{
    const uint32_t exponent = (value >> bits) & 0x1fu;
    const uint32_t mantissa = value & ((1u << bits) - 1u);
    if (!exponent) {
        if (!mantissa)
            return 0;
        const uint32_t lead = 31u - uint32_t(std::countl_zero(mantissa));   // 0..bits-1
        return ((103u + lead + 10u - bits) << 23) | ((mantissa << (23u - lead)) & 0x7fffffu);
    }
    if (exponent == 31)
        return 0x7f800000u | (mantissa << (23u - bits)) | (mantissa ? 0x00400000u : 0u);
    return ((exponent + 112) << 23) | (mantissa << (23u - bits));
}

// The 10_10_10_2 formats: R and G and B of 10 bits, A of 2.
void decode_packed(const FormatInfo& info, uint32_t packed, uint32_t* value)
{
    value[0] = packed & 0x3ffu;
    value[1] = (packed >> 10) & 0x3ffu;
    value[2] = (packed >> 20) & 0x3ffu;
    value[3] = packed >> 30;
    const bool snorm = info.kind == FormatKind::PackedSnorm1010102;
    for (uint32_t c = 0; c < 4; ++c)
        value[c] = std::bit_cast<uint32_t>(normalized(value[c], c < 3 ? 10u : 2u, snorm));
}

// a3xx_color_swap: which component of the fetch lands in register component.
// WZYX is the order itself; WXYZ (the BGRA row) swaps the first and the third.
uint32_t swap_source(uint32_t swap, uint32_t component)
{
    switch (swap) {
    case 0: return component;
    case 1: return std::array<uint32_t, 4>{2, 1, 0, 3}[component];
    case 2: return (component + 1) % 4;
    case 3: return 3 - component;
    }
    return component;
}

} // namespace

bool simulate_vertex_fetch(const VfdRegisters& regs, const VertexMemory& memory, uint32_t index,
                           uint32_t instance, FetchRecord* record, std::string* error)
{
    *record = FetchRecord{};
    if (error)
        error->clear();
    if (!check_image(regs, error))
        return false;
    record->regs.fill(kUnwrittenRegister);
    record->index = index;
    record->vertex_id = index + ((regs.mode_cntl & 1u) ? regs.index_offset : 0u);
    record->instance_id = instance + ((regs.mode_cntl & 2u) ? regs.instance_start_offset : 0u);
    if ((regs.cntl[1] & 0xffu) != kInvalidRegid)
        record->regs[regs.cntl[1] & 0xffu] = record->vertex_id;
    const uint32_t instance_reg = (regs.cntl[1] >> 8) & 0xffu;
    if (instance_reg != kInvalidRegid)
        record->regs[instance_reg] = record->instance_id;

    const uint32_t decodes = (regs.cntl[0] >> 8) & 0x3fu;
    for (uint32_t slot = 0; slot < decodes; ++slot) {
        const VfdRegisters::Decode& decode = regs.decode[slot];
        const uint32_t mask = decode.dest & 0xfu;
        if (!mask)
            continue;
        const std::string name = "VFD_DECODE " + std::to_string(slot);
        const bool instanced = decode.instr & (1u << 17);
        const uint64_t step = instanced ? record->instance_id / decode.step_rate : record->vertex_id;
        const VfdRegisters::Binding& binding = regs.binding[decode.instr & 0x1fu];
        const uint64_t offset = step * binding.stride + ((decode.instr >> 5) & 0xfffu);
        record->fetched_offset[slot] = uint32_t(offset);
        FormatInfo info;
        (void)format_from_hw((decode.instr >> 20) & 0xff, (decode.instr >> 28) & 3u, &info);
        const uint8_t* data =
            locate(memory, binding.base + offset, info.size,
                   (name + " fetch").c_str(), error);
        if (!data)
            return false;

        uint32_t value[4] = {};
        const bool to_float = decode.instr >> 31;
        if (info.kind == FormatKind::PackedUnorm1010102 ||
            info.kind == FormatKind::PackedSnorm1010102) {
            decode_packed(info, read_le(data, 4), value);
        } else if (info.kind == FormatKind::PackedFloat111110) {
            const uint32_t packed = read_le(data, 4);
            value[0] = widen_small_float(packed & 0x7ffu, 6);
            value[1] = widen_small_float((packed >> 11) & 0x7ffu, 6);
            value[2] = widen_small_float(packed >> 22, 5);
        } else {
            const uint32_t bits = info.bytes * 8;
            for (uint32_t c = 0; c < info.components; ++c) {
                uint32_t raw = read_le(data + c * info.bytes, info.bytes);
                if (info.kind == FormatKind::SInt)
                    raw = (raw ^ (1u << (bits - 1))) - (1u << (bits - 1));
                value[c] = decode_component(info, raw, to_float);
            }
        }
        // The swap of the fetch, then the write mask of the destination. Components the format has not read
        // as 0, 0 and 1 (1.0f for a float conversion), as a Vulkan vertex input does.
        uint32_t swapped[4] = {0, 0, 0, to_float ? 0x3f800000u : 1u};
        for (uint32_t c = 0; c < info.components; ++c)
            swapped[swap_source(info.swap, c)] = value[c];
        const uint32_t regid = (decode.dest >> 4) & 0xffu;
        for (uint32_t c = 0; c < 4; ++c)
            if (mask & (1u << c))
                record->regs[regid + c] = swapped[c];
    }
    return true;
}

bool simulate_draw(const VfdStream& stream, size_t draw_index, const VertexMemory& memory,
                   uint32_t max_records, std::vector<FetchRecord>* records, std::string* error)
{
    records->clear();
    if (error)
        error->clear();
    if (draw_index >= stream.draws.size())
        return fail(error, "the stream has no draw " + std::to_string(draw_index));
    const VfdDraw& draw = stream.draws[draw_index];
    VfdRegisters regs = draw.regs;
    uint32_t count = draw.count;
    uint32_t instances = draw.instances;
    uint32_t first = draw.first_index;
    if (draw.indirect) {
        const bool multi = draw.opcode == kOpcodeDrawIndirectMulti;
        const size_t base_instance = draw.indexed ? 16 : 12;
        const uint8_t* args = locate(memory, draw.args_address, base_instance + (multi ? 4 : 0),
                                     "the indirect arguments", error);
        if (!args)
            return false;
        count = read_le(args, 4);
        instances = read_le(args + 4, 4);
        // The CP applies the bases itself: firstVertex, or the vertex offset.
        if (draw.indexed)
            first = read_le(args + 8, 4);
        regs.index_offset = read_le(args + (draw.indexed ? 12 : 8), 4);
        regs.instance_start_offset = multi ? read_le(args + base_instance, 4) : 0;
    }
    if (uint64_t(instances) * count > kMaxSimulatedIndices) {
        records->clear();
        return fail(error, "the draw names more vertices than the simulator runs");
    }
    // A draw that faults leaves no records behind.
    const auto abort = [records](std::string* error, const std::string& what) {
        records->clear();
        return fail(error, what);
    };

    for (uint32_t instance = 0; instance < instances; ++instance) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t index = first + i;
            if (draw.indexed) {
                if (index >= draw.max_indices)
                    return abort(error, "the index fetch runs past MAX_INDICES");
                const uint8_t* data = locate(memory, draw.index_address + uint64_t(index) *
                                                                 draw.index_bytes,
                                             draw.index_bytes, "the index fetch", error);
                if (!data)
                    return false;
                index = read_le(data, draw.index_bytes);
                if ((regs.pc_cntl & 1u) && index == regs.restart_index) {
                    if (records->size() >= max_records)
                        return abort(error, "the draw makes more vertices than max_records");
                    FetchRecord record;
                    record.index = index;
                    record.restart = true;
                    records->push_back(std::move(record));
                    continue;
                }
            }
            if (records->size() >= max_records)
                return abort(error, "the draw makes more vertices than max_records");
            records->emplace_back();
            if (!simulate_vertex_fetch(regs, memory, index, instance, &records->back(), error)) {
                records->clear();
                return false;
            }
            records->back().base_vertex = draw.base_params ? draw.base_vertex : 0;
            records->back().base_instance = draw.base_params ? draw.base_instance : 0;
        }
    }
    return true;
}

} // namespace piano::a830::vfd
