/* SPDX-License-Identifier: MIT */
/* Host tests of the standalone Gen8 vertex fetch and draw PM4 builder.
 * test_vfd.sh builds this file for arm64 and arm64e, plain and with
 * -fsanitize=address,undefined. `--table` prints the register, packet, field
 * and format table for the Mesa XML cross-check. */
#include "DirectVfdPm4.hpp"

#include "../PacketWriter.hpp"
#include "AdrenoPM4.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <iterator>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace piano::a830::vfd;

uint64_t checks = 0;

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

template<class Call>
std::string refusal(Call call)
{
    try {
        call();
    } catch (const std::exception& e) {
        return e.what();
    }
    throw std::runtime_error("expected a refusal");
}

std::vector<uint8_t> pattern(size_t bytes, uint32_t seed)
{
    std::vector<uint8_t> out(bytes);
    uint32_t x = seed;
    for (uint8_t& value : out) {
        x = x * 1664525u + 1013904223u;
        value = uint8_t(x >> 24);
    }
    return out;
}

// Host memory: the regions of one simulation.
struct Memory {
    VertexMemory memory;
    std::vector<std::vector<uint8_t>> owned;

    std::vector<uint8_t>& add(uint64_t iova, const std::vector<uint8_t>& bytes)
    {
        owned.push_back(bytes);
        memory.regions.push_back({iova, owned.back()});
        return owned.back();
    }
};

std::vector<uint32_t> checked_encode(const VertexState& state)
{
    const std::vector<uint32_t> words = encode_vfd_stream(state);
    std::string error = "unset";
    if (!validate_vfd_stream(words, state, &error))
        throw std::runtime_error("validate: " + error);
    return words;
}

VfdStream decoded(std::span<const uint32_t> words)
{
    VfdStream stream;
    std::string error = "unset";
    if (!decode_vfd_stream(words, stream, &error))
        throw std::runtime_error("decode: " + error);
    return stream;
}

FetchRecord fetch(const VfdRegisters& regs, const VertexMemory& memory, uint32_t index,
                  uint32_t instance = 0)
{
    FetchRecord record;
    std::string error = "unset";
    if (!simulate_vertex_fetch(regs, memory, index, instance, &record, &error))
        throw std::runtime_error("fetch: " + error);
    return record;
}

VertexBuffer vertex_buffer(uint64_t iova, uint64_t bytes, uint32_t stride)
{
    return VertexBuffer{true, iova, bytes, stride, StepFunction::PerVertex, 1};
}

VertexAttribute attribute(VertexFormat format, uint32_t offset, uint32_t buffer, uint32_t regid)
{
    return VertexAttribute{true, format, offset, buffer, regid, 0};
}

Draw triangle(uint32_t count, uint32_t instances)
{
    Draw draw;
    draw.primitive = PrimitiveType::Triangle;
    draw.vertex_count = count;
    draw.instance_count = instances;
    return draw;
}

// One Float3 position at r0: three vertices of twelve bytes.
VertexState triangle_state()
{
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000, 0x1000, 12);
    state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
    state.draws.push_back(triangle(3, 1));
    return state;
}

// ---- the reference decoders: a second way to every value -------------------------------

uint32_t read_le(const uint8_t* bytes, uint32_t count)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < count; ++i)
        value |= uint32_t(bytes[i]) << (8 * i);
    return value;
}

// Whether 2^exponent * den is at most num: no negative shifts.
bool scaled_denominator_fits(int exponent, uint32_t num, uint32_t den)
{
    if (exponent >= 0)
        return (uint64_t(den) << exponent) <= num;
    return (uint64_t(num) << -exponent) >= den;
}

// num / den rounded to nearest even as a float, by integer arithmetic alone.
uint32_t rounded_float(uint32_t num, uint32_t den)
{
    if (!num)
        return 0;
    if (num > den)
        return 0x3f800000u;
    int exponent = 0;
    while (!scaled_denominator_fits(exponent, num, den))
        --exponent;
    while (scaled_denominator_fits(exponent + 1, num, den))
        ++exponent;
    __int128 n = num, d = den;
    if (exponent <= 23)
        n <<= 23 - exponent;
    else
        d <<= exponent - 23;
    __int128 quotient = n / d;
    const __int128 twice_remainder = 2 * (n % d);
    if (twice_remainder > d || (twice_remainder == d && (quotient & 1)))
        ++quotient;
    if (quotient == (__int128(1) << 24)) {
        quotient >>= 1;
        ++exponent;
    }
    return uint32_t(exponent + 127) << 23 | uint32_t(quotient & 0x7fffff);
}

// The hardware's own binary16 conversion on this arm64 Mac.
float hardware_half(uint32_t bits)
{
    _Float16 value;
    const uint16_t small = uint16_t(bits);
    std::memcpy(&value, &small, sizeof value);
    return float(value);
}

struct Shape {
    uint32_t raw;       // MTLVertexFormat
    uint32_t hw;        // a6xx_format
    uint8_t components;
    uint8_t bytes;
    char kind;          // f h u s U S, p and P for the packed 10_10_10_2 formats, r for 11_11_10_FLOAT, e for 9_9_9_E5
    uint8_t swap = 0;
};

// fd6_format_table.c (.vtx and .swap) and a6xx_format at cecc0e96, copied by
// hand: the table the builder is checked against.
constexpr Shape kShapes[] = {
    {1, 0x11, 2, 1, 'u'}, {2, 0x23, 3, 1, 'u'}, {3, 0x33, 4, 1, 'u'},
    {4, 0x12, 2, 1, 's'}, {5, 0x24, 3, 1, 's'}, {6, 0x34, 4, 1, 's'},
    {7, 0x0f, 2, 1, 'U'}, {8, 0x21, 3, 1, 'U'}, {9, 0x30, 4, 1, 'U'},
    {10, 0x10, 2, 1, 'S'}, {11, 0x22, 3, 1, 'S'}, {12, 0x32, 4, 1, 'S'},
    {13, 0x46, 2, 2, 'u'}, {14, 0x5b, 3, 2, 'u'}, {15, 0x63, 4, 2, 'u'},
    {16, 0x47, 2, 2, 's'}, {17, 0x5c, 3, 2, 's'}, {18, 0x64, 4, 2, 's'},
    {19, 0x43, 2, 2, 'U'}, {20, 0x58, 3, 2, 'U'}, {21, 0x60, 4, 2, 'U'},
    {22, 0x44, 2, 2, 'S'}, {23, 0x59, 3, 2, 'S'}, {24, 0x61, 4, 2, 'S'},
    {25, 0x45, 2, 2, 'h'}, {26, 0x5a, 3, 2, 'h'}, {27, 0x62, 4, 2, 'h'},
    {28, 0x4a, 1, 4, 'f'}, {29, 0x67, 2, 4, 'f'}, {30, 0x74, 3, 4, 'f'},
    {31, 0x82, 4, 4, 'f'},
    {32, 0x4c, 1, 4, 's'}, {33, 0x69, 2, 4, 's'}, {34, 0x73, 3, 4, 's'},
    {35, 0x84, 4, 4, 's'},
    {36, 0x4b, 1, 4, 'u'}, {37, 0x68, 2, 4, 'u'}, {38, 0x72, 3, 4, 'u'},
    {39, 0x83, 4, 4, 'u'},
    {40, 0x39, 4, 1, 'P', 0}, {41, 0x36, 4, 1, 'p', 0},
    {42, 0x30, 4, 1, 'U', 1},
    {45, 0x05, 1, 1, 'u'}, {46, 0x06, 1, 1, 's'}, {47, 0x03, 1, 1, 'U'},
    {48, 0x04, 1, 1, 'S'},
    {49, 0x18, 1, 2, 'u'}, {50, 0x19, 1, 2, 's'}, {51, 0x15, 1, 2, 'U'},
    {52, 0x16, 1, 2, 'S'}, {53, 0x17, 1, 2, 'h'},
    {54, 0x42, 3, 4, 'r'},   // VTC(R11G11B10_FLOAT, 11_11_10_FLOAT, WZYX)
    {55, 0x35, 3, 4, 'e'},   // FMT6_9_9_9_E5_FLOAT = 0x35 (a6xx.xml); Mesa's row _TC(R9G9B9E5_FLOAT, ..., WZYX)
};

// The bytes of one fetch: four for every packed format.
uint32_t shape_size(const Shape& shape)
{
    return shape.kind == 'r' || shape.kind == 'e' ? 4u : uint32_t(shape.components) * shape.bytes;
}

// One field of 11_11_10_FLOAT (five exponent bits, `bits` mantissa bits, no sign) through the hardware's
// binary16 conversion: the field is a half whose low mantissa bits are zero.
uint32_t oracle_small_float(uint32_t field, uint32_t bits)
{
    const uint32_t half = (field >> bits) << 10 | (field & ((1u << bits) - 1u)) << (10 - bits);
    return std::bit_cast<uint32_t>(hardware_half(half));
}

const Shape& shape_of(VertexFormat format)
{
    for (const Shape& shape : kShapes)
        if (shape.raw == uint32_t(format))
            return shape;
    throw std::runtime_error("no reference shape for the format");
}

uint32_t sign_extend(uint32_t raw, uint32_t bits)
{
    return bits == 32 ? raw : (raw ^ (1u << (bits - 1))) - (1u << (bits - 1));
}

// One component: rational rounding for the normalized formats, the
// hardware's conversion for halves.
uint32_t oracle_component(const Shape& shape, uint32_t raw)
{
    const uint32_t bits = uint32_t(shape.bytes) * 8;
    switch (shape.kind) {
    case 'f':
    case 'u': return raw;
    case 's': return sign_extend(raw, bits);
    case 'h': return std::bit_cast<uint32_t>(hardware_half(raw));
    case 'U': return rounded_float(raw, (1u << bits) - 1);
    case 'S': {
        const int32_t value = int32_t(sign_extend(raw, bits));
        if (value >= 0)
            return rounded_float(uint32_t(value), (1u << (bits - 1)) - 1);
        if (-value > int32_t((1u << (bits - 1)) - 1))
            return 0xbf800000u;
        return rounded_float(uint32_t(-value), (1u << (bits - 1)) - 1) | 0x80000000u;
    }
    case 'p':
    case 'P':
    case 'r':
    case 'e': break;
    }
    throw std::runtime_error("the packed formats have their own reference");
}

// The independent decode of one vertex into XYZW.
void oracle_decode(const Shape& shape, const uint8_t* data, uint32_t* out)
{
    if (shape.kind == 'r') {
        const uint32_t packed = read_le(data, 4);
        out[0] = oracle_small_float(packed & 0x7ffu, 6);
        out[1] = oracle_small_float((packed >> 11) & 0x7ffu, 6);
        out[2] = oracle_small_float(packed >> 22, 5);
        return;
    }
    if (shape.kind == 'e') {
        const uint32_t packed = read_le(data, 4);
        const double scale = std::pow(2.0, int(packed >> 27) - 24);
        for (uint32_t c = 0; c < 3; ++c)
            out[c] = std::bit_cast<uint32_t>(float(double((packed >> (9 * c)) & 0x1ffu) * scale));
        return;
    }
    if (shape.kind == 'p' || shape.kind == 'P') {
        const uint32_t packed = read_le(data, 4);
        const uint32_t raw[4] = {packed & 0x3ffu, (packed >> 10) & 0x3ffu,
                                 (packed >> 20) & 0x3ffu, packed >> 30};
        const bool snorm = shape.kind == 'P';
        for (uint32_t c = 0; c < 4; ++c) {
            // Ten bits for R, G and B; two for A (its signed divide is by one).
            const uint32_t bits = c < 3 ? 10u : 2u;
            if (!snorm) {
                out[c] = rounded_float(raw[c], (1u << bits) - 1);
                continue;
            }
            const int32_t value = int32_t(sign_extend(raw[c], bits));
            if (value >= 0)
                out[c] = rounded_float(uint32_t(value), (1u << (bits - 1)) - 1);
            else if (-value > int32_t((1u << (bits - 1)) - 1))
                out[c] = 0xbf800000u;
            else
                out[c] = rounded_float(uint32_t(-value), (1u << (bits - 1)) - 1) | 0x80000000u;
        }
        return;
    }
    for (uint32_t c = 0; c < shape.components; ++c)
        out[c] = oracle_component(shape, read_le(data + c * shape.bytes, shape.bytes));
    if (shape.swap == 1)
        std::swap(out[0], out[2]);
}

static_assert(std::endian::native == std::endian::little, "the tests copy codes with memcpy");
constexpr size_t kShapeCount = sizeof(kShapes) / sizeof(kShapes[0]);

void header_parity_test()
{
    for (uint32_t opcode = 0; opcode != 128; ++opcode) {
        for (uint32_t count = 0; count <= 0x3fff; ++count) {
            uint32_t kit = 0;
            REQUIRE(AdrenoPM4Type7(opcode, count, &kit) == AdrenoPM4Success);
            if (pkt7_header(opcode, count) != kit)
                throw std::runtime_error("PKT7 differs from the kit: opcode " + std::to_string(opcode) +
                                         " count " + std::to_string(count));
        }
    }
    const auto type4 = [](uint32_t reg, uint32_t count) {
        uint32_t kit = 0;
        REQUIRE(AdrenoPM4Type4(reg, count, &kit) == AdrenoPM4Success);
        if (pkt4_header(reg, count) != kit)
            throw std::runtime_error("PKT4 differs from the kit: reg " + std::to_string(reg) +
                                     " count " + std::to_string(count));
    };
    for (uint32_t reg = 0; reg <= 0x3ffff; ++reg) {
        type4(reg, 1);
        type4(reg, std::min(127u, 0x40000u - reg));
    }
    for (uint32_t count = 1; count <= 127; ++count)
        for (uint32_t reg = 0; reg <= 0x3ffff; reg += 251)
            type4(reg, std::min(count, 0x40000u - reg));

    uint32_t header = 0;
    REQUIRE(AdrenoPM4Type4(0x3ffff, 2, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type4(7, 0, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type4(0x40000, 1, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type7(128, 0, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type7(127, 0x4000, &header) == AdrenoPM4InvalidArgument);

    // A flipped parity bit fails the kit decoder and the validator: the
    // register header of VFD_CNTL_0, and the header of the last draw.
    const std::vector<uint32_t> words = checked_encode(triangle_state());
    const VfdStream stream = decoded(words);
    const uint32_t draw_word = stream.draws[0].word;
    const auto plan = [](std::span<const uint32_t> broken) {
        std::vector<AdrenoPM4Packet> packets(broken.size());
        size_t count = 9;
        return AdrenoPM4Plan(broken.data(), broken.size(), packets.data(), packets.size(), &count);
    };
    for (uint32_t bit : {7u, 27u}) {
        std::vector<uint32_t> broken = words;
        broken[1] ^= 1u << bit;   // word 0 is CP_WAIT_FOR_IDLE
        REQUIRE(plan(broken) == AdrenoPM4InvalidHeader);
        std::string error;
        REQUIRE(!validate_vfd_stream(broken, triangle_state(), &error));
        REQUIRE(error.find("parity") != std::string::npos);
    }
    for (uint32_t bit : {15u, 23u}) {
        std::vector<uint32_t> broken = words;
        broken[draw_word] ^= 1u << bit;
        REQUIRE(plan(broken) == AdrenoPM4InvalidHeader);
        std::string error;
        REQUIRE(!validate_vfd_stream(broken, triangle_state(), &error));
        REQUIRE(error.find("parity") != std::string::npos);
    }
}

void format_table_test()
{
    for (uint32_t raw = 0; raw < kVertexFormatCount; ++raw) {
        bool in_table = false;
        for (const Shape& shape : kShapes)
            in_table |= shape.raw == raw;
        const VertexFormat format = VertexFormat(raw);
        same(vertex_format_supported(format), in_table, "format is in the reference table");
        same(format_info(format).hw_format != 0xffu, in_table, "format has a Gen8 fetch");
    }
    for (const Shape& shape : kShapes) {
        const VertexFormat format = VertexFormat(shape.raw);
        const FormatInfo info = format_info(format);
        const std::string what = std::string(format_name(format)) + ": ";
        same(info.hw_format, shape.hw, (what + "hw format").c_str());
        same(info.components, shape.components, (what + "components").c_str());
        same(info.bytes, shape.bytes, (what + "bytes").c_str());
        same(info.size, shape_size(shape), (what + "fetch size").c_str());
        same(info.swap, shape.swap, (what + "swap").c_str());
        same(info.is_int, shape.kind == 'u' || shape.kind == 's', (what + "is_int").c_str());
        const FormatKind kind = shape.kind == 'f' ? FormatKind::Float
                                : shape.kind == 'h' ? FormatKind::Half
                                : shape.kind == 'u' ? FormatKind::UInt
                                : shape.kind == 's' ? FormatKind::SInt
                                : shape.kind == 'U' ? FormatKind::Unorm
                                : shape.kind == 'S' ? FormatKind::Snorm
                                : shape.kind == 'p' ? FormatKind::PackedUnorm1010102
                                : shape.kind == 'r' ? FormatKind::PackedFloat111110
                                : shape.kind == 'e' ? FormatKind::PackedFloat999E5
                                : FormatKind::PackedSnorm1010102;
        same(info.kind, kind, (what + "kind").c_str());
        REQUIRE(std::string(format_name(format)) != "?");
    }
    same(supported_vertex_formats().size(), kShapeCount, "supported format count");
    for (uint32_t raw = 0; raw < kVertexFormatCount; ++raw) {
        const auto formats = supported_vertex_formats();
        const bool listed = std::find(formats.begin(), formats.end(), VertexFormat(raw)) != formats.end();
        same(listed, vertex_format_supported(VertexFormat(raw)), "listed when supported");
    }
}

// Every format on three vertices, against the reference decode.
void all_formats_test()
{
    Memory memory;
    for (const Shape& shape : kShapes) {
        const uint32_t bytes = shape_size(shape);
        VertexState state;
        const uint64_t iova = 0x100000ull * (shape.raw + 1);
        state.buffers[0] = vertex_buffer(iova, 3 * bytes, bytes);
        state.attributes[0] = attribute(VertexFormat(shape.raw), 0, 0, 0);
        state.draws.push_back(triangle(3, 1));
        const std::vector<uint8_t>& data = memory.add(iova, pattern(3 * bytes, shape.raw + 7));
        const VfdStream stream = decoded(checked_encode(state));
        const std::string what = std::string(format_name(VertexFormat(shape.raw)));
        same(stream.final.decode[0].instr >> 20 & 0xffu, shape.hw, (what + " VFD_DECODE format").c_str());
        same(stream.final.decode[0].instr >> 28 & 3u, shape.swap, (what + " VFD_DECODE swap").c_str());
        same(stream.final.decode[0].instr >> 31,
             shape.kind != 'u' && shape.kind != 's', (what + " VFD_DECODE FLOAT").c_str());
        for (uint32_t v = 0; v < 3; ++v) {
            uint32_t want[4] = {};
            oracle_decode(shape, data.data() + v * bytes, want);
            const FetchRecord record = fetch(stream.final, memory.memory, v);
            for (uint32_t c = 0; c < shape.components; ++c)
                same(record.regs[c], want[c], (what + " component").c_str());
            for (uint32_t c = shape.components; c < 4; ++c)
                same(record.regs[c], kUnwrittenRegister, (what + " unwritten component").c_str());
            same(record.fetched_offset[0], v * bytes, "fetch offset follows the stride");
        }
    }
}

// Every code of the normalized formats against integer rounding, and every
// binary16 against the hardware's own conversion.
void sweep_test()
{
    const auto expect = [](uint32_t got, uint32_t want, const char* what) {
        if (got != want) {
            ++checks;
            throw std::runtime_error(std::string(what) + ": got " + std::to_string(got) + " want " +
                                     std::to_string(want));
        }
        ++checks;
    };
    // 8 bits: all 256 codes, unsigned and signed, in two positions each.
    for (VertexFormat format : {VertexFormat::UChar4Normalized, VertexFormat::Char4Normalized}) {
        Memory memory;
        std::vector<uint8_t> data;
        for (uint32_t i = 0; i < 256; ++i)
            data.insert(data.end(), {uint8_t(i), uint8_t(255 - i), uint8_t(i), uint8_t(i)});
        memory.add(0x100000, data);
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 1024, 4);
        state.attributes[0] = attribute(format, 0, 0, 0);
        const VfdStream stream = decoded(checked_encode(state));
        const Shape& shape = shape_of(format);
        for (uint32_t i = 0; i < 256; ++i) {
            const FetchRecord record = fetch(stream.final, memory.memory, i);
            expect(record.regs[0], oracle_component(shape, i), "8-bit code");
            expect(record.regs[1], oracle_component(shape, 255 - i), "8-bit code mirrored");
        }
    }
    // 16 bits: all 65536 codes, unsigned and signed.
    for (VertexFormat format : {VertexFormat::UShort2Normalized, VertexFormat::Short2Normalized}) {
        Memory memory;
        std::vector<uint8_t> data;
        for (uint32_t i = 0; i < 65536; ++i) {
            data.push_back(uint8_t(i));
            data.push_back(uint8_t(i >> 8));
            data.push_back(uint8_t(~i));
            data.push_back(uint8_t(~i >> 8));
        }
        memory.add(0x100000, data);
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 4 * 65536, 4);
        state.attributes[0] = attribute(format, 0, 0, 0);
        const VfdStream stream = decoded(checked_encode(state));
        const Shape& shape = shape_of(format);
        for (uint32_t i = 0; i < 65536; ++i) {
            const FetchRecord record = fetch(stream.final, memory.memory, i);
            expect(record.regs[0], oracle_component(shape, i), "16-bit code");
            expect(record.regs[1], oracle_component(shape, 65535 - i), "16-bit code mirrored");
        }
    }
    // 10_10_10_2: every R code with every A code, G the complement of R.
    for (VertexFormat format : {VertexFormat::UInt1010102Normalized, VertexFormat::Int1010102Normalized}) {
        Memory memory;
        std::vector<uint8_t> data;
        for (uint32_t a = 0; a < 4; ++a) {
            for (uint32_t r = 0; r < 1024; ++r) {
                const uint32_t packed = a << 30 | r << 20 | (1023 - r) << 10 | r;
                for (uint32_t byte = 0; byte < 4; ++byte)
                    data.push_back(uint8_t(packed >> (8 * byte)));
            }
        }
        memory.add(0x100000, data);
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 4 * 4096, 4);
        state.attributes[0] = attribute(format, 0, 0, 0);
        const VfdStream stream = decoded(checked_encode(state));
        const Shape& shape = shape_of(format);
        for (uint32_t v = 0; v < 4096; ++v) {
            uint32_t want[4] = {};
            oracle_decode(shape, data.data() + 4 * v, want);
            const FetchRecord record = fetch(stream.final, memory.memory, v);
            for (uint32_t c = 0; c < 4; ++c)
                expect(record.regs[c], want[c], "10_10_10_2 component");
        }
    }
    // 11_11_10_FLOAT: every 11-bit code in R (G its complement) and every 10-bit code in B, against the
    // hardware's binary16 conversion of the same exponent and mantissa; w reads 1.0 (three components).
    {
        Memory memory;
        std::vector<uint8_t> data;
        for (uint32_t r = 0; r < 2048; ++r) {
            const uint32_t packed = (r & 0x3ffu) << 22 | (2047 - r) << 11 | r;
            for (uint32_t byte = 0; byte < 4; ++byte)
                data.push_back(uint8_t(packed >> (8 * byte)));
        }
        memory.add(0x100000, data);
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 4 * 2048, 4);
        state.attributes[0] = attribute(VertexFormat::FloatRG11B10, 0, 0, 0);
        state.attributes[0].used_mask = 0xf;
        const VfdStream stream = decoded(checked_encode(state));
        for (uint32_t r = 0; r < 2048; ++r) {
            const FetchRecord record = fetch(stream.final, memory.memory, r);
            expect(record.regs[0], oracle_small_float(r, 6), "11_11_10 R code");
            expect(record.regs[1], oracle_small_float(2047 - r, 6), "11_11_10 G code");
            expect(record.regs[2], oracle_small_float(r & 0x3ffu, 5), "11_11_10 B code");
            expect(record.regs[3], 0x3f800000u, "11_11_10 missing w reads 1.0");
        }
    }
    // 9_9_9_E5_FLOAT: every 9-bit mantissa in R (G its complement, B the mantissa shifted by 3) at every shared
    // exponent, against m * 2^(E - 24) computed in double; w reads 1.0 (three components).
    {
        Memory memory;
        std::vector<uint8_t> data;
        for (uint32_t e = 0; e < 32; ++e)
            for (uint32_t m = 0; m < 512; ++m) {
                const uint32_t packed = e << 27 | ((m * 8u) & 0x1ffu) << 18 | (511u - m) << 9 | m;
                for (uint32_t byte = 0; byte < 4; ++byte)
                    data.push_back(uint8_t(packed >> (8 * byte)));
            }
        memory.add(0x100000, data);
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 4 * 32 * 512, 4);
        state.attributes[0] = attribute(VertexFormat::FloatRGB9E5, 0, 0, 0);
        state.attributes[0].used_mask = 0xf;
        const VfdStream stream = decoded(checked_encode(state));
        const auto want = [](uint32_t m, uint32_t e) {
            return std::bit_cast<uint32_t>(float(double(m) * std::pow(2.0, int(e) - 24)));
        };
        for (uint32_t e = 0; e < 32; ++e)
            for (uint32_t m = 0; m < 512; ++m) {
                const FetchRecord record = fetch(stream.final, memory.memory, e * 512 + m);
                expect(record.regs[0], want(m, e), "9_9_9_E5 R");
                expect(record.regs[1], want(511 - m, e), "9_9_9_E5 G");
                expect(record.regs[2], want((m * 8u) & 0x1ffu, e), "9_9_9_E5 B");
                expect(record.regs[3], 0x3f800000u, "9_9_9_E5 missing w reads 1.0");
            }
    }
    // binary16: every code against the hardware.
    {
        Memory memory;
        std::vector<uint8_t> data;
        for (uint32_t i = 0; i < 65536; ++i) {
            data.push_back(uint8_t(i));
            data.push_back(uint8_t(i >> 8));
        }
        memory.add(0x100000, data);
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 2 * 65536, 2);
        state.attributes[0] = attribute(VertexFormat::Half, 0, 0, 0);
        const VfdStream stream = decoded(checked_encode(state));
        for (uint32_t i = 0; i < 65536; ++i) {
            const uint32_t got = fetch(stream.final, memory.memory, i).regs[0];
            const uint32_t want = std::bit_cast<uint32_t>(hardware_half(i));
            // Inf and NaN included: a NaN keeps its payload and is quieted.
            expect(got, want, "binary16 code");
        }
    }
}

// The BGRA row: bytes B, G, R, A come out R, G, B, A.
void bgra_test()
{
    Memory memory;
    memory.add(0x100000, {0x00, 0x40, 0x80, 0xff});
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000, 4, 4);
    state.attributes[0] = attribute(VertexFormat::UChar4NormalizedBgra, 0, 0, 0);
    const VfdStream stream = decoded(checked_encode(state));
    same(stream.final.decode[0].instr >> 20 & 0xffu, 0x30u, "BGRA is 8_8_8_8_UNORM");
    same(stream.final.decode[0].instr >> 28 & 3u, 1u, "BGRA is the WXYZ swap");
    const FetchRecord record = fetch(stream.final, memory.memory, 0);
    const uint32_t want[4] = {rounded_float(128, 255), rounded_float(64, 255), 0, 0x3f800000u};
    for (uint32_t c = 0; c < 4; ++c)
        same(record.regs[c], want[c], "BGRA component");
    // The same bytes without the swap are B, G, R, A in register order.
    state.attributes[0].format = VertexFormat::UChar4Normalized;
    const FetchRecord plain = fetch(decoded(checked_encode(state)).final, memory.memory, 0);
    same(plain.regs[0], 0u, "no swap: R is the first byte");
    same(plain.regs[2], rounded_float(128, 255), "no swap: B is the third byte");
}

// Per-instance fetches step every divisor instances; a constant step and a
// per-vertex binding read where their step index says.
void divisor_test()
{
    for (uint32_t divisor : {1u, 2u, 3u, 7u}) {
        Memory memory;
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 36, 12);
        VertexBuffer colors = vertex_buffer(0x200000, 16 * 8, 8);
        colors.step_function = StepFunction::PerInstance;
        colors.step_rate = divisor;
        state.buffers[1] = colors;
        state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
        state.attributes[1] = attribute(VertexFormat::Half2, 0, 1, 8);
        state.draws.push_back(triangle(3, 16));
        memory.add(0x100000, pattern(36, 1));
        const std::vector<uint8_t>& slots = memory.add(0x200000, pattern(128, 2));
        const VfdStream stream = decoded(checked_encode(state));
        same(stream.final.decode[1].instr >> 17 & 1u, 1u, "the color binding is instanced");
        same(stream.final.decode[1].step_rate, divisor, "STEP_RATE is the divisor");
        for (uint32_t instance = 0; instance < 16; ++instance) {
            for (uint32_t v = 0; v < 3; ++v) {
                const FetchRecord record = fetch(stream.final, memory.memory, v, instance);
                same(record.fetched_offset[0], v * 12, "per-vertex offset");
                same(record.fetched_offset[1], (instance / divisor) * 8, "per-instance offset");
                uint32_t want[4] = {};
                oracle_decode(shape_of(VertexFormat::Half2), slots.data() + (instance / divisor) * 8, want);
                same(record.regs[8], want[0], "per-instance X");
                same(record.regs[9], want[1], "per-instance Y");
            }
        }
    }
    // A constant step is stride zero: offset 0 for every vertex and instance.
    {
        Memory memory;
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 12, 0);
        state.buffers[0].step_function = StepFunction::Constant;
        state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
        state.draws.push_back(triangle(3, 4));
        memory.add(0x100000, pattern(12, 3));
        const VfdStream stream = decoded(checked_encode(state));
        same(stream.final.decode[0].instr >> 17 & 1u, 0u, "a constant binding is not instanced");
        for (uint32_t instance = 0; instance < 4; ++instance)
            for (uint32_t v = 0; v < 3; ++v)
                same(fetch(stream.final, memory.memory, v, instance).fetched_offset[0], 0u,
                     "constant offset");
        // A constant step with Metal's layout stride still fetches once: the stream's stride is zero.
        state.buffers[0].stride = 16;
        const VfdStream strided = decoded(checked_encode(state));
        same(strided.final.binding[0].stride, 0u, "a constant binding streams stride 0");
        for (uint32_t v = 0; v < 3; ++v)
            same(fetch(strided.final, memory.memory, v, 2).fetched_offset[0], 0u, "constant offset with a stride");
    }
    // A per-vertex binding with a base vertex reads from base + vertex.
    {
        Memory memory;
        VertexState state;
        state.buffers[0] = vertex_buffer(0x100000, 15 * 12, 12);
        state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
        Draw draw = triangle(3, 1);
        draw.base_vertex = 10;
        state.draws.push_back(draw);
        memory.add(0x100000, pattern(180, 4));
        const VfdStream stream = decoded(checked_encode(state));
        for (uint32_t v = 0; v < 3; ++v)
            same(fetch(stream.final, memory.memory, v, 0).fetched_offset[0], (10 + v) * 12,
                 "base vertex offset");
        draw.base_vertex = 13;   // vertices 13, 14, 15: the last one is past the buffer
        state.draws[0] = draw;
        // The draw is the hardware's: VFD_VERTEX_BUFFER_SIZE is the binding's byte size, and the fetch past it
        // reads 0 without touching memory (W-136 V24, measured on the A830 with mtltexvtx vtxoob / instoob).
        const VfdStream past = decoded(checked_encode(state));
        same(past.final.binding[0].size, 15u * 12, "VFD_VERTEX_BUFFER_SIZE is the binding's byte size");
        uint32_t inside = 0;
        std::memcpy(&inside, memory.owned[0].data() + 14 * 12, 4);
        same(fetch(past.final, memory.memory, 1, 0).regs[0], inside, "the last vertex inside reads memory");
        const FetchRecord last = fetch(past.final, memory.memory, 2, 0);
        same(last.fetched_offset[0], 15u * 12, "the fetch past the end");
        for (uint32_t c = 0; c < 3; ++c)
            same(last.regs[c], 0u, "a fetch past VFD_VERTEX_BUFFER_SIZE reads 0");
    }
}

// vertex_id, instance_id and the base parameters: the registers they land in.
void sysvals_test()
{
    Memory memory;
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000, 16 * 12, 12);
    state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
    SystemValues& sys = state.system_values;
    sys.vertex_id = true;
    sys.vertex_id_regid = 24;
    sys.instance_id = true;
    sys.instance_id_regid = 25;
    sys.base_vertex = true;
    sys.base_instance = true;
    sys.base_params_offset = 9;
    Draw draw = triangle(3, 2);
    draw.base_vertex = 10;
    draw.base_instance = 3;
    state.draws.push_back(draw);
    memory.add(0x100000, pattern(192, 5));
    const std::vector<uint32_t> words = checked_encode(state);
    const VfdStream stream = decoded(words);
    same(stream.final.cntl[1], 24u | 25u << 8 | 0xf8u << 16 | 0xf8u << 24, "VFD_CNTL_1");
    same(stream.final.pc_vs_input_cntl, 1u | 2u << 6, "one decode, two sidebands");
    REQUIRE(stream.draws[0].base_params);
    same(stream.draws[0].base_vertex, 10u, "base vertex parameters");
    same(stream.draws[0].base_instance, 3u, "base instance parameters");
    same(stream.draws[0].regs.index_offset, 10u, "VFD_INDEX_OFFSET");
    same(stream.draws[0].regs.instance_start_offset, 3u, "VFD_INSTANCE_START_OFFSET");
    // The packet: ST6_CONSTANTS | SS6_DIRECT | SB6_VS_SHADER, one vec4.
    const size_t load = stream.draws[0].word - 8;
    REQUIRE(load < words.size());
    uint32_t kit_header = 0;
    REQUIRE(AdrenoPM4Type7(kOpcodeLoadState6Geom, 7, &kit_header) == AdrenoPM4Success);
    same(words[load], kit_header, "the load precedes the draw");
    same(words[load + 1], 9u | 1u << 14 | 8u << 18 | 1u << 22, "CP_LOAD_STATE6_0");
    same(words[load + 4], 0u, "draw id");
    same(words[load + 5], 10u, "base vertex const");
    same(words[load + 6], 3u, "base instance const");

    std::vector<FetchRecord> records;
    std::string error;
    REQUIRE(simulate_draw(stream, 0, memory.memory, 16, &records, &error));
    same(records.size(), size_t(6), "records");
    for (size_t i = 0; i < records.size(); ++i) {
        const uint32_t instance = uint32_t(i / 3), vertex = uint32_t(i % 3);
        const FetchRecord& record = records[i];
        same(record.vertex_id, 10u + vertex, "vertex_id includes the base vertex");
        same(record.instance_id, 3u + instance, "instance_id includes the base instance");
        same(record.regs[24], record.vertex_id, "REGID4VTX");
        same(record.regs[25], record.instance_id, "REGID4INST");
        same(record.base_vertex, 10u, "the record carries the base parameters");
        same(record.base_instance, 3u, "the record carries the base parameters");
        same(record.regs[26], kUnwrittenRegister, "nothing else is written");
    }
    // Without the base inputs there is no load, and the offsets still apply.
    sys.base_vertex = sys.base_instance = false;
    const VfdStream plain = decoded(checked_encode(state));
    REQUIRE(!plain.draws[0].base_params);
    same(fetch(plain.draws[0].regs, memory.memory, 0).vertex_id, 10u, "vertex_id keeps the base");
}

// The words of one full state and four draws, written out by hand with the
// kit's header builders: buffer 1 is null, attribute 2 is a gap.
// One full state: a 64-bit binding, a null binding, an instanced binding, a
// gap at attribute 2, both sideband inputs, and one draw of each kind. The
// base value inputs are not here: they cannot ride an indirect draw.
VertexState full_state()
{
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000004ull, 0x1000, 16);
    VertexBuffer colors = vertex_buffer(0x2000, 0x40, 8);
    colors.step_function = StepFunction::PerInstance;
    colors.step_rate = 3;
    state.buffers[2] = colors;
    state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
    state.attributes[1] = attribute(VertexFormat::UChar4NormalizedBgra, 12, 0, 8);
    state.attributes[1].used_mask = 0x3;
    state.attributes[3] = attribute(VertexFormat::Half2, 0, 2, 16);
    SystemValues& sys = state.system_values;
    sys.vertex_id = true;
    sys.vertex_id_regid = 24;
    sys.instance_id = true;
    sys.instance_id_regid = 25;
    state.index_buffer = {0x3000, 0x20};
    state.indirect_args = {0x4000, 28};
    Draw direct = triangle(3, 5);
    direct.base_vertex = 4;
    direct.base_instance = 2;
    Draw indexed = triangle(6, 1);
    indexed.index_type = IndexType::UInt16;
    indexed.first_index = 1;
    Draw indirect = triangle(2, 2);
    indirect.indirect = true;
    indirect.args_offset = 12;
    Draw indirect_indexed = triangle(0, 2);
    indirect_indexed.indirect = true;
    indirect_indexed.index_type = IndexType::UInt32;
    state.draws = {direct, indexed, indirect, indirect_indexed};
    return state;
}

// A direct draw that carries the base parameters.
VertexState base_state()
{
    VertexState state = triangle_state();
    state.buffers[0] = vertex_buffer(0x100000, 16 * 12, 12);
    state.system_values.base_vertex = true;
    state.system_values.base_instance = true;
    state.system_values.base_params_offset = 9;
    Draw draw = triangle(3, 5);
    draw.base_vertex = 4;
    draw.base_instance = 2;
    state.draws = {draw};
    return state;
}

void stream_shape_test()
{
    const VertexState state = full_state();

    std::vector<uint32_t> expected;
    const auto h7 = [&](uint32_t opcode, size_t size) {
        uint32_t header = 0;
        REQUIRE(AdrenoPM4Type7(opcode, uint32_t(size), &header) == AdrenoPM4Success);
        expected.push_back(header);
    };
    const auto h4 = [&](uint32_t reg, size_t size) {
        uint32_t header = 0;
        REQUIRE(AdrenoPM4Type4(reg, uint32_t(size), &header) == AdrenoPM4Success);
        expected.push_back(header);
    };
    const auto put = [&](std::initializer_list<uint32_t> values) {
        expected.insert(expected.end(), values.begin(), values.end());
    };
    const auto pc = [&](uint32_t value, uint32_t restart) {
        h4(kRegPcCntl, 1);
        put({value});
        h4(kRegVpcPcCntl, 1);
        put({value});
        h4(kRegPcRestartIndex, 1);
        put({restart});
    };

    h7(kOpcodeWaitForIdle, 0);
    h4(kRegVfdCntl, 7);
    put({4 | 4u << 8, 24 | 25u << 8 | 0xf8u << 16 | 0xf8u << 24, 0x0000f8f8u, 0xf8f8f8f8u, 0xf8u,
         0x0000f8f8u, 0});
    h4(kRegPcVsInputCntl, 1);
    put({4 | 2u << 6});
    h4(kRegVfdDestCntl, 4);
    put({0x7, 0x3 | 8u << 4, 0xf80u, 0x3 | 16u << 4});
    h4(kRegVfdDecode, 8);
    put({0x74u << 20 | 1u << 30 | 1u << 31, 1,
         12u << 5 | 0x30u << 20 | 1u << 28 | 1u << 30 | 1u << 31, 1,
         0, 0,
         2 | 1u << 17 | 0x45u << 20 | 1u << 30 | 1u << 31, 3});
    h4(kRegVfdModeCntl, 1);
    put({3});
    h4(kRegVfdVertexBuffer, 3);
    put({4, 1, 0x1000});
    h4(kRegVfdVertexBuffer + 3, 1);
    put({16});
    h4(kRegVfdVertexBuffer + 4, 3);
    put({0, 0, 0});
    h4(kRegVfdVertexBuffer + 7, 1);
    put({0});
    h4(kRegVfdVertexBuffer + 8, 3);
    put({0x2000, 0, 0x40});
    h4(kRegVfdVertexBuffer + 11, 1);
    put({8});
    // Draw 0: a direct triangle with a base vertex and a base instance.
    pc(2, 0);
    h4(kRegVfdIndexOffset, 2);
    put({4, 2});
    h7(kOpcodeDrawIndxOffset, 3);
    put({4 | 2u << 6 | 1u << 8, 5, 3});
    // Draw 1: sixteen-bit indices from 1, six of them, restart on.
    pc(3, 0xffffu);
    h4(kRegVfdIndexOffset, 2);
    put({0, 0});
    h7(kOpcodeDrawIndxOffset, 7);
    put({4 | 1u << 8 | 1u << 10, 1, 6, 1, 0x3000, 0, 16});
    // Draw 2: the indirect arguments at 0x4000 + 12.
    pc(2, 0);
    h7(kOpcodeWaitForMe, 0);
    h7(kOpcodeDrawIndirect, 3);
    put({4 | 2u << 6 | 1u << 8, 0x400c, 0});
    // Draw 3: thirty-two bit indices, the arguments at 0x4000.
    pc(3, 0xffffffffu);
    h7(kOpcodeWaitForMe, 0);
    h7(kOpcodeDrawIndxIndirect, 6);
    put({4 | 1u << 8 | 2u << 10, 0x3000, 0, 8, 0x4000, 0});

    const std::vector<uint32_t> words = checked_encode(state);
    REQUIRE(words == expected);
    const VfdStream stream = decoded(words);
    same(stream.draws.size(), size_t(4), "draws");
    same(stream.final.binding[0].base, 0x100000004ull, "the 64-bit base is split and joined");
    same(stream.final.binding[1].base, 0u, "null binding base");
    same(stream.final.binding[2].base, 0x2000ull, "binding 2 base");
    same(stream.final.decode[2].instr, 0u, "the gap is a zero fetch");
    same(stream.final.decode[2].dest, 0xf80u, "the gap writes nothing");
    same(stream.draws[0].opcode, kOpcodeDrawIndxOffset, "draw 0 opcode");
    REQUIRE(!stream.draws[0].indexed && !stream.draws[0].indirect);
    same(stream.draws[1].first_index, 1u, "FIRST_INDX");
    same(stream.draws[1].max_indices, 16u, "MAX_INDICES is the whole index buffer");
    same(stream.draws[2].opcode, kOpcodeDrawIndirect, "draw 2 opcode");
    same(stream.draws[2].args_address, 0x400cull, "the arguments address");
    REQUIRE(stream.draws[3].indexed && stream.draws[3].indirect);
    same(stream.draws[3].index_bytes, 4u, "index bytes");
    same(stream.draws[3].max_indices, 8u, "eight 32-bit indices");
    same(stream.draws[3].regs.restart_index, 0xffffffffu, "restart index before draw 3");
}

// Indexed draws: the index buffer picks the vertex, the restart index fetches
// nothing, a first index and a base vertex move both.
void indexed_test()
{
    Memory memory;
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000, 6 * 12, 12);
    state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
    state.system_values.vertex_id = true;
    state.system_values.vertex_id_regid = 8;
    state.index_buffer = {0x2000, 12};
    memory.add(0x100000, pattern(72, 1));
    memory.add(0x2000, {0, 0, 2, 0, 1, 0, 0xff, 0xff, 3, 0, 1, 0});
    Draw draw = triangle(6, 1);
    draw.index_type = IndexType::UInt16;
    state.draws.push_back(draw);
    const VfdStream stream = decoded(checked_encode(state));
    same(stream.final.pc_cntl & 1u, 1u, "primitive restart");
    same(stream.final.restart_index, 0xffffu, "the restart index of UInt16");
    std::vector<FetchRecord> records;
    std::string error;
    REQUIRE(simulate_draw(stream, 0, memory.memory, 16, &records, &error));
    same(records.size(), size_t(6), "one record per index");
    const uint32_t indices[6] = {0, 2, 1, 0xffff, 3, 1};
    for (size_t i = 0; i < 6; ++i) {
        const FetchRecord& record = records[i];
        same(record.index, indices[i], "the index in order");
        same(record.restart, i == 3, "the restart index");
        if (i == 3)
            continue;
        same(record.regs[8], indices[i], "vertex_id is the index");
        same(record.fetched_offset[0], indices[i] * 12, "the index picks the vertex");
    }

    // Thirty-two bit indices, a first index and a base vertex.
    state.index_buffer = {0x2400, 20};
    memory.add(0x2400, {7, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0});
    state.buffers[0] = vertex_buffer(0x180000, 20 * 12, 12);
    memory.add(0x180000, pattern(240, 6));
    Draw wide = triangle(2, 1);
    wide.primitive = PrimitiveType::Line;
    wide.index_type = IndexType::UInt32;
    wide.first_index = 1;
    wide.base_vertex = 5;
    state.draws = {wide};
    const VfdStream wider = decoded(checked_encode(state));
    same(wider.final.restart_index, 0xffffffffu, "the restart index of UInt32");
    same(wider.draws[0].index_bytes, 4u, "index bytes");
    same(wider.draws[0].index_address, 0x2400ull, "index address");
    same(wider.draws[0].max_indices, 5u, "five 32-bit indices");
    REQUIRE(simulate_draw(wider, 0, memory.memory, 16, &records, &error));
    same(records.size(), size_t(2), "two indices");
    same(records[0].index, 0u, "first index");
    same(records[0].vertex_id, 5u, "vertex_id adds the base vertex");
    same(records[0].fetched_offset[0], 60u, "the fetch adds the base vertex");
    same(records[1].vertex_id, 8u, "vertex_id of the second index");
    same(records[1].fetched_offset[0], 96u, "the second fetch");

    // Restart off: the largest index is an ordinary vertex.
    state.primitive_restart = false;
    state.index_buffer = {0x2800, 6};
    memory.add(0x2800, {0xff, 0xff, 1, 0, 2, 0});
    state.buffers[0] = vertex_buffer(0x1c0000, 0x10000 * 12, 12);   // room for index 0xffff
    memory.add(0x1c0000, pattern(0x10000 * 12, 7));
    Draw largest = triangle(3, 1);
    largest.index_type = IndexType::UInt16;
    state.draws = {largest};
    const VfdStream plain = decoded(checked_encode(state));
    same(plain.final.pc_cntl & 1u, 0u, "restart is off");
    REQUIRE(simulate_draw(plain, 0, memory.memory, 16, &records, &error));
    same(records.size(), size_t(3), "three records, none a restart");
    for (const FetchRecord& record : records)
        REQUIRE(!record.restart);
    same(records[0].index, 0xffffu, "the largest index is fetched");
    same(records[0].fetched_offset[0], 0xffffu * 12, "at its own vertex");
}

// Indirect draws: the counts come from memory, and the CP applies the bases.
void indirect_test()
{
    Memory memory;
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000, 16 * 12, 12);
    state.attributes[0] = attribute(VertexFormat::Float3, 0, 0, 0);
    state.system_values.vertex_id = true;
    state.system_values.vertex_id_regid = 8;
    state.system_values.instance_id = true;
    state.system_values.instance_id_regid = 9;
    state.index_buffer = {0x3000, 16};
    state.indirect_args = {0x4000, 28};
    memory.add(0x100000, pattern(192, 1));
    memory.add(0x3000, {2, 0, 3, 0, 0xff, 0xff, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    // {vertexCount 3, instanceCount 2, firstVertex 5} then
    // {indexCount 3, instanceCount 1, firstIndex 1, vertexOffset 4}.
    memory.add(0x4000, {3, 0, 0, 0, 2, 0, 0, 0, 5, 0, 0, 0, 3, 0, 0, 0, 1, 0, 0, 0,
                         1, 0, 0, 0, 4, 0, 0, 0});
    Draw plain = triangle(8, 2);       // the counts the CP uses are the arguments'
    plain.indirect = true;
    Draw indexed = triangle(0, 1);
    indexed.indirect = true;
    indexed.index_type = IndexType::UInt16;
    indexed.args_offset = 12;
    state.draws = {plain, indexed};
    const std::vector<uint32_t> words = checked_encode(state);
    const VfdStream stream = decoded(words);
    REQUIRE(stream.draws[0].indirect && !stream.draws[0].indexed);
    same(stream.draws[0].args_address, 0x4000ull, "arguments of draw 0");
    same(stream.draws[0].regs.index_offset, 0u, "no VFD_INDEX_OFFSET before an indirect draw");
    uint32_t kit_header = 0;
    REQUIRE(AdrenoPM4Type7(kOpcodeWaitForMe, 0, &kit_header) == AdrenoPM4Success);
    same(words[stream.draws[0].word - 1], kit_header, "CP_WAIT_FOR_ME precedes the indirect draw");
    same(words[stream.draws[1].word - 1], kit_header, "CP_WAIT_FOR_ME precedes the indirect draw");
    REQUIRE(stream.draws[1].indexed && stream.draws[1].indirect);
    same(stream.draws[1].args_address, 0x400cull, "arguments of draw 1");
    same(stream.draws[1].index_address, 0x3000ull, "index buffer of draw 1");

    std::vector<FetchRecord> records;
    std::string error;
    REQUIRE(simulate_draw(stream, 0, memory.memory, 16, &records, &error));
    same(records.size(), size_t(6), "3 vertices of 2 instances");
    for (size_t i = 0; i < 6; ++i) {
        same(records[i].vertex_id, 5u + i % 3, "firstVertex from memory");
        same(records[i].instance_id, uint32_t(i / 3), "instance from memory");
    }
    REQUIRE(simulate_draw(stream, 1, memory.memory, 16, &records, &error));
    same(records.size(), size_t(3), "3 indices");
    same(records[0].index, 3u, "index 1 of the buffer");
    same(records[0].vertex_id, 7u, "index + vertexOffset");
    REQUIRE(records[1].restart);
    same(records[2].index, 1u, "index 3 of the buffer");
    same(records[2].vertex_id, 5u, "index + vertexOffset");

    // The full Metal packet takes both bases from the buffer at execution,
    // including a signed indexed vertex offset and a nonzero base instance.
    state.indirect_args = {0x5000, 20};
    state.draws = {{.indirect = true, .index_type = IndexType::UInt16, .indirect_multi = true}};
    const auto full_words = checked_encode(state);
    const VfdStream full = decoded(full_words);
    same(full.draws[0].opcode, kOpcodeDrawIndirectMulti, "full-record hardware opcode");
    same(full_words[full.draws[0].word - 1], kit_header, "full record waits for ME");
    memory.add(0x5000, {3, 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 9, 0, 0, 0});
    REQUIRE(simulate_draw(full, 0, memory.memory, 16, &records, &error));
    same(records.size(), size_t(6), "late record provides both counts");
    same(records[0].vertex_id, 2u, "signed base vertex from the full record");
    same(records[0].instance_id, 9u, "base instance from the full record");
    same(records[3].instance_id, 10u, "second instance follows the base instance");
}

// An attribute wider than its stride (a float4 at stride 8: consecutive vertices overlap) is legal in Metal and
// Vulkan: each vertex fetches its 16 bytes at 8 * v; a fetch across the binding's end is VFD_VERTEX_BUFFER_SIZE's.
void overlap_test()
{
    Memory memory;
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000, 32, 8);
    state.attributes[0] = attribute(VertexFormat::Float4, 0, 0, 0);
    state.draws.push_back(triangle(3, 1));
    const std::vector<uint8_t>& data = memory.add(0x100000, pattern(32, 23));
    const VfdStream stream = decoded(checked_encode(state));
    for (uint32_t v = 0; v < 3; ++v) {
        const FetchRecord record = fetch(stream.final, memory.memory, v);
        same(record.fetched_offset[0], 8 * v, "the fetch follows the stride");
        for (uint32_t c = 0; c < 4; ++c)
            same(record.regs[c], read_le(data.data() + 8 * v + 4 * c, 4), "overlapping float4 component");
    }
    // The third vertex ends at byte 32: with one byte less its fetch crosses the end. The draw is drawn and that
    // fetch reads 0 (W-136 V24: measured on the A830 with mtltexvtx inststraddle), the vertices inside read memory.
    state.buffers[0] = vertex_buffer(0x100000, 31, 8);
    const VfdStream across = decoded(checked_encode(state));
    for (uint32_t c = 0; c < 4; ++c)
        same(fetch(across.final, memory.memory, 1).regs[c], read_le(data.data() + 8 + 4 * c, 4), "vertex 1 inside");
    const FetchRecord last = fetch(across.final, memory.memory, 2);
    for (uint32_t c = 0; c < 4; ++c)
        same(last.regs[c], 0u, "a fetch across VFD_VERTEX_BUFFER_SIZE reads 0");
}

// A fetch outside the memory the host maps is the fault the checks prevent.
void simulator_fault_test()
{
    Memory memory;
    VertexState state = triangle_state();
    memory.add(0x100000, pattern(24, 1));           // two vertices of three
    const VfdStream stream = decoded(checked_encode(state));
    std::string error;
    FetchRecord record;
    REQUIRE(!simulate_vertex_fetch(stream.final, memory.memory, 2, 0, &record, &error));
    REQUIRE(error.find("faults") != std::string::npos);
    REQUIRE(fetch(stream.final, memory.memory, 1).index == 1u);   // the second vertex is inside
    std::vector<FetchRecord> records;
    REQUIRE(!simulate_draw(stream, 0, memory.memory, 16, &records, &error));
    same(records.size(), size_t(0), "no records after a fault");
    // The index buffer the builder was told about is shorter in memory.
    state.index_buffer = {0x2000, 8};
    memory.add(0x2000, {0, 0, 1, 0});
    Draw draw = triangle(3, 1);
    draw.index_type = IndexType::UInt16;
    state.draws = {draw};
    const VfdStream indexed = decoded(checked_encode(state));
    REQUIRE(!simulate_draw(indexed, 0, memory.memory, 16, &records, &error));
    REQUIRE(error.find("index fetch faults") != std::string::npos);
    // Nothing at all: every access is outside.
    const VertexMemory empty;
    REQUIRE(!simulate_vertex_fetch(stream.final, empty, 0, 0, &record, &error));
    // More vertices than the caller will record.
    memory.add(0x100000, pattern(36, 1));
    REQUIRE(!simulate_draw(stream, 0, memory.memory, 2, &records, &error));
    REQUIRE(error.find("max_records") != std::string::npos);
    REQUIRE(simulate_draw(stream, 0, memory.memory, 3, &records, &error));
}

// Every rule the builder proves: each state is refused, by the encoder and
// again by the validator's half of the state.
void refusal_test()
{
    const auto indexed = [](VertexState& state) {
        state.index_buffer = {0x2000, 12};
        Draw draw = triangle(6, 1);
        draw.index_type = IndexType::UInt16;
        state.draws = {draw};
    };
    const auto indirect = [](VertexState& state) {
        state.indirect_args = {0x4000, 28};
        Draw draw = triangle(4, 1);
        draw.indirect = true;
        state.draws = {draw};
    };
    const auto instances = [](VertexState& state) {
        VertexBuffer colors = vertex_buffer(0x200000, 32, 8);
        colors.step_function = StepFunction::PerInstance;
        colors.step_rate = 2;
        state.buffers[1] = colors;
        state.attributes[1] = attribute(VertexFormat::Float2, 0, 1, 8);
        state.draws = {triangle(3, 10)};
    };
    struct Case {
        const char* name;
        std::function<void(VertexState&)> mutate;
        const char* phrase;
    };
    const Case cases[] = {
        {"binding at zero", [](VertexState& s) { s.buffers[0].iova = 0; }, "below 2^48"},
        {"binding at 2^48", [](VertexState& s) { s.buffers[0].iova = kIovaLimit; }, "below 2^48"},
        {"binding ending past 2^48",
         [](VertexState& s) { s.buffers[0].iova = kIovaLimit - 4; s.buffers[0].byte_size = 8; },
         "below 2^48"},
        {"binding at 2^48 - 4 of four bytes is fine",
         [](VertexState& s) { s.buffers[0].iova = kIovaLimit - 0x1000; }, nullptr},
        {"empty binding", [](VertexState& s) { s.buffers[0].byte_size = 0; }, "below 2^48"},
        {"binding over four gigabytes",
         [](VertexState& s) { s.buffers[0].byte_size = 0x100000000ull; }, "VFD_FETCH_SIZE"},
        {"stride 4096", [](VertexState& s) { s.buffers[0].stride = 4096; }, "VFD_BINDING_STRIDE"},
        {"stride 4095 is fine",
         [](VertexState& s) {
             s.buffers[0].stride = 4095;
             s.buffers[0].byte_size = 0x10000;
             s.attributes[0].offset = 4095 - 12;
         },
         nullptr},
        {"constant step with a stride",
         [](VertexState& s) {
             s.buffers[0].step_function = StepFunction::Constant;
             s.buffers[0].byte_size = 12;
         },
         nullptr},
        {"per-instance step rate zero",
         [](VertexState& s) {
             s.buffers[0].step_function = StepFunction::PerInstance;
             s.buffers[0].step_rate = 0;
         },
         "step rate of zero"},
        {"per-patch step", [](VertexState& s) { s.buffers[0].step_function = StepFunction(3); },
         "step function is not"},
        {"attribute on an unbound buffer",
         [](VertexState& s) { s.attributes[0].buffer_index = 5; }, "unbound"},
        {"attribute offset 4096", [](VertexState& s) { s.attributes[0].offset = 4096; },
         "VFD_DECODE OFFSET"},
        // Wider than the stride is legal (vertices overlap, overlap_test): only the end of the buffer bounds it.
        {"attribute past the stride is fine",
         [](VertexState& s) { s.attributes[0].format = VertexFormat::Float4; s.attributes[0].offset = 4; },
         nullptr},
        {"attribute past the buffer",
         [](VertexState& s) {
             s.buffers[0].stride = 0;
             s.attributes[0].format = VertexFormat::Float4;
             s.attributes[0].offset = 4096 - 12;
         },
         "ends past its"},
        {"register not at x", [](VertexState& s) { s.attributes[0].shader_regid = 4; },
         "x component"},
        {"register past r31", [](VertexState& s) { s.attributes[0].shader_regid = 256; },
         "x component"},
        {"mask of a missing component is the shader's",
         [](VertexState& s) { s.attributes[0].used_mask = 0x8; }, nullptr},
        {"mask past four components", [](VertexState& s) { s.attributes[0].used_mask = 0x10; }, "used_mask"},
        {"narrow mask is fine",
         [](VertexState& s) { s.attributes[0].used_mask = 0x1; }, nullptr},
        {"two attributes on r0",
         [](VertexState& s) { s.attributes[1] = attribute(VertexFormat::Float, 0, 0, 0); },
         "overlaps"},
        {"vertex_id on the position's register",
         [](VertexState& s) { s.system_values.vertex_id = true; s.system_values.vertex_id_regid = 2; },
         "overlaps"},
        {"vertex_id on the next register is fine",
         [](VertexState& s) {
             s.system_values.vertex_id = true;
             s.system_values.vertex_id_regid = 8;
             s.buffers[0].byte_size = 0x1000;
         },
         nullptr},
        {"vertex_id_regid over eight bits",
         [](VertexState& s) { s.system_values.vertex_id = true; s.system_values.vertex_id_regid = 0x1f8; },
         "REGID4VTX"},
        {"instance_id_regid over eight bits",
         [](VertexState& s) { s.system_values.instance_id = true; s.system_values.instance_id_regid = 300; },
         "REGID4INST"},
        {"base parameters past DST_OFF",
         [](VertexState& s) { s.system_values.base_vertex = true; s.system_values.base_params_offset = 0x4000; },
         "DST_OFF"},
        {"no instances", [](VertexState& s) { s.draws[0].instance_count = 0; }, "no instances"},
        {"no vertices", [](VertexState& s) { s.draws[0].vertex_count = 0; }, "no vertices"},
        {"unknown primitive", [](VertexState& s) { s.draws[0].primitive = PrimitiveType(7); },
         "primitive is not"},
        {"unknown index type", [](VertexState& s) { s.draws[0].index_type = IndexType(3); },
         "index type is not"},
        {"index fields without an index buffer",
         [](VertexState& s) { s.draws[0].first_index = 1; }, "not indexed"},
        {"index buffer on an odd address",
         [&](VertexState& s) { indexed(s); s.index_buffer.iova = 0x2001; },
         "aligned to its index size"},
        {"32-bit index buffer on a two-byte address",
         [&](VertexState& s) { indexed(s); s.index_buffer.iova = 0x2002; s.draws[0].index_type = IndexType::UInt32; },
         "aligned to its index size"},
        {"index buffer at 2^48",
         [&](VertexState& s) { indexed(s); s.index_buffer.iova = kIovaLimit; },
         "below 2^48"},
        {"index buffer with no bytes",
         [&](VertexState& s) { indexed(s); s.index_buffer.byte_size = 0; },
         "below 2^48"},
        {"index count past the buffer",
         [&](VertexState& s) { indexed(s); s.draws[0].vertex_count = 9; }, "runs past the index buffer"},
        {"first index past the buffer",
         [&](VertexState& s) { indexed(s); s.draws[0].first_index = 6; }, "runs past the index buffer"},
        // Fetches past a binding are VFD_VERTEX_BUFFER_SIZE's to clamp, not the CPU's to refuse (W-136 V24).
        {"vertex fetch past the binding is drawn",
         [](VertexState& s) { s.draws[0].base_vertex = 400; }, nullptr},
        {"instances fetch past the binding is drawn", [&](VertexState& s) { instances(s); }, nullptr},
        {"instances that fit are fine",
         [&](VertexState& s) { instances(s); s.draws[0].instance_count = 8; }, nullptr},
        {"indirect arguments at zero",
         [&](VertexState& s) { indirect(s); s.indirect_args.iova = 0; },
         "indirect arguments are not a range below 2^48"},
        {"indirect arguments at 2^48",
         [&](VertexState& s) { indirect(s); s.indirect_args.iova = kIovaLimit; },
         "indirect arguments are not a range below 2^48"},
        {"indirect offset on an odd address",
         [&](VertexState& s) { indirect(s); s.draws[0].args_offset = 2; }, "4-byte aligned"},
        {"indirect arguments past their buffer",
         [&](VertexState& s) { indirect(s); s.draws[0].args_offset = 20; }, "end past their buffer"},
        {"indirect draw with a base vertex",
         [&](VertexState& s) { indirect(s); s.draws[0].base_vertex = 5; }, "carries base values"},
        {"base inputs on an indirect draw",
         [&](VertexState& s) { indirect(s); s.system_values.base_vertex = true; },
         "CP_DRAW_INDIRECT_MULTI"},
        {"indirect draw names no counts",
         [&](VertexState& s) { indirect(s); s.draws[0].vertex_count = 0; s.draws[0].instance_count = 0; },
         nullptr},
        {"indirect indexed draw is fine",
         [&](VertexState& s) {
             indirect(s);
             s.draws[0].index_type = IndexType::UInt16;
             s.draws[0].vertex_count = 0;
             s.index_buffer = {0x2000, 12};
         },
         nullptr},
    };
    const std::vector<uint32_t> good = checked_encode(triangle_state());
    for (const Case& case_ : cases) {
        VertexState state = triangle_state();
        case_.mutate(state);
        if (!case_.phrase) {
            checked_encode(state);   // the control: the boundary itself is accepted
            continue;
        }
        const std::string message = refusal([&] { encode_vfd_stream(state); });
        if (message.find(case_.phrase) == std::string::npos)
            throw std::runtime_error(std::string(case_.name) + ": refused as \"" + message + "\"");
        std::string error;
        if (validate_vfd_stream(good, state, &error))
            throw std::runtime_error(std::string(case_.name) + ": the validator took the state");
        if (error.find("state refused") == std::string::npos ||
            error.find(case_.phrase) == std::string::npos)
            throw std::runtime_error(std::string(case_.name) + ": validator said \"" + error + "\"");
    }
}

// A draw whose count is not a whole number of primitives is a draw (Maps 3D on Step 74:
// `command_buffer_failed op=renderDraw ... count is not whole primitives (draw 0)` on
// DaVinci::elevatedFillNoWidthClip). Metal draws the complete primitives and drops the
// incomplete one: measured on the system device with API validation enabled, where a triangle
// list of four, a line list of three and a triangle strip of two all complete without an
// error and draw exactly their whole primitives. The stream carries the requested count.
void incomplete_primitives_test()
{
    struct Case { PrimitiveType primitive; uint32_t count; uint32_t whole; };
    const Case cases[] = {
        {PrimitiveType::Triangle, 4, 1},      {PrimitiveType::Triangle, 7, 2},
        {PrimitiveType::Triangle, 1, 0},      {PrimitiveType::Triangle, 2, 0},
        {PrimitiveType::Line, 3, 1},          {PrimitiveType::Line, 1, 0},
        {PrimitiveType::TriangleStrip, 2, 0}, {PrimitiveType::TriangleStrip, 5, 3},
        {PrimitiveType::LineStrip, 1, 0},     {PrimitiveType::LineStrip, 4, 3},
        {PrimitiveType::Point, 1, 1},
    };
    for (const Case& case_ : cases) {
        (void)case_.whole;
        {
            VertexState state = triangle_state();
            Draw draw = triangle(case_.count, 2);
            draw.primitive = case_.primitive;
            state.draws = {draw};
            const VfdStream stream = decoded(checked_encode(state));
            REQUIRE(stream.draws.size() == 1);
            same(stream.draws[0].count, case_.count, "a non-multiple vertex count reaches the draw");
            same(stream.draws[0].instances, 2u, "instances of a non-multiple draw");
        }
        {
            // The same through an index buffer: 16-bit indices of the same count.
            VertexState state = triangle_state();
            state.index_buffer = {0x2000, 2 * case_.count};
            Draw draw = triangle(case_.count, 1);
            draw.primitive = case_.primitive;
            draw.index_type = IndexType::UInt16;
            state.draws = {draw};
            const VfdStream stream = decoded(checked_encode(state));
            REQUIRE(stream.draws.size() == 1 && stream.draws[0].indexed);
            same(stream.draws[0].count, case_.count, "a non-multiple index count reaches the draw");
        }
    }
    // Nothing to draw is still nothing to encode: the empty draws are refused by name.
    for (const PrimitiveType primitive : {PrimitiveType::Triangle, PrimitiveType::Line,
                                          PrimitiveType::TriangleStrip}) {
        VertexState state = triangle_state();
        state.draws[0].primitive = primitive;
        state.draws[0].vertex_count = 0;
        REQUIRE(refusal([&] { encode_vfd_stream(state); }).find("no vertices") != std::string::npos);
    }
}

// Metal's patch draws: one control point per patch, PATCH_TYPE and TESS_ENABLE in the initiator and
// the subdraw size before the draw (Turnip's tu_draw_initiator and tu6_draw_common).
void patch_draw_test()
{
    struct Case { PrimitiveType primitive; uint32_t initiator; };
    // DI_PT_PATCHES1 32, DI_SRC_SEL_AUTO_INDEX 2 << 6, USE_VISIBILITY 1 << 8, TESS_ENABLE 1 << 17.
    for (const Case& case_ : {Case{PrimitiveType::TrianglePatch, 0x211a0u}, Case{PrimitiveType::QuadPatch, 0x201a0u}}) {
        VertexState state;
        state.system_values = {.vertex_id = true, .vertex_id_regid = 0, .instance_id = true, .instance_id_regid = 1};
        Draw draw;
        draw.primitive = case_.primitive;
        draw.vertex_count = 7;
        draw.instance_count = 3;
        draw.base_vertex = 11;
        draw.base_instance = 2;
        draw.subdraw_size = 0x283;
        state.draws = {draw};
        const auto words = checked_encode(state);
        const VfdStream stream = decoded(words);
        REQUIRE(stream.draws.size() == 1);
        same(stream.draws[0].initiator, case_.initiator, "the patch draw initiator");
        same(stream.draws[0].subdraw_size, 0x283u, "the subdraw size");
        same(stream.draws[0].count, 7u, "the patch count");
        same(stream.draws[0].regs.index_offset, 11u, "patchStart is the vertex offset");
        // The indirect form is the four words of MTLDrawPatchIndirectArguments.
        state.draws[0] = {.indirect = true, .primitive = case_.primitive, .indirect_multi = true, .subdraw_size = 5};
        state.indirect_args = {0x4000, 16};
        const VfdStream indirect = decoded(checked_encode(state));
        same(indirect.draws.at(0).opcode, kOpcodeDrawIndirectMulti, "an indirect patch draw");
        same(indirect.draws.at(0).subdraw_size, 5u, "its subdraw size");
        state.draws = {draw};
        state.draws[0].subdraw_size = 0;
        REQUIRE(refusal([&] { encode_vfd_stream(state); }).find("no subdraw size") != std::string::npos);
        state.draws[0] = draw;
        state.draws[0].index_type = IndexType::UInt16;
        state.index_buffer = {0x2000, 64};
        REQUIRE(refusal([&] { encode_vfd_stream(state); }).find("through an index buffer") != std::string::npos);
    }
    VertexState plain = triangle_state();
    plain.draws[0].subdraw_size = 1;
    REQUIRE(refusal([&] { encode_vfd_stream(plain); }).find("draws no patches") != std::string::npos);
    // The hull and domain system values reach VFD_CNTL_2..4; without them the registers are clear.
    const auto cntl = [](const ShaderRegisters& registers) {
        // The layout with the shader's registers, in front of the standalone stream's draw.
        std::vector<uint32_t> words;
        const auto state = triangle_state();
        const piano::a830::detail::PacketWriter out(words);
        out.packet(kOpcodeWaitForIdle);
        const auto layout = encode_fetch_layout(out, state, &registers);
        std::array<BufferRange, kMaxBindings> buffers{};
        for (size_t i = 0; i < buffers.size(); ++i)
            buffers[i] = {state.buffers[i].iova, state.buffers[i].byte_size, state.buffers[i].stride};
        encode_fetch_buffers(out, layout, buffers);
        encode_draw(out, {}, state.system_values, state.draws.at(0));
        return decoded(words).draws.at(0).regs;
    };
    ShaderRegisters registers{};
    same(cntl(registers).cntl[2], 0xf8f8u, "no hull");
    same(cntl(registers).cntl[3], 0xf8f8f8f8u, "no domain");
    registers.patch_values = {0x0102u, 0x03040506u, 0xf8u};
    same(cntl(registers).cntl[2], 0x0102u, "the hull's values");
    same(cntl(registers).cntl[3], 0x03040506u, "the domain's values");
}

// The header word of the nth packet of one type and register or opcode.
size_t packet_at(std::span<const uint32_t> words, uint32_t type, uint32_t identifier, uint32_t nth = 0)
{
    std::vector<AdrenoPM4Packet> packets(words.size());
    size_t count = 0;
    REQUIRE(AdrenoPM4Plan(words.data(), words.size(), packets.data(), packets.size(), &count) ==
            AdrenoPM4Success);
    for (size_t i = 0; i < count; ++i) {
        if (packets[i].type == type && packets[i].identifier == identifier && !nth--)
            return packets[i].header_word;
    }
    throw std::runtime_error("no such packet");
}

struct Mutant {
    const char* name;
    std::function<void(std::vector<uint32_t>&)> mutate;
    const char* phrase;
};

// Every mutant of one stream: changed, refused, and refused for its own reason.
size_t refuse_mutants(const std::vector<uint32_t>& words, const VertexState& state,
                      const Mutant* mutants, size_t count)
{
    std::string error;
    if (!validate_vfd_stream(words, state, &error))
        throw std::runtime_error("the control stream does not validate: " + error);
    for (size_t i = 0; i < count; ++i) {
        std::vector<uint32_t> broken = words;
        mutants[i].mutate(broken);
        REQUIRE(broken != words);
        error.clear();
        if (validate_vfd_stream(broken, state, &error))
            throw std::runtime_error(std::string(mutants[i].name) +
                                     ": the validator took the mutant");
        if (error.find(mutants[i].phrase) == std::string::npos)
            throw std::runtime_error(std::string(mutants[i].name) + ": refused as \"" + error + "\"");
    }
    return count;
}

// Adversarial mutations of one real stream: each is refused, on its own
// ground. A mutation that does not change a word, or that the validator
// takes, or that fails for another reason, fails this test.
void mutation_test()
{
    const VertexState state = full_state();
    const std::vector<uint32_t> words = checked_encode(state);
    const VfdStream stream = decoded(words);
    const size_t cntl = packet_at(words, 4, kRegVfdCntl);
    const size_t dest = packet_at(words, 4, kRegVfdDestCntl);
    const size_t decode = packet_at(words, 4, kRegVfdDecode);
    const size_t vb0 = packet_at(words, 4, kRegVfdVertexBuffer);
    const size_t stride = packet_at(words, 4, kRegVfdVertexBuffer + 3);
    const size_t mode = packet_at(words, 4, kRegVfdModeCntl);
    const size_t input = packet_at(words, 4, kRegPcVsInputCntl);
    const size_t pc0 = packet_at(words, 4, kRegPcCntl);
    const size_t indexed = stream.draws[1].word;
    const size_t indirect = stream.draws[2].word;
    const size_t indexed_indirect = stream.draws[3].word;

    const Mutant mutants[] = {
        {"first packet removed",
         [](std::vector<uint32_t>& w) { w.erase(w.begin()); }, "CP_WAIT_FOR_IDLE"},
        {"VFD_CNTL written to the register after it",
         [&](std::vector<uint32_t>& w) { w[cntl] = pkt4_header(kRegVfdCntl + 7, 7); },
         "VFD_CNTL_0..6 is not where"},
        {"register outside vertex fetch",
         [&](std::vector<uint32_t>& w) { w[cntl] = pkt4_header(0xa100, 7); },
         "VFD_CNTL_0..6 is not where"},
        {"decode count three",
         [&](std::vector<uint32_t>& w) { w[cntl + 1] = 3 | 3u << 8; }, "VFD_DEST_CNTL is not where"},
        {"VFD_CNTL_0 bit outside the counts",
         [&](std::vector<uint32_t>& w) { w[cntl + 1] |= 1u << 20; },
         "VFD_CNTL_0 has bits outside"},
        {"vertex_id register emptied",
         [&](std::vector<uint32_t>& w) { w[cntl + 2] = (w[cntl + 2] & ~0xffu) | 0xf8u; },
         "not the encoding"},
        {"VFD_MODE_CNTL bit set",
         [&](std::vector<uint32_t>& w) { w[mode + 1] = 7; }, "VFD_MODE_CNTL has bits outside"},
        {"sideband count wrong",
         [&](std::vector<uint32_t>& w) { w[input + 1] = 4 | 1u << 6; }, "not the encoding"},
        {"PC_VS_INPUT_CNTL bit outside its fields",
         [&](std::vector<uint32_t>& w) { w[input + 1] |= 1u << 9; }, "PC_VS_INPUT_CNTL has bits outside"},
        {"destination mask widened",
         [&](std::vector<uint32_t>& w) { w[dest + 2] |= 0x8u; }, "not the encoding"},
        {"destination moved onto vertex_id",
         [&](std::vector<uint32_t>& w) { w[dest + 2] = 0x3 | 24u << 4; }, "not the encoding"},
        {"gap given a fetch",
         [&](std::vector<uint32_t>& w) { w[decode + 5] = 1; }, "disabled but its fetch is not zero"},
        {"decode of the null binding",
         [&](std::vector<uint32_t>& w) { w[decode + 7] = (w[decode + 7] & ~0x1fu) | 1u; },
         "fetches a binding that is not a range below 2^48"},
        {"UNK30 cleared",
         [&](std::vector<uint32_t>& w) { w[decode + 1] &= ~(1u << 30); }, "UNK30 clear"},
        {"FLOAT cleared on Float3",
         [&](std::vector<uint32_t>& w) { w[decode + 1] &= ~(1u << 31); },
         "FLOAT clear on a float format"},
        {"format NONE",
         [&](std::vector<uint32_t>& w) {
             w[decode + 1] = (w[decode + 1] & ~(0xffu << 20)) | 0xffu << 20;
         },
         "FORMAT is not a Gen8 vertex format"},
        {"swap on Half2",
         [&](std::vector<uint32_t>& w) {
             w[decode + 7] = (w[decode + 7] & ~(3u << 28)) | (1u << 28);
         },
         "FORMAT is not a Gen8 vertex format"},
        {"instanced step rate zero",
         [&](std::vector<uint32_t>& w) { w[decode + 8] = 0; }, "step rate of zero"},
        {"binding base at 2^48",
         [&](std::vector<uint32_t>& w) { w[vb0 + 2] = 0x10000u; }, "below 2^48"},
        {"binding base zero",
         [&](std::vector<uint32_t>& w) { w[vb0 + 1] = 0; w[vb0 + 2] = 0; }, "below 2^48"},
        {"binding size zero",
         [&](std::vector<uint32_t>& w) { w[vb0 + 3] = 0; }, "below 2^48"},
        {"binding stride 4096",
         [&](std::vector<uint32_t>& w) { w[stride + 1] = 4096; },
         "stride does not fit VFD_BINDING_STRIDE"},
        {"PC_CNTL restart off",
         [&](std::vector<uint32_t>& w) { w[pc0 + 1] = 0; w[pc0 + 3] = 0; }, "not the encoding"},
        {"PC_CNTL bit outside its switches",
         [&](std::vector<uint32_t>& w) { w[pc0 + 1] = 0x10; w[pc0 + 3] = 0x10; },
         "PC_CNTL has bits outside"},
        {"PC_CNTL and VPC_PC_CNTL headers swapped",
         [&](std::vector<uint32_t>& w) { std::swap(w[pc0], w[pc0 + 2]); },
         "PC_CNTL is not where the grammar has it"},
        {"VPC_PC_CNTL differs from PC_CNTL",
         [&](std::vector<uint32_t>& w) { w[pc0 + 3] ^= 1u; },
         "VPC_PC_CNTL is not the PC_CNTL dword"},
        {"restart index changed",
         [&](std::vector<uint32_t>& w) { w[pc0 + 5] = 7; }, "not the encoding"},
        {"base instance offset changed",
         [&](std::vector<uint32_t>& w) { w[pc0 + 8] = 9; }, "not the encoding"},
        {"CP_WAIT_FOR_ME before a direct draw",
         [&](std::vector<uint32_t>& w) {
             w.insert(w.begin() + long(pc0 + 6), pkt7_header(kOpcodeWaitForMe, 0));
         },
         "is not CP_DRAW_INDX_OFFSET"},
        // The payload words of a draw sit one after its header.
        {"indexed draw with no instances",
         [&](std::vector<uint32_t>& w) { w[indexed + 2] = 0; }, "no vertices or no instances"},
        {"first index past the buffer",
         [&](std::vector<uint32_t>& w) { w[indexed + 4] = 15; }, "runs past MAX_INDICES"},
        {"index buffer on an odd address",
         [&](std::vector<uint32_t>& w) { w[indexed + 5] = 0x3001; },
         "not aligned to its index size"},
        {"index buffer at 2^48",
         [&](std::vector<uint32_t>& w) { w[indexed + 6] = 0x10000u; }, "not aligned to its index size"},
        {"MAX_INDICES zero",
         [&](std::vector<uint32_t>& w) { w[indexed + 7] = 0; }, "MAX_INDICES is zero"},
        {"initiator: point list",
         [&](std::vector<uint32_t>& w) { w[indexed + 1] = (w[indexed + 1] & ~0x3fu) | 9u; },
         "not the encoding"},
        {"initiator: auto index on an indexed draw",
         [&](std::vector<uint32_t>& w) {
             w[indexed + 1] = (w[indexed + 1] & ~(3u << 6)) | (2u << 6);
         },
         "an indexed draw needs DMA"},
        {"initiator: 32-bit indices on a 16-bit draw",
         [&](std::vector<uint32_t>& w) {
             w[indexed + 1] = (w[indexed + 1] & ~(3u << 10)) | (2u << 10);
         },
         "not the encoding"},
        {"initiator: visibility ignored",
         [&](std::vector<uint32_t>& w) { w[indexed + 1] &= ~(1u << 8); },
         "not a plain visible draw"},
        {"initiator: geometry shader",
         [&](std::vector<uint32_t>& w) { w[indexed + 1] |= 1u << 16; }, "not a plain visible draw"},
        {"initiator: no primitive",
         [&](std::vector<uint32_t>& w) { w[indexed + 1] &= ~0x3fu; }, "not a plain visible draw"},
        {"indirect arguments unaligned",
         [&](std::vector<uint32_t>& w) { w[indirect + 2] = 0x400d; }, "not 4-byte aligned below 2^48"},
        {"indirect arguments at zero",
         [&](std::vector<uint32_t>& w) { w[indirect + 2] = 0; w[indirect + 3] = 0; },
         "not 4-byte aligned below 2^48"},
        {"indirect arguments at 2^48",
         [&](std::vector<uint32_t>& w) { w[indexed_indirect + 6] = 0x10000u; },
         "not 4-byte aligned below 2^48"},
        {"indirect index buffer unaligned",
         [&](std::vector<uint32_t>& w) { w[indexed_indirect + 2] = 0x3002; },
         "not aligned to its index size"},
        {"CP_WAIT_FOR_ME removed",
         [&](std::vector<uint32_t>& w) { w.erase(w.begin() + long(indirect - 1)); },
         "VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET is not where"},
        {"indirect draw without its wait",
         [&](std::vector<uint32_t>& w) {
             // In place of the wait: the offsets a direct draw would have.
             w[indirect - 1] = pkt4_header(kRegVfdIndexOffset, 2);
             w.insert(w.begin() + long(indirect), 2, 0);
         },
         "CP_WAIT_FOR_ME is missing"},
        {"indirect opcode changed with its parity",
         [&](std::vector<uint32_t>& w) { w[indirect] = pkt7_header(0x2a, 3); },
         "is not CP_DRAW_INDX_OFFSET"},
        {"indexed indirect draw shortened",
         // The last packet: three payload words claimed and three kept.
         [&](std::vector<uint32_t>& w) {
             w[indexed_indirect] = pkt7_header(kOpcodeDrawIndxIndirect, 3);
             w.resize(indexed_indirect + 4);
         },
         "is not CP_DRAW_INDX_OFFSET"},
        {"draw opcode changed with its parity",
         [&](std::vector<uint32_t>& w) { w[indexed] = pkt7_header(kOpcodeDrawIndirect, 7); },
         "is not CP_DRAW_INDX_OFFSET"},
        {"last word removed",
         [](std::vector<uint32_t>& w) { w.pop_back(); }, "truncated"},
        {"trailing word",
         [](std::vector<uint32_t>& w) { w.push_back(0); }, "parity is wrong at word"},
        {"stream emptied",
         [](std::vector<uint32_t>& w) { w.clear(); }, "the stream is empty"},
    };

    size_t count = refuse_mutants(words, state, mutants, std::size(mutants));

    // The const load of the base parameters, on the direct draw that has it.
    const VertexState base = base_state();
    const std::vector<uint32_t> base_words = checked_encode(base);
    const size_t load = packet_at(base_words, 7, kOpcodeLoadState6Geom);
    const Mutant load_mutants[] = {
        {"base parameter changed",
         [&](std::vector<uint32_t>& w) { w[load + 5] = 11; }, "not the encoding"},
        {"const load from memory",
         [&](std::vector<uint32_t>& w) { w[load + 2] = 4; }, "not one direct VS const vec4"},
        {"const load to the fragment stage",
         [&](std::vector<uint32_t>& w) {
             w[load + 1] = (w[load + 1] & ~(0xfu << 18)) | (0xcu << 18);
         },
         "not one direct VS const vec4"},
        {"driver parameters not {0, base, base, 0}",
         [&](std::vector<uint32_t>& w) { w[load + 7] = 1; }, "not {0, base, base, 0}"},
        {"const load removed",
         [&](std::vector<uint32_t>& w) {
             w.erase(w.begin() + long(load), w.begin() + long(load + 8));
         },
         "not the encoding"},
        {"const load before the offsets",
         [&](std::vector<uint32_t>& w) {
             std::vector<uint32_t> packet(w.begin() + long(load), w.begin() + long(load + 8));
             w.erase(w.begin() + long(load), w.begin() + long(load + 8));
             w.insert(w.begin() + long(load - 3), packet.begin(), packet.end());
         },
         "VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET is not where"},
    };
    count += refuse_mutants(base_words, base, load_mutants, std::size(load_mutants));
    if (count < 25)
        throw std::runtime_error("fewer than 25 mutants");
    std::cout << "mutants: " << count << " refused\n";
}

// Random states inside the rules, end to end: the builder's proof, the
// validator, the kit's plan, and the simulator against the reference decode.
void fuzz_test()
{
    struct Rng {
        uint32_t x = 0x51ed270bu;
        uint32_t next() { x = x * 1664525u + 1013904223u; return x; }
        uint32_t below(uint32_t n) { return next() % n; }
    } rng;
    const auto formats = supported_vertex_formats();
    struct Binding {
        const Shape* shape;
        uint32_t size;
        uint32_t offset;
        StepFunction step;
        uint32_t rate;
        uint32_t mask;
    };
    struct Expected {
        uint32_t count = 0, instances = 1, first = 0, vertex_base = 0, instance_base = 0;
        bool indexed = false, indirect = false;
        std::vector<uint32_t> indices;
    };
    uint64_t vertices = 0;
    static const uint32_t least[5] = {1, 2, 2, 3, 3}, step[5] = {1, 2, 1, 3, 1};
    for (uint32_t iteration = 0; iteration < 240; ++iteration) {
        VertexState state;
        Memory memory;
        std::vector<Binding> bindings;
        const uint32_t attributes = 1 + rng.below(6);
        for (uint32_t a = 0; a < attributes; ++a) {
            const Shape& shape = shape_of(formats[rng.below(uint32_t(formats.size()))]);
            const uint32_t size = shape_size(shape);
            const uint32_t stride = size + 4 * rng.below(2);
            Binding binding{&shape, size, 0, StepFunction::PerVertex, 1,
                            (1u << (1 + rng.below(shape.components))) - 1};
            if (rng.below(3) == 1) {
                binding.step = StepFunction::PerInstance;
                binding.rate = 1 + rng.below(4);
            }
            if (rng.below(3) == 2)
                binding.step = StepFunction::Constant;
            else
                binding.offset = rng.below(stride - size + 1);
            bindings.push_back(binding);
            state.buffers[a] = VertexBuffer{true, 0x100000ull * (a + 1), 0,
                                            binding.step == StepFunction::Constant ? 0 : stride,
                                            binding.step, binding.rate};
            state.attributes[a] = attribute(VertexFormat(shape.raw), binding.offset, a, 8 * a);
            state.attributes[a].used_mask = uint8_t(binding.mask);
        }
        state.system_values.vertex_id = true;
        state.system_values.vertex_id_regid = 8 * attributes;
        state.system_values.instance_id = true;
        state.system_values.instance_id_regid = 8 * attributes + 1;

        // The draws first: the bindings are sized to what they can fetch.
        const IndexType index_type = rng.below(2) ? IndexType::UInt16 : IndexType::UInt32;
        const uint32_t draw_count = 1 + rng.below(3);
        std::vector<Expected> wants;
        uint64_t fetch_max = 0, instance_max = 0;
        bool indirect = false;
        std::vector<uint8_t> indices(256, 0), args(16 * draw_count, 0);
        const auto put32 = [](std::vector<uint8_t>& out, size_t at, uint32_t value) {
            for (uint32_t byte = 0; byte < 4; ++byte)
                out[at + byte] = uint8_t(value >> (8 * byte));
        };
        for (uint32_t d = 0; d < draw_count; ++d) {
            Draw draw;
            Expected want;
            const uint32_t primitive = rng.below(5);
            draw.primitive = PrimitiveType(primitive);
            want.count = least[primitive] + step[primitive] * rng.below(3);
            want.instances = 1 + rng.below(4);
            want.indexed = rng.below(3) != 0;
            want.indirect = rng.below(4) == 0;
            draw.indirect = want.indirect;
            draw.instance_count = want.instances;
            want.first = 16 * d + rng.below(2);   // draws never share an index slot
            if (want.indirect) {
                indirect = true;
                draw.args_offset = 16 * d;
                want.vertex_base = want.indexed ? rng.below(4) : want.first;
                put32(args, 16 * d, want.count);
                put32(args, 16 * d + 4, want.instances);
                put32(args, 16 * d + 8, want.indexed ? want.first : want.vertex_base);
                put32(args, 16 * d + 12, want.vertex_base);
            } else {
                draw.vertex_count = want.count;
                draw.base_vertex = rng.below(4);
                draw.base_instance = rng.below(3);
                want.vertex_base = draw.base_vertex;
                want.instance_base = draw.base_instance;
            }
            if (want.indexed) {
                draw.index_type = index_type;
                if (!want.indirect)
                    draw.first_index = want.first;
                for (uint32_t i = 0; i < want.count; ++i) {
                    const uint32_t value = rng.below(5);
                    want.indices.push_back(value);
                    const size_t at = size_t(want.first + i) * index_size(index_type);
                    if (index_type == IndexType::UInt32) {
                        put32(indices, at, value);
                    } else {
                        indices[at] = uint8_t(value);
                        indices[at + 1] = 0;
                    }
                }
            }
            // The builder is told four as the largest index: size to that bound.
            fetch_max = std::max<uint64_t>(fetch_max,
                                           want.vertex_base + (want.indexed ? 4u : want.count - 1));
            instance_max = std::max<uint64_t>(instance_max,
                                              uint64_t(want.instance_base) + want.instances - 1);
            state.draws.push_back(draw);
            wants.push_back(want);
        }
        if (!indirect) {
            state.system_values.base_vertex = rng.below(2);
            state.system_values.base_instance = rng.below(2);
            state.system_values.base_params_offset = rng.below(64);
        }
        state.index_buffer = {0x800000, 256};
        state.indirect_args = {0x900000, 16 * draw_count};
        for (uint32_t a = 0; a < attributes; ++a) {
            const Binding& binding = bindings[a];
            uint64_t bytes = uint64_t(binding.offset) + binding.size;
            if (binding.step == StepFunction::PerVertex)
                bytes += fetch_max * state.buffers[a].stride;
            else if (binding.step == StepFunction::PerInstance)
                bytes += (instance_max / binding.rate) * state.buffers[a].stride;
            state.buffers[a].byte_size = bytes;
            memory.add(state.buffers[a].iova, pattern(size_t(bytes), iteration + a));
        }
        memory.add(0x800000, indices);
        memory.add(0x900000, args);

        const std::vector<uint32_t> words = checked_encode(state);
        const VfdStream stream = decoded(words);
        same(stream.draws.size(), wants.size(), "fuzz: draws decoded");
        std::vector<FetchRecord> records;
        std::string error;
        for (uint32_t d = 0; d < draw_count; ++d) {
            const Expected& want = wants[d];
            if (!simulate_draw(stream, d, memory.memory, 4096, &records, &error))
                throw std::runtime_error("fuzz draw " + std::to_string(d) + ": " + error);
            vertices += records.size();
            same(records.size(), size_t(want.count) * want.instances, "fuzz: record count");
            for (size_t i = 0; i < records.size(); ++i) {
                const uint32_t instance = uint32_t(i / want.count), item = uint32_t(i % want.count);
                const uint32_t index = want.indexed ? want.indices[item] : item;
                const FetchRecord& record = records[i];
                same(record.index, index, "fuzz: index");
                same(record.vertex_id, want.vertex_base + index, "fuzz: vertex_id");
                same(record.instance_id, want.instance_base + instance, "fuzz: instance_id");
                same(record.regs[8 * attributes], record.vertex_id, "fuzz: REGID4VTX");
                same(record.regs[8 * attributes + 1], record.instance_id, "fuzz: REGID4INST");
                for (uint32_t a = 0; a < attributes; ++a) {
                    const Binding& binding = bindings[a];
                    const Shape& shape = *binding.shape;
                    uint64_t offset = binding.offset;
                    if (binding.step == StepFunction::PerVertex)
                        offset += uint64_t(record.vertex_id) * state.buffers[a].stride;
                    else if (binding.step == StepFunction::PerInstance)
                        offset += (uint64_t(record.instance_id) / binding.rate) * state.buffers[a].stride;
                    same(record.fetched_offset[a], uint32_t(offset), "fuzz: fetch offset");
                    uint32_t decode[4] = {};
                    oracle_decode(shape, memory.owned[a].data() + offset, decode);
                    for (uint32_t c = 0; c < 4; ++c)
                        same(record.regs[8 * a + c],
                             binding.mask & (1u << c) ? decode[c] : kUnwrittenRegister,
                             "fuzz: decoded register");
                }
            }
        }
    }
    std::cout << "fuzz: 240 states, " << vertices << " vertices\n";
}

// ---- the table the Mesa XML cross-check reads ------------------------------------------------

void print_table()
{
    const auto value = [](const char* enumeration, const char* name, uint32_t got) {
        std::cout << "value " << enumeration << ' ' << name << ' ' << got << '\n';
    };
    const auto reg = [](const std::string& name, uint32_t offset) {
        std::cout << "reg " << name << ' ' << offset << '\n';
    };
    const auto bit = [](const char* owner, const char* field, uint32_t position) {
        std::cout << "bit " << owner << ' ' << field << ' ' << position << '\n';
    };
    const char* opcodes = "adreno_pm4_type3_packets";
    value(opcodes, "CP_WAIT_FOR_IDLE", kOpcodeWaitForIdle);
    value(opcodes, "CP_WAIT_FOR_ME", kOpcodeWaitForMe);
    value(opcodes, "CP_LOAD_STATE6_GEOM", kOpcodeLoadState6Geom);
    value(opcodes, "CP_DRAW_INDX_OFFSET", kOpcodeDrawIndxOffset);
    value(opcodes, "CP_SET_SUBDRAW_SIZE", kOpcodeSetSubdrawSize);
    value("pc_di_primtype", "DI_PT_PATCHES1", 0x20);
    value("a6xx_patch_type", "TESS_QUADS", 0);
    value("a6xx_patch_type", "TESS_TRIANGLES", 1);
    value(opcodes, "CP_DRAW_INDIRECT", kOpcodeDrawIndirect);
    value(opcodes, "CP_DRAW_INDX_INDIRECT", kOpcodeDrawIndxIndirect);
    value(opcodes, "CP_DRAW_INDIRECT_MULTI", kOpcodeDrawIndirectMulti);
    value("pc_di_primtype", "DI_PT_POINTLIST", 9);
    value("pc_di_primtype", "DI_PT_LINELIST", 2);
    value("pc_di_primtype", "DI_PT_LINESTRIP", 3);
    value("pc_di_primtype", "DI_PT_TRILIST", 4);
    value("pc_di_primtype", "DI_PT_TRISTRIP", 6);
    value("pc_di_src_sel", "DI_SRC_SEL_DMA", 0);
    value("pc_di_src_sel", "DI_SRC_SEL_AUTO_INDEX", 2);
    value("pc_di_vis_cull_mode", "USE_VISIBILITY", 1);
    value("a4xx_index_size", "INDEX4_SIZE_16_BIT", 1);
    value("a4xx_index_size", "INDEX4_SIZE_32_BIT", 2);
    value("a6xx_state_type", "ST6_CONSTANTS", 1);
    value("a6xx_state_src", "SS6_DIRECT", 0);
    value("a6xx_state_block", "SB6_VS_SHADER", 8);
    value("a3xx_color_swap", "WZYX", 0);
    value("a3xx_color_swap", "WXYZ", 1);
    for (uint32_t i = 0; i < 7; ++i)
        reg(std::string("VFD_CNTL_") + char('0' + i), kRegVfdCntl + i);
    reg("VFD_MODE_CNTL", kRegVfdModeCntl);
    reg("VFD_INDEX_OFFSET", kRegVfdIndexOffset);
    reg("VFD_INSTANCE_START_OFFSET", kRegVfdIndexOffset + 1);
    reg("VFD_VERTEX_BUFFER", kRegVfdVertexBuffer);
    reg("VFD_FETCH_INSTR", kRegVfdDecode);
    reg("VFD_DEST_CNTL", kRegVfdDestCntl);
    reg("PC_CNTL", kRegPcCntl);
    reg("PC_VS_INPUT_CNTL", kRegPcVsInputCntl);
    reg("PC_RESTART_INDEX", kRegPcRestartIndex);
    reg("VPC_PC_CNTL", kRegVpcPcCntl);
    std::cout << "member VFD_VERTEX_BUFFER BASE 0\n";
    std::cout << "member VFD_VERTEX_BUFFER SIZE 2\n";
    std::cout << "member VFD_VERTEX_BUFFER STRIDE 3\n";
    std::cout << "high VFD_VERTEX_BUFFER STRIDE 11\n";
    std::cout << "high INSTR OFFSET 16\n";
    std::cout << "high VFD_CNTL_0 FETCH_CNT 5\n";
    std::cout << "high VFD_CNTL_0 DECODE_CNT 13\n";
    bit("VFD_CNTL_0", "FETCH_CNT", 0);
    bit("VFD_CNTL_0", "DECODE_CNT", 8);
    bit("VFD_CNTL_1", "REGID4VTX", 0);
    bit("VFD_CNTL_1", "REGID4INST", 8);
    bit("VFD_MODE_CNTL", "VERTEX", 0);
    bit("VFD_MODE_CNTL", "INSTANCE", 1);
    std::cout << "regoffset VFD_FETCH_INSTR INSTR 0\n";   // the register, then its fields
    bit("INSTR", "IDX", 0);
    bit("INSTR", "OFFSET", 5);
    bit("INSTR", "INSTANCED", 17);
    bit("INSTR", "FORMAT", 20);
    bit("INSTR", "SWAP", 28);
    bit("INSTR", "UNK30", 30);
    bit("INSTR", "FLOAT", 31);
    bit("VFD_DEST_CNTL", "WRITEMASK", 0);
    bit("VFD_DEST_CNTL", "REGID", 4);
    bit("a6xx_pc_cntl", "PRIMITIVE_RESTART", 0);   // the type of PC_CNTL
    bit("a6xx_pc_cntl", "PROVOKING_VTX_LAST", 1);
    bit("PC_VS_INPUT_CNTL", "INSTR_CNT", 0);
    bit("PC_VS_INPUT_CNTL", "SIDEBAND_CNT", 6);
    bit("vgt_draw_initiator_a4xx", "PRIM_TYPE", 0);
    bit("vgt_draw_initiator_a4xx", "SOURCE_SELECT", 6);
    bit("vgt_draw_initiator_a4xx", "VIS_CULL", 8);
    bit("vgt_draw_initiator_a4xx", "INDEX_SIZE", 10);
    bit("vgt_draw_initiator_a4xx", "PATCH_TYPE", 12);
    bit("vgt_draw_initiator_a4xx", "TESS_ENABLE", 17);
    bit("VFD_CNTL_2", "REGID_HSRELPATCHID", 0);
    bit("VFD_CNTL_2", "REGID_INVOCATIONID", 8);
    bit("VFD_CNTL_3", "REGID_DSRELPATCHID", 8);
    bit("VFD_CNTL_3", "REGID_TESSX", 16);
    bit("VFD_CNTL_3", "REGID_TESSY", 24);
    // The word of each packet field, one after the header.
    for (const auto& row : {std::pair<const char*, const char*>("NUM_INSTANCES", "1"),
                            {"NUM_INDICES", "2"}, {"FIRST_INDX", "3"}})
        std::cout << "fieldoffset CP_DRAW_INDX_OFFSET " << row.first << ' ' << row.second << '\n';
    std::cout << "regoffset CP_DRAW_INDX_OFFSET INDX_BASE 4\n";
    std::cout << "fieldoffset CP_DRAW_INDX_OFFSET MAX_INDICES 6\n";
    std::cout << "regoffset CP_DRAW_INDIRECT INDIRECT 1\n";
    std::cout << "regoffset CP_DRAW_INDX_INDIRECT INDX_BASE 1\n";
    std::cout << "fieldoffset CP_DRAW_INDX_INDIRECT MAX_INDICES 3\n";
    std::cout << "regoffset CP_DRAW_INDX_INDIRECT INDIRECT 4\n";
    bit("CP_LOAD_STATE6", "DST_OFF", 0);
    bit("CP_LOAD_STATE6", "STATE_TYPE", 14);
    bit("CP_LOAD_STATE6", "STATE_SRC", 16);
    bit("CP_LOAD_STATE6", "STATE_BLOCK", 18);
    bit("CP_LOAD_STATE6", "NUM_UNIT", 22);
    // Every format code against its name in a6xx_format.
    constexpr struct { uint32_t raw; const char* name; } names[] = {
        {1, "FMT6_8_8_UINT"}, {2, "FMT6_8_8_8_UINT"}, {3, "FMT6_8_8_8_8_UINT"},
        {4, "FMT6_8_8_SINT"}, {5, "FMT6_8_8_8_SINT"}, {6, "FMT6_8_8_8_8_SINT"},
        {7, "FMT6_8_8_UNORM"}, {8, "FMT6_8_8_8_UNORM"}, {9, "FMT6_8_8_8_8_UNORM"},
        {10, "FMT6_8_8_SNORM"}, {11, "FMT6_8_8_8_SNORM"}, {12, "FMT6_8_8_8_8_SNORM"},
        {13, "FMT6_16_16_UINT"}, {14, "FMT6_16_16_16_UINT"}, {15, "FMT6_16_16_16_16_UINT"},
        {16, "FMT6_16_16_SINT"}, {17, "FMT6_16_16_16_SINT"}, {18, "FMT6_16_16_16_16_SINT"},
        {19, "FMT6_16_16_UNORM"}, {20, "FMT6_16_16_16_UNORM"}, {21, "FMT6_16_16_16_16_UNORM"},
        {22, "FMT6_16_16_SNORM"}, {23, "FMT6_16_16_16_SNORM"}, {24, "FMT6_16_16_16_16_SNORM"},
        {25, "FMT6_16_16_FLOAT"}, {26, "FMT6_16_16_16_FLOAT"}, {27, "FMT6_16_16_16_16_FLOAT"},
        {28, "FMT6_32_FLOAT"}, {29, "FMT6_32_32_FLOAT"}, {30, "FMT6_32_32_32_FLOAT"},
        {31, "FMT6_32_32_32_32_FLOAT"},
        {32, "FMT6_32_SINT"}, {33, "FMT6_32_32_SINT"}, {34, "FMT6_32_32_32_SINT"},
        {35, "FMT6_32_32_32_32_SINT"},
        {36, "FMT6_32_UINT"}, {37, "FMT6_32_32_UINT"}, {38, "FMT6_32_32_32_UINT"},
        {39, "FMT6_32_32_32_32_UINT"},
        {40, "FMT6_10_10_10_2_SNORM"}, {41, "FMT6_10_10_10_2_UNORM"}, {42, "FMT6_8_8_8_8_UNORM"},
        {45, "FMT6_8_UINT"}, {46, "FMT6_8_SINT"}, {47, "FMT6_8_UNORM"}, {48, "FMT6_8_SNORM"},
        {49, "FMT6_16_UINT"}, {50, "FMT6_16_SINT"}, {51, "FMT6_16_UNORM"}, {52, "FMT6_16_SNORM"},
        {53, "FMT6_16_FLOAT"}, {54, "FMT6_11_11_10_FLOAT"}, {55, "FMT6_9_9_9_E5_FLOAT"},
    };
    for (const auto& entry : names)
        std::cout << "fmt " << entry.raw << ' ' << entry.name << ' '
                  << format_info(VertexFormat(entry.raw)).hw_format << '\n';
}

// A VS that reads more components than its vertex format has (a float4 from RG32F or R8Unorm, a uint4 from
// UInt2) keeps its write mask; the fetch gives 0 for missing y/z and 1 (1.0f for float formats) for w, as Turnip's
// VFD_DEST_CNTL writemask = VS compmask does on the hardware (WindowServer, S36p39 gate: 1651 refusals).
void missing_components_test()
{
    Memory memory;
    VertexState state;
    state.buffers[0] = vertex_buffer(0x100000, 3 * 16, 16);
    state.attributes[0] = attribute(VertexFormat::Float2, 0, 0, 0);
    state.attributes[0].used_mask = 0xf;
    state.attributes[1] = attribute(VertexFormat::UCharNormalized, 8, 0, 4 * 2);
    state.attributes[1].used_mask = 0xf;
    state.attributes[2] = attribute(VertexFormat::UInt2, 0, 1, 4 * 4);
    state.attributes[2].used_mask = 0xf;
    state.buffers[1] = vertex_buffer(0x200000, 3 * 8, 8);
    state.draws.push_back(triangle(3, 1));
    std::vector<uint8_t> floats(48, 0), ints(24, 0);
    for (uint32_t v = 0; v < 3; ++v) {
        const float xy[2] = {1.5f + v, -2.0f - v};
        std::memcpy(floats.data() + 16 * v, xy, 8);
        floats[16 * v + 8] = uint8_t(51 * (v + 1));
        const uint32_t uv[2] = {7 + v, 70 + v};
        std::memcpy(ints.data() + 8 * v, uv, 8);
    }
    memory.add(0x100000, floats);
    memory.add(0x200000, ints);
    const VfdStream stream = decoded(checked_encode(state));
    for (uint32_t slot = 0; slot < 3; ++slot)
        same(stream.final.decode[slot].dest & 0xfu, 0xfu, "the write mask is the shader's");
    const auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
    for (uint32_t v = 0; v < 3; ++v) {
        const FetchRecord r = fetch(stream.final, memory.memory, v);
        same(r.regs[0], bits(1.5f + v), "RG32F x");
        same(r.regs[1], bits(-2.0f - v), "RG32F y");
        same(r.regs[2], 0u, "RG32F missing z reads 0");
        same(r.regs[3], bits(1.0f), "RG32F missing w reads 1.0");
        same(r.regs[8], bits(float(51 * (v + 1)) / 255.0f), "R8Unorm x");
        same(r.regs[9], 0u, "R8Unorm missing y reads 0");
        same(r.regs[10], 0u, "R8Unorm missing z reads 0");
        same(r.regs[11], bits(1.0f), "R8Unorm missing w reads 1.0");
        same(r.regs[16], 7 + v, "UInt2 x");
        same(r.regs[17], 70 + v, "UInt2 y");
        same(r.regs[18], 0u, "UInt2 missing z reads 0");
        same(r.regs[19], 1u, "UInt2 missing w reads integer 1");
    }
}

const struct {
    const char* name;
    void (*run)();
} tests[] = {
    {"header-parity", header_parity_test},
    {"format-table", format_table_test},
    {"all-formats", all_formats_test},
    {"sweep", sweep_test},
    {"bgra", bgra_test},
    {"divisor", divisor_test},
    {"missing-components", missing_components_test},
    {"sysvals", sysvals_test},
    {"stream-shape", stream_shape_test},
    {"indexed", indexed_test},
    {"indirect", indirect_test},
    {"simulator-fault", simulator_fault_test},
    {"overlap", overlap_test},
    {"refusal", refusal_test},
    {"incomplete-primitives", incomplete_primitives_test},
    {"patch-draw", patch_draw_test},
    {"mutation", mutation_test},
    {"fuzz", fuzz_test},
};

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--table") {
        print_table();
        return 0;
    }
    const std::string filter = argc == 2 ? argv[1] : "";
    size_t failed = 0, ran = 0;
    for (const auto& test : tests) {
        if (!filter.empty() && std::string(test.name).find(filter) == std::string::npos)
            continue;
        ++ran;
        try {
            test.run();
            std::cout << "PASS " << test.name << '\n';
        } catch (const std::exception& e) {
            ++failed;
            std::cout << "FAIL " << test.name << ": " << e.what() << '\n';
        }
    }
    std::cout << (failed ? "RESULT FAILED " : "RESULT PASSED ") << ran - failed << " passed, "
              << failed << " failed, " << checks << " checks\n";
    return failed ? 1 : 0;
}
