/* SPDX-License-Identifier: MIT */
// Regression checks that compile shader fixtures through the production
// Direct compiler and inspect the decoded A830 program.
#include "PianoGpuInputs.h"
#include "compiler.h"
#include "piano_a830_direct.hpp"
#include "spirv_file.hpp"

#include "freedreno/isa/ir3-isa.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#define REQUIRE(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

namespace {

struct Instruction {
    std::string text;      // decoded line without label definitions
    bool sy = false, ss = false, sat = false;
    std::string opcode;    // mnemonic with its suffixes, e.g. "isam.v.base1"
    std::vector<std::string> dsts, srcs;
};

std::vector<std::string> registers(std::string_view operands)
{
    // Full and half GPRs. The fixtures depend only on scalar destinations and
    // sources, so (rptN) and vector operands need no expansion.
    static const std::regex reg(R"((h?r\d+\.[xyzw]))");
    std::vector<std::string> out;
    std::string text(operands);
    for (std::sregex_iterator it(text.begin(), text.end(), reg), end; it != end; ++it)
        out.push_back((*it)[1]);
    return out;
}

std::vector<Instruction> disassemble(const piano_direct_shader& shader, bool print,
                                     std::unordered_map<std::string, size_t>* labels = nullptr)
{
    char* text = nullptr;
    size_t bytes = 0;
    FILE* stream = open_memstream(&text, &bytes);
    REQUIRE(stream);
    isa_decode_options options{};
    options.gpu_id = 800;
    options.show_errors = true;
    // Label branch targets so a check can locate loop bodies. The label lines
    // the pre-pass adds are skipped by the instruction parser.
    options.branch_labels = true;
    const auto code_bytes = shader.constant_data_offset ? shader.constant_data_offset : shader.binary_bytes;
    ir3_isa_disasm(shader.binary, code_bytes, stream, &options);
    REQUIRE(fclose(stream) == 0);
    std::unique_ptr<char, decltype(&std::free)> owned(text, std::free);
    if (print)
        std::cout << std::string_view(text, bytes);

    static const std::regex flags(R"(^((?:\([a-z0-9]+\)\s*)*)([a-z][a-z0-9_.]*)\s*(.*)$)");
    static const std::regex label_def(R"(^(l\d+):$)");
    std::vector<Instruction> program;
    std::string_view rest(text, bytes);
    while (!rest.empty()) {
        const auto newline = rest.find('\n');
        std::string line(rest.substr(0, newline));
        rest.remove_prefix(newline == rest.npos ? rest.size() : newline + 1);
        line.erase(0, line.find_first_not_of(" \t"));
        if (line.empty())
            continue;
        std::smatch m;
        if (line.back() == ':') {
            // Record label definitions so a later check can locate loop bodies.
            // Comment trailers also end in ':' (for example "; CL: outputs:"),
            // so only the label form is recorded.
            if (labels && std::regex_match(line, m, label_def))
                (*labels)[m[1]] = program.size();
            continue;
        }
        if (!std::regex_match(line, m, flags))
            continue;
        Instruction instr;
        instr.text = line;
        instr.sy = m[1].str().find("(sy)") != std::string::npos;
        instr.ss = m[1].str().find("(ss)") != std::string::npos;
        instr.sat = m[1].str().find("(sat)") != std::string::npos;
        instr.opcode = m[2];
        const std::string operands = m[3];
        // The first operand is the destination for everything these checks
        // classify as a producer or consumer. Stores have no GPR destination.
        const auto comma = operands.find(',');
        const bool store = instr.opcode.rfind("st", 0) == 0;
        if (comma != std::string::npos && !store) {
            instr.dsts = registers(std::string_view(operands).substr(0, comma));
            instr.srcs = registers(std::string_view(operands).substr(comma + 1));
        } else {
            instr.srcs = registers(operands);
        }
        program.push_back(std::move(instr));
    }
    return program;
}

struct Shader {
    piano_direct_shader code{};
    ~Shader() { std::free(code.binary); }
};

void compile(const char* path, Shader& shader)
{
    const auto words = piano::a830::read_spirv(path);
    const char* error = nullptr;
    if (piano_direct_compile(PIANO_GPU_CHIP_ID, 0, words.data(), words.size(), "main", &shader.code, &error))
        throw std::runtime_error(error ? error : "compile failed");
}

bool starts(const Instruction& instr, std::string_view prefix)
{
    return std::string_view(instr.opcode).substr(0, prefix.size()) == prefix;
}

bool is_nop(const Instruction& instr)
{
    return instr.opcode == "nop";
}

// a4a7807c0c5a: ir3_legalize forces (ss)(sy) onto the instruction after any
// cat7 barrier. When that instruction is a fallthrough jump, opt_jumps deletes
// it, so the wait must move to the surviving branch or a nop. Delay nops are
// inserted later and may carry either flag, so both waits must be present by
// the first non-nop instruction.
void barrier_sync(const char* path, bool print)
{
    Shader shader;
    compile(path, shader);
    const auto program = disassemble(shader.code, print);
    unsigned barriers = 0;
    for (size_t i = 0; i + 1 < program.size(); ++i) {
        if (!starts(program[i], "bar.") && !starts(program[i], "fence."))
            continue;
        ++barriers;
        bool sy = false, ss = false;
        size_t j = i + 1;
        for (; j < program.size(); ++j) {
            sy |= program[j].sy;
            ss |= program[j].ss;
            if (!is_nop(program[j]))
                break;
        }
        if (!sy || !ss)
            throw std::runtime_error("lost (ss)(sy) after " + program[i].text + " before " +
                                     (j < program.size() ? program[j].text : std::string("the end")));
    }
    REQUIRE(barriers);
    std::cout << "barrier-sync: " << barriers << " barriers keep (ss)(sy)\n";
}

const Instruction* writer(const std::vector<Instruction>& program, size_t before, const std::string& reg)
{
    for (size_t i = before; i-- > 0;)
        for (const auto& dst : program[i].dsts)
            if (dst == reg)
                return &program[i];
    return nullptr;
}

// 71b1ea636178: a 16-bit value with a u16->u8 and a u16->u32 use must keep
// its high byte on the wide path. Folding retyped the wide use to cov.u8u32.
void mixed_width(const char* path, bool print)
{
    Shader shader;
    compile(path, shader);
    const auto program = disassemble(shader.code, print);
    unsigned wide = 0;
    for (size_t i = 0; i < program.size(); ++i) {
        const auto& instr = program[i];
        if (std::regex_match(instr.opcode, std::regex(R"(cov\.[us]8[us]32)")))
            throw std::runtime_error("8-bit widening in a fixture without 8-bit sources: " + instr.text);
        if (instr.opcode == "cov.u16u32" && !instr.srcs.empty()) {
            const auto* source = writer(program, i, instr.srcs[0]);
            wide += source && starts(*source, "xor.");
        }
    }
    REQUIRE(wide == 1);
    std::cout << "mixed-width: the 16-bit xor reaches its 32-bit use through cov.u16u32\n";
}

// 175382d00f43: one 16-bit sum with an unsigned and a signed widening use.
// Every use must be checked against the original opcode. A fold produced a
// single 32-bit add whose signedness is wrong for one of the two uses.
void signed_fold(const char* path, bool print)
{
    Shader shader;
    compile(path, shader);
    const auto program = disassemble(shader.code, print);
    const Instruction* sum = nullptr;
    for (const auto& instr : program) {
        if (!starts(instr, "add.") || instr.srcs.size() != 2 ||
            instr.srcs[0][0] != 'h' || instr.srcs[1][0] != 'h')
            continue;
        if (instr.dsts.empty() || instr.dsts[0][0] != 'h')
            throw std::runtime_error("16-bit sum folded into a 32-bit result: " + instr.text);
        sum = &instr;
    }
    REQUIRE(sum);
    bool zero = false, sign = false;
    for (size_t i = 0; i < program.size(); ++i) {
        const auto& instr = program[i];
        if (instr.srcs.empty() || writer(program, i, instr.srcs[0]) != sum)
            continue;
        zero |= instr.opcode == "cov.u16u32";
        sign |= instr.opcode == "cov.s16s32";
    }
    REQUIRE(zero && sign);
    std::cout << "signed-fold: " << sum->text << " keeps cov.u16u32 and cov.s16s32\n";
}

// d1ceff6dccc9: an 8-bit value lives in a half register with undefined high
// bits. Every compare or select that reads it must read a widened copy.
void narrow_select(const char* path, bool print)
{
    Shader shader;
    compile(path, shader);
    const auto program = disassemble(shader.code, print);
    unsigned checked = 0;
    for (size_t i = 0; i < program.size(); ++i) {
        const auto& instr = program[i];
        if (!starts(instr, "cmps.") && !starts(instr, "sel.") && !starts(instr, "cmpv."))
            continue;
        for (const auto& src : instr.srcs) {
            const auto* source = writer(program, i, src);
            if (!source)
                continue;
            if (std::regex_match(source->opcode, std::regex(R"(cov\.[us](16|32)[us]8)")))
                throw std::runtime_error("compare of a raw 8-bit register: " + instr.text);
            checked += std::regex_match(source->opcode, std::regex(R"(cov\.[us]8[us]16)"));
        }
    }
    REQUIRE(checked);
    std::cout << "narrow-select: " << checked << " compares read a widened 8-bit value\n";
}

// Check destinations as well as opcodes. Half registers are also used
// for predicates and integers. The wide add and the product which can
// round up across the quantize threshold must both remain binary32.
void native_half(const char* path, bool print)
{
    Shader shader;
    compile(path, shader);
    const auto program = disassemble(shader.code, print);
    auto has = [&](std::string_view opcode, char width) {
        return std::any_of(program.begin(), program.end(), [&](const Instruction& i) {
            return i.opcode == opcode && !i.dsts.empty() && i.dsts.front().front() == width;
        });
    };
    REQUIRE(has("add.f", 'h') && has("mul.f", 'h'));
    REQUIRE(has("add.f", 'r') && has("mul.f", 'r'));
    REQUIRE(has("sel.b16", 'h') && has("sel.b32", 'r'));

    // Cross-check the rounding identities for every half bit pattern
    // against both signs of zero, ties, subnormals, extrema, Inf and NaN.
    auto half = [](uint16_t bits) { return std::bit_cast<_Float16>(bits); };
    auto flush = [](float f) { return std::fabs(f) < 0x1p-14f ? std::copysign(0.0f, f) : f; };
    auto equal = [](_Float16 x, _Float16 y) {
        return std::bit_cast<uint16_t>(x) == std::bit_cast<uint16_t>(y) ||
               (std::isnan(float(x)) && std::isnan(float(y)));
    };
    for (unsigned i = 0; i < 65536; ++i) {
        _Float16 x = half(i);
        for (unsigned j : {0, 0x8000, 1, 0x83ff, 0x400, 0x1000, 0x3c00, 0x3c01,
                           0xbc00, 0x7bff, 0xfbff, 0x7c00, 0xfc00, 0x7e01}) {
            _Float16 y = half(j);
            float sum = float(x) + float(y);
            REQUIRE(equal(x + y, sum));
            REQUIRE(equal(x - y, float(x) - float(y)));
            REQUIRE(equal(x * y, float(x) * float(y)));
            REQUIRE(equal(flush(_Float16(x + y)), flush(sum)));
        }
        REQUIRE(equal(flush(_Float16(x * half(0x4200))), flush(float(x) * 3.0f)));
    }
    float below = float(half(0x03ff)) * float(half(0x3c01));
    REQUIRE(flush(below) == 0 && flush(_Float16(below)) == 0x1p-14f);
    std::cout << "native-half: checked 65536 inputs and decoded both ALU widths\n";
}

void gather_offset(const char* path, bool print)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    REQUIRE(input && input.tellg() > 0);
    std::vector<uint8_t> air(static_cast<size_t>(input.tellg()));
    input.seekg(0);
    REQUIRE(input.read(reinterpret_cast<char*>(air.data()), air.size()));

    struct Result {
        Shader shader;
        const char* error = nullptr;
    } result;
    const auto consume = +[](void* context, const uint32_t* words, size_t count,
                             const char* entry, const piano_direct_air_abi* abi) {
        auto& r = *static_cast<Result*>(context);
        return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi,
                                             &r.shader.code, &r.error);
    };
    const uint32_t local[] = {32, 1, 1};
    char error[2048]{};
    if (piano_direct_translate_air(air.data(), air.size(), "gather_offset", local, false,
                                   nullptr, 0, consume, &result, error, sizeof(error)))
        throw std::runtime_error(result.error ? result.error : error);

    const auto program = disassemble(result.shader.code, print);
    const auto gather = std::find_if(program.begin(), program.end(), [](const Instruction& instr) {
        return starts(instr, "gather4r.o");
    });
    REQUIRE(gather != program.end() && gather->srcs.size() >= 2);

    // The second source is the first component of the consecutive offset registers.
    const std::string& x = gather->srcs[1];
    std::string y = x;
    if (y.back() == 'w') {
        const size_t number = y.front() == 'h' ? 2 : 1;
        y = y.substr(0, number) + std::to_string(std::stoi(y.substr(number)) + 1) + ".x";
    } else {
        constexpr std::string_view components = "xyzw";
        y.back() = components[components.find(y.back()) + 1];
    }
    const size_t index = gather - program.begin();
    const auto* x_writer = writer(program, index, x);
    const auto* y_writer = writer(program, index, y);
    REQUIRE(x_writer && (x_writer->text.ends_with(", (0xfffffff8)") ||
                         x_writer->text.ends_with(", 0xfffffff8")));
    REQUIRE(y_writer && (y_writer->text.ends_with(", (0x7)") || y_writer->text.ends_with(", 7")));
    std::cout << "gather-offset: " << gather->opcode << " reads offsets (-8, 7)\n";
}

// MPS's cnnConvWinograd_8x8_3x3_32x32_256 (Vision classification) samples with offsets computed
// at run time; the compute profile refused it ("unsupported: TexelOffset; needs AnyOf([[
// Feature(Maintenance8), Feature(ShaderImageGatherExtended)]])") once its offset arms passed 512,
// and MPS aborts the client on that refusal. With both features the offset is the instruction's
// own register operand: ir3 emits the same `.o` sample and gather as for a constant offset, one
// per access (no switch of 256 arms per access), and the registers hold the computed values.
void dynamic_offset(const char* path, bool print)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    REQUIRE(input && input.tellg() > 0);
    std::vector<uint8_t> air(static_cast<size_t>(input.tellg()));
    input.seekg(0);
    REQUIRE(input.read(reinterpret_cast<char*>(air.data()), air.size()));

    struct Result {
        Shader shader;
        const char* error = nullptr;
    } result;
    const auto consume = +[](void* context, const uint32_t* words, size_t count,
                             const char* entry, const piano_direct_air_abi* abi) {
        auto& r = *static_cast<Result*>(context);
        return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi,
                                             &r.shader.code, &r.error);
    };
    const uint32_t local[] = {32, 1, 1};
    char error[2048]{};
    if (piano_direct_translate_air(air.data(), air.size(), "dynamic_offset", local, false,
                                   nullptr, 0, consume, &result, error, sizeof(error)))
        throw std::runtime_error(result.error ? result.error : error);

    const auto program = disassemble(result.shader.code, print);
    auto immediate = [](const Instruction* w, std::string_view value) {
        return w && (w->text.ends_with(", (" + std::string(value) + ")") ||
                     w->text.ends_with(", " + std::string(value)));
    };
    unsigned gathers = 0, samples = 0, dynamic = 0, constant = 0, accesses = 0;
    for (size_t i = 0; i < program.size(); ++i) {
        const auto& instr = program[i];
        const bool gather = starts(instr, "gather4");
        const bool sample = std::regex_match(instr.opcode, std::regex(R"(saml?(\..*)?)"));
        if (!gather && !sample)
            continue;
        ++accesses;
        // The fixture's own accesses all carry the `.o` operand; the preamble may hold one
        // sample of its own (no offset), which is not an arm.
        if (instr.opcode.find(".o") == std::string::npos)
            continue;
        REQUIRE(instr.srcs.size() >= 2);
        gathers += gather;
        samples += sample;
        const auto* x = writer(program, i, instr.srcs[1]);
        if (immediate(x, "0xfffffff8") || immediate(x, "-8"))
            ++constant;
        else
            ++dynamic;
    }
    // One gather and three samples: the arms of the switch fallback would be hundreds.
    REQUIRE(accesses <= 5);
    REQUIRE(gathers == 1);
    REQUIRE(samples == 3);
    REQUIRE(constant == 1);
    REQUIRE(dynamic == 3);
    std::cout << "dynamic-offset: 1 gather and 3 samples, 3 offsets in computed registers, 1 constant\n";
}

struct LoopRegion {
    size_t start, end;   // program indices of the loop body [start, end)
    unsigned isams, nops;
};

std::vector<LoopRegion> back_edge_regions(const std::vector<Instruction>& program,
                                          const std::unordered_map<std::string, size_t>& labels)
{
    // A branch to a label defined earlier in the program closes a loop; the
    // instructions between the label and the branch form its body.
    static const std::regex target(R"(#(l\d+))");
    std::vector<LoopRegion> regions;
    for (size_t i = 0; i < program.size(); ++i) {
        std::smatch m;
        if (!std::regex_search(program[i].text, m, target))
            continue;
        const auto label = labels.find(m[1]);
        if (label == labels.end() || label->second >= i)
            continue;
        LoopRegion region{label->second, i, 0, 0};
        for (size_t j = region.start; j < region.end; ++j) {
            region.isams += starts(program[j], "isam");
            region.nops += is_nop(program[j]);
        }
        regions.push_back(region);
    }
    return regions;
}

// Census of a region's branches by target: one to a label before the region
// is a back edge, one past the region's end exits it, the rest stay inside.
// A control transfer is either a conditional branch ("br", which also covers
// "brao") or an unconditional "jump"; the unrolled main loop's back edge is
// the clones' unconditional jump to the head, so both forms count.  Only the
// branch AT end can be the back edge, so the census scans [start, end]
// inclusive.  The unrolled main loop exits exactly once -- through its head
// guard -- when the cloned bound tests are proven redundant by the guard and
// removed; every test that is not proven keeps its clone's exit branch.
struct BranchCensus {
    size_t backward = 0, exit = 0, internal = 0;
};

BranchCensus branch_census(const std::vector<Instruction>& program,
                           const LoopRegion& region,
                           const std::unordered_map<std::string, size_t>& labels)
{
    static const std::regex target(R"(#(l\d+))");
    BranchCensus census;
    for (size_t j = region.start; j <= region.end && j < program.size(); ++j) {
        if (!starts(program[j], "br") && !starts(program[j], "jump"))
            continue;
        std::smatch m;
        if (!std::regex_search(program[j].text, m, target))
            continue;
        const auto label = labels.find(m[1]);
        if (label == labels.end())
            continue;
        /* The back edge jumps to the region's head label (== start); an exit
         * jumps to a label at or past the region's end. */
        if (label->second <= region.start)
            ++census.backward;
        else if (label->second >= region.end)
            ++census.exit;
        else
            ++census.internal;  // privacy-scan: ok -- struct member, not a host name
    }
    return census;
}

// True when the decoded line names the value among its numeric tokens
// (decimal or 0x-hex, with or without parentheses).
bool mentions(const Instruction& instr, uint64_t value)
{
    static const std::regex number(R"(\b(0[xX][0-9a-fA-F]+|\d+)\b)");
    for (std::sregex_iterator it(instr.text.begin(), instr.text.end(), number), end;
         it != end; ++it) {
        const std::string token = (*it)[1];
        const bool hex = token.size() > 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X');
        const uint64_t parsed = hex ? std::stoull(token, nullptr, 16) : std::stoull(token);
        if (parsed == value)
            return true;
    }
    return false;
}

// The strengthened entry condition of the main unroll: the group is entered
// while the induction is below the bound minus (factor - 1) * stride, the
// subtraction saturating unsigned so the guard itself never wraps. The guard
// is uniform and loop-invariant, so ir3 folds it into the prologue and
// stores it in CONST: the decoded chain is a (sat)sub.u mentioning the extra
// whose result feeds a prologue stc (CONST store) or the loop's unsigned
// entry comparison directly. The clone groups legitimately add multiples of
// the stride to the induction, so no absence check is made for those;
// wrap_enumeration() covers the guard's equivalence.
bool saturating_guard(const std::vector<Instruction>& program, uint64_t extra)
{
    for (size_t j = 0; j < program.size(); ++j) {
        const Instruction& instr = program[j];
        if (!starts(instr, "sub.u") || instr.text.find("(sat)") == std::string::npos ||
            !mentions(instr, extra))
            continue;
        for (const auto& dst : instr.dsts)
            for (size_t k = j + 1; k < program.size(); ++k)
                if ((starts(program[k], "stc") || starts(program[k], "cmps.u")) &&
                    std::any_of(program[k].srcs.begin(), program[k].srcs.end(),
                                [&](const std::string& src) { return src == dst; }))
                    return true;
    }
    return false;
}

// The particle scan shape with and without the source unroll hint. The
// Unroll mask alone (SPIR-V LoopControl Unroll, e.g. [[unroll]]) carries no
// factor: neither variant unrolls -- the count (SPIR-V LoopControl
// PartialCount) is the only request the unroller honors (see unroll_count).
// The masked variant must stay a single-iteration loop comparing the
// induction directly against the bound, exactly like the plain one. Both
// variants are additionally compiled, dispatched and retired through the
// mock backend: the mock verifies PM4 encoding and fence retirement, not
// ISA execution (the transport never interprets shader ISA).
void unroll(const char* hinted_path, const char* plain_path, bool print)
{
    using namespace piano::a830;
    Shader hinted, plain;
    compile(hinted_path, hinted);
    compile(plain_path, plain);
    std::unordered_map<std::string, size_t> hinted_labels, plain_labels;
    const auto hinted_program = disassemble(hinted.code, print, &hinted_labels);
    const auto plain_program = disassemble(plain.code, print, &plain_labels);

    const auto hinted_regions = back_edge_regions(hinted_program, hinted_labels);
    const auto plain_regions = back_edge_regions(plain_program, plain_labels);

    REQUIRE(hinted_regions.size() == 1);
    REQUIRE(hinted_regions[0].isams == 1);
    REQUIRE(plain_regions.size() == 1);
    REQUIRE(plain_regions[0].isams == 1);

    Engine engine(Backend::mock);
    for (const char* path : {hinted_path, plain_path}) {
        const auto pipeline = engine.compile(read_spirv(path));
        std::vector<Binding> args;
        for (unsigned index = 0; index < 3; ++index)
            args.push_back({index, engine.allocate(4096), 0, 4096});
        REQUIRE(engine.wait(engine.dispatch(pipeline, args, {1, 1, 1})));
    }
    std::cout << "unroll: the Unroll mask alone leaves both scan loops "
                 "single-iteration\n";
}

// The unrolled loop must visit exactly the elements the source loop visits,
// and its own guard must never wrap. Both are checked in closed form over
// bounds near 2^32 (simulating every iteration is not an option at that
// range): the source visits floor((bound - 1 - start) / stride) + 1
// elements while start < bound; the unrolled form runs main passes of
// `factor` elements while induction < bound - extra (the saturating
// guard), then single remainder iterations below the bound.
//
// A source whose last visited induction is >= 2^bit_size - stride wraps its
// own u32 induction and never terminates -- the source's pathology, not the
// transformation's; those pairs are skipped and counted. For every pair the
// source survives, the unrolled form must visit the same count and never
// wrap its own u32 induction: the guard saturates, and the induction
// advance's wrap region coincides with the source's (a main-pass induction
// at or above 2^32 - factor * stride implies a source induction at or
// above 2^32 - stride, because the two sequences differ by a multiple of
// the stride).
//
// The removal proof is checked over the same pairs for both source factors
// (4 and 3): when the entry guard admits a pass, every clone's own bound
// test is implied by it.  With start < usub_sat(bound, extra) and
// extra = (factor - 1) * stride, each clone k (0 <= k < factor) tests
//
//     start + k * stride < bound,
//
// and start + k * stride <= start + extra < bound < 2^32, so the test is
// true and the induction cannot wrap: the clone visits the element the
// source would visit, and dropping the test changes no visit and no
// induction value.  Sub-factor bounds (bound <= extra) reject entry
// outright -- no clone test ever runs -- and bounds within one stride of
// 2^32 keep start + k * stride below the wrap region.
void wrap_enumeration()
{
    constexpr uint64_t stride = 32;
    constexpr uint64_t limit = UINT64_C(1) << 32;

    const std::vector<uint64_t> bounds = {0, 1, 31, 32, 33, 63, 64, 65, 95, 96, 97, 127, 128, 129,
                                          190, 191, 192, limit - 191, limit - 129, limit - 128,
                                          limit - 97, limit - 96, limit - 65, limit - 64,
                                          limit - 63, limit - 33, limit - 32, limit - 31,
                                          limit - 1};
    const std::vector<uint64_t> starts = {0, 1, 5, 31, 32, 33, 63, 95, 96, 127, 128, 129,
                                          limit - 129, limit - 128, limit - 97, limit - 96,
                                          limit - 65, limit - 64, limit - 33, limit - 32,
                                          limit - 31, limit - 1};

    unsigned total_checked = 0, total_skipped = 0;
    for (const uint64_t factor : {UINT64_C(4), UINT64_C(3)}) {
        const uint64_t extra = (factor - 1) * stride;
        const auto source_count = [&](uint64_t start, uint64_t bound) {
            return start < bound ? (bound - 1 - start) / stride + 1 : uint64_t(0);
        };
        const auto source_wraps = [&](uint64_t start, uint64_t bound) {
            const uint64_t count = source_count(start, bound);
            return count != 0 && start + (count - 1) * stride >= limit - stride;
        };
        const auto unrolled_count = [&](uint64_t start, uint64_t bound) {
            const uint64_t guard = bound >= extra ? bound - extra : 0;
            const uint64_t passes = start < guard ? (guard - 1 - start) / (factor * stride) + 1 : 0;
            const uint64_t ind = start + passes * factor * stride;
            const uint64_t rest = ind < bound ? (bound - 1 - ind) / stride + 1 : 0;
            return passes * factor + rest;
        };
        const auto unrolled_wraps = [&](uint64_t start, uint64_t bound) {
            const uint64_t guard = bound >= extra ? bound - extra : 0;
            const uint64_t passes = start < guard ? (guard - 1 - start) / (factor * stride) + 1 : 0;
            const uint64_t last_main = start + (passes != 0 ? passes - 1 : 0) * factor * stride;
            const uint64_t ind = start + passes * factor * stride;
            const uint64_t rest = ind < bound ? (bound - 1 - ind) / stride + 1 : 0;
            const uint64_t last_rest = ind + (rest != 0 ? rest - 1 : 0) * stride;
            return (passes != 0 && last_main >= limit - factor * stride) ||
                   (rest != 0 && last_rest >= limit - stride);
        };

        // The saturating guard is equivalent to the wrapped addition exactly
        // when the addition does not wrap: ind < usub_sat(bound, extra) iff
        // ind + extra < bound, for every unsigned ind and bound.
        const std::vector<uint64_t> ind_values = {0, 1, 31, 32, 63, 64, 95, 96, 97, limit - 1};
        for (const uint64_t bound : bounds) {
            std::vector<uint64_t> inds = ind_values;
            inds.push_back(bound > extra ? bound - extra : 0);
            inds.push_back(bound > extra ? bound - extra + 1 : limit - 1);
            for (const uint64_t ind : inds) {
                const uint64_t room = bound >= extra ? bound - extra : 0;
                REQUIRE((ind < room) == (ind + extra < bound));
            }
        }

        // A trip count that is not a multiple of the factor: the remainder
        // loop covers the tail (bound 190 visits six elements -- 6 % 4 == 2;
        // bound 200 visits seven -- 7 % 3 == 1 and 7 % 4 == 3).
        REQUIRE(source_count(0, 190) == 6);
        REQUIRE(unrolled_count(0, 190) == 6);
        REQUIRE(source_count(0, 200) == 7);
        REQUIRE(unrolled_count(0, 200) == 7);

        unsigned checked = 0, skipped = 0;
        for (const uint64_t start : starts) {
            for (const uint64_t bound : bounds) {
                if (source_wraps(start, bound)) {
                    ++skipped;
                    continue;
                }
                REQUIRE(unrolled_count(start, bound) == source_count(start, bound));
                REQUIRE(!unrolled_wraps(start, bound));
                // The removal proof: whenever the guard admits the pass,
                // every clone's test holds and its induction never wraps.
                const uint64_t room = bound >= extra ? bound - extra : 0;
                if (start < room) {
                    for (uint64_t k = 0; k < factor; ++k) {
                        REQUIRE(start + k * stride < bound);
                        REQUIRE(start + k * stride < limit);
                    }
                }
                ++checked;
            }
        }
        REQUIRE(checked != 0);
        total_checked += checked;
        total_skipped += skipped;
    }
    std::cout << "wrap-enumeration: " << total_checked << " pairs match, " << total_skipped
              << " source-wrap pairs skipped; clone-test removal implied by the guard\n";
}

// The same particle scan shape compiled from MSL with source unroll counts:
// unroll_count(4), unroll_count(3), no pragma, and a loop-carried-bound
// variant. The count reaches the translator as SPIR-V LoopControl
// PartialCount and the NIR unroller takes its factor from it: the x4
// fixture's main loop carries four load groups, the x3 fixture's three, and
// each keeps the single-iteration remainder loop after it. The plain
// fixture stays single-iteration.
//
// The cloned bound tests are only redundant where the strengthened head
// guard proves them: same induction (the guard's), same loop-invariant
// bound, same constant stride, and a break arm that only breaks. For the
// particle shape that proof holds, so clones 2..factor carry no test: the
// main loop exits exactly once, through the guard (branch_census below),
// and the tail keeps loading one pair per visit. The mutable-bound fixture
// changes its bound inside the loop -- the guard cannot prove the clones'
// tests -- so all four tests survive and the census sees four exits.
//
// The strengthened entry condition is unsigned-saturating (ir3 lowers
// usub_sat to a (sat)sub.u uniform-folded into the prologue's CONST
// store), so the guard never wraps; wrap_enumeration() checks the guard's
// equivalence, the visited-element count and the removal proof in closed
// form, and the mock engine verifies PM4 encoding and fence retirement,
// not ISA execution.
void unroll_count(const char* air_path, bool print)
{
    std::ifstream input(air_path, std::ios::binary | std::ios::ate);
    REQUIRE(input && input.tellg() > 0);
    std::vector<uint8_t> air(static_cast<size_t>(input.tellg()));
    input.seekg(0);
    REQUIRE(input.read(reinterpret_cast<char*>(air.data()), air.size()));

    struct Result {
        Shader shader;
        const char* error = nullptr;
    };
    const auto consume = +[](void* context, const uint32_t* words, size_t count,
                             const char* entry, const piano_direct_air_abi* abi) {
        auto& r = *static_cast<Result*>(context);
        return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi,
                                             &r.shader.code, &r.error);
    };
    const uint32_t local[] = {32, 1, 1};

    struct Variant {
        std::unordered_map<std::string, size_t> labels;
        std::vector<Instruction> program;
        std::vector<LoopRegion> regions;
    };
    std::vector<Variant> variants;
    const auto extra_variant = [&](const std::vector<uint8_t>& bytes, const char* entry, bool dump) {
        Result result;
        char error[2048]{};
        if (piano_direct_translate_air(bytes.data(), bytes.size(), entry, local, false, nullptr, 0,
                                      consume, &result, error, sizeof(error)))
            throw std::runtime_error(result.error ? result.error : error);
        Variant variant;
        variant.program = disassemble(result.shader.code, dump, &variant.labels);
        variant.regions = back_edge_regions(variant.program, variant.labels);
        return variant;
    };
    for (const char* entry : {"unroll_count4_scan", "unroll_count3_scan", "unroll_plain_scan",
                              "unroll_mutable_bound_scan"}) {
        Result result;
        char error[2048]{};
        if (piano_direct_translate_air(air.data(), air.size(), entry, local, false,
                                       nullptr, 0, consume, &result, error, sizeof(error)))
            throw std::runtime_error(result.error ? result.error : error);
        Variant variant;
        variant.program = disassemble(result.shader.code, print, &variant.labels);
        variant.regions = back_edge_regions(variant.program, variant.labels);
        variants.push_back(std::move(variant));
    }
    REQUIRE(variants.size() == 4);

    // x4: four load groups in the main loop, one in the remainder after it.
    const Variant& four = variants[0];
    REQUIRE(four.regions.size() == 2);
    const LoopRegion* four_main = nullptr;
    const LoopRegion* four_remainder = nullptr;
    for (const auto& region : four.regions) {
        if (region.isams == 4)
            four_main = &region;
        else if (region.isams == 1)
            four_remainder = &region;
    }
    REQUIRE(four_main && four_remainder);
    REQUIRE(four_remainder->start > four_main->end);
    REQUIRE(saturating_guard(four.program, 96));
    REQUIRE(four_main->nops * four_remainder->isams < four_remainder->nops * four_main->isams);

    // x3: the factor comes from the source count, not a fixed four.
    const Variant& three = variants[1];
    REQUIRE(three.regions.size() == 2);
    const LoopRegion* three_main = nullptr;
    const LoopRegion* three_remainder = nullptr;
    for (const auto& region : three.regions) {
        if (region.isams == 3)
            three_main = &region;
        else if (region.isams == 1)
            three_remainder = &region;
    }
    REQUIRE(three_main && three_remainder);
    REQUIRE(three_remainder->start > three_main->end);
    REQUIRE(saturating_guard(three.program, 64));

    // (a) The particle shape: the cloned bound tests are proven redundant by
    // the strengthened guard and removed. The main region keeps exactly one
    // back edge and exactly one exit -- the head guard's branch to the
    // remainder; no mid-pass comparison against the original bound survives
    // (the guard compares against bound - extra, saturating).
    const auto four_census = branch_census(four.program, *four_main, four.labels);
    REQUIRE(four_census.backward == 1);
    REQUIRE(four_census.exit == 1);
    const auto three_census = branch_census(three.program, *three_main, three.labels);
    REQUIRE(three_census.backward == 1);
    REQUIRE(three_census.exit == 1);

    // (b) The loop-carried bound: the guard proves the clones below the
    // bound it was computed from, but this loop's bound changes inside the
    // loop, so every clone's test is kept: guard + three clones = four
    // exits, one back edge.
    const Variant& mutable_bound = variants[3];
    REQUIRE(mutable_bound.regions.size() == 2);
    const LoopRegion* mut_main = nullptr;
    const LoopRegion* mut_remainder = nullptr;
    for (const auto& region : mutable_bound.regions) {
        if (region.isams == 4)
            mut_main = &region;
        else if (region.isams == 1)
            mut_remainder = &region;
    }
    REQUIRE(mut_main && mut_remainder);
    REQUIRE(mut_remainder->start > mut_main->end);
    REQUIRE(saturating_guard(mutable_bound.program, 96));
    const auto mut_census = branch_census(mutable_bound.program, *mut_main, mutable_bound.labels);
    REQUIRE(mut_census.backward == 1);
    REQUIRE(mut_census.exit == 4);

    // No count: the loop stays single-iteration.
    const Variant& plain = variants[2];
    REQUIRE(plain.regions.size() == 1);
    REQUIRE(plain.regions[0].isams == 1);

    // (d) A clone compare with a live user besides the exit branch is not
    // deleted: the test survives (guard + three clones = four exits).
    const Variant& live = extra_variant(air, "unroll_live_pred_scan", print);
    REQUIRE(live.regions.size() == 2);
    const LoopRegion* live_main = nullptr;
    for (const auto& region : live.regions)
        if (region.isams == 4)
            live_main = &region;
    REQUIRE(live_main);
    REQUIRE(saturating_guard(live.program, 96));
    const auto live_census = branch_census(live.program, *live_main, live.labels);
    REQUIRE(live_census.backward == 1);
    REQUIRE(live_census.exit == 4);

    // (c) An unrelated constant add on the induction ahead of the real one in
    // the tail must not supply the stride: the phi's loop-carried source is
    // `i + 64`, so the guard subtracts 3 * 64 = 192 and the clones -- which
    // step by 64 -- are proven in bounds and carry no test.
    const Variant& tail = extra_variant(air, "unroll_tail_stride_scan", print);
    REQUIRE(tail.regions.size() == 2);
    const LoopRegion* tail_main = nullptr;
    for (const auto& region : tail.regions)
        if (region.isams == 4)
            tail_main = &region;
    REQUIRE(tail_main);
    REQUIRE(saturating_guard(tail.program, 192));
    const auto tail_census = branch_census(tail.program, *tail_main, tail.labels);
    REQUIRE(tail_census.backward == 1);
    REQUIRE(tail_census.exit == 1);

    wrap_enumeration();

    using namespace piano::a830;
    Engine engine(Backend::mock);
    const auto bytes = std::span<const std::byte>(reinterpret_cast<const std::byte*>(air.data()),
                                                  air.size());
    for (const char* entry : {"unroll_count4_scan", "unroll_count3_scan", "unroll_plain_scan",
                              "unroll_mutable_bound_scan", "unroll_tail_stride_scan",
                              "unroll_live_pred_scan"}) {
        const auto pipeline = engine.compile_air(bytes, entry, {32, 1, 1});
        std::vector<Binding> args;
        for (unsigned index = 0; index < 4; ++index)
            args.push_back({index, engine.allocate(4096), 0, 4096});
        REQUIRE(engine.wait(engine.dispatch(pipeline, args, {1, 1, 1})));
    }
    std::cout << "unroll-count: main loops " << four_main->isams << "/" << three_main->isams
              << " load groups with saturating guards; cloned tests removed where proven"
              << " (x4/x3 exits=1), kept for the mutable bound (exits=4) and for a compare"
              << " with a live user (exits=" << live_census.exit << "); mock dispatch retired\n";
}

// ---- closed-form model of nir_lower_idiv's 32-bit division sequences ----
//
// Upstream fa252c1c966 adds emit_udiv_fp32() and 6259aefccde turns it on for
// ir3. The mock engine encodes PM4 and retires fences but does not execute a
// program, so the arithmetic itself is checked here against exact integer
// division: both sequences are transcribed operation for operation, with the
// hardware reciprocal's error carried as an ulp offset on its bit pattern (the
// same trick the NIR code uses to nudge the reciprocal down by 8 ulp).

float f32(double value) { return static_cast<float>(value); }

uint32_t f32_bits(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

float f32_from_bits(uint32_t bits)
{
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// The sign of a 32-bit pattern, without a conversion the standard
// leaves implementation-defined.
bool is_negative(uint32_t value) { return std::bit_cast<int32_t>(value) < 0; }

// u2f32 rounds to nearest even; fcvt.u32.f32 truncates toward zero and
// clamps, which is what makes the -512.0 bias of the first estimate harmless
// when the true quotient is zero.
float u2f32(uint32_t value) { return f32(static_cast<double>(value)); }

uint32_t f2u32(float value)
{
    if (!(value > 0.0f))
        return 0u;
    if (value >= 4294967296.0f)
        return 0xffffffffu;
    return static_cast<uint32_t>(value);
}

uint32_t umul_high(uint32_t lhs, uint32_t rhs)
{
    return static_cast<uint32_t>((static_cast<uint64_t>(lhs) * rhs) >> 32);
}

uint32_t saturating_add(uint32_t lhs, uint32_t rhs)
{
    const uint64_t sum = static_cast<uint64_t>(lhs) + rhs;
    return sum > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(sum);
}

// Hardware reciprocal of a positive binary32, off by `ulp` ulps.
float model_rcp(uint32_t denom, int ulp)
{
    const float exact = f32(1.0 / static_cast<double>(u2f32(denom)));
    return f32_from_bits(static_cast<int32_t>(f32_bits(exact)) + ulp);
}

// emit_udiv(): a 32.32 reciprocal applied with two umul_high. This pin lowers
// nir_op_umul_high through nir_lower_alu, which is arithmetically the same
// product, so the NIR sequence is the model.
uint32_t model_emit_udiv(uint32_t numer, uint32_t denom, bool modulo, int ulp)
{
    const float rcp = model_rcp(denom, ulp);
    uint32_t estimate = f2u32(f32(rcp * f32(4294966784.0)));
    const uint32_t refined = estimate + umul_high(estimate, estimate * (0u - denom));
    uint32_t quotient = umul_high(numer, refined);
    uint32_t remainder = numer - quotient * denom;
    const bool over = remainder >= denom;
    if (!modulo && over)
        quotient += 1u;
    remainder = over ? remainder - denom : remainder;
    const bool again = remainder >= denom;
    if (modulo)
        return again ? remainder - denom : remainder;
    return quotient + (again ? 1u : 0u);
}

// emit_udiv_fp32(): the reciprocal is nudged down 8 ulp with an integer
// subtract on its bit pattern, both corrections are fused multiply-adds and
// the integer multiplies left are low-32 ones.
uint32_t model_emit_udiv_fp32(uint32_t numer, uint32_t denom, bool modulo, int ulp)
{
    float rcp = model_rcp(denom, ulp);
    rcp = f32_from_bits(static_cast<int32_t>(f32_bits(rcp)) - 8);
    uint32_t quotient = f2u32(std::fma(rcp, u2f32(numer), -512.0f));
    uint32_t remainder = numer - quotient * denom;
    const uint32_t step = f2u32(std::fma(rcp, u2f32(remainder), -6.103515625e-05f));
    quotient = saturating_add(quotient, step);
    remainder = numer - quotient * denom;
    const bool over = remainder >= denom;
    if (modulo)
        return over ? remainder - denom : remainder;
    return saturating_add(quotient, over ? 1u : 0u);
}

// emit_idiv() on top of either sequence: idiv truncates toward zero (the sign
// is the XOR of the two signs), imod keeps the sign of the dividend and adds
// the signed denominator back when the two signs differ.
uint32_t model_idiv(uint32_t numer, uint32_t denom, bool modulo, int ulp, bool fp32)
{
    const auto divide = [&](uint32_t n, uint32_t d, bool take_modulo) {
        return fp32 ? model_emit_udiv_fp32(n, d, take_modulo, ulp)
                    : model_emit_udiv(n, d, take_modulo, ulp);
    };
    const uint32_t lhs = numer == 0x80000000u ? numer : (is_negative(numer) ? -numer : numer);
    const uint32_t rhs = denom == 0x80000000u ? denom : (is_negative(denom) ? -denom : denom);
    if (!modulo) {
        const uint32_t quotient = divide(lhs, rhs, false);
        const bool negative = is_negative(numer ^ denom);
        return negative ? 0u - quotient : quotient;
    }
    uint32_t remainder = divide(lhs, rhs, true);
    const bool lhs_negative = is_negative(numer);
    const bool rhs_negative = is_negative(denom);
    if (lhs_negative)
        remainder = 0u - remainder;
    const bool same_sign = lhs_negative == rhs_negative;
    if (remainder != 0u && !same_sign)
        remainder += denom;
    return remainder;
}

// The counterexample upstream 6259aefccde reports, in closed form. Adreno's
// rcp rounds 1.0f / 47721859.0f up by one ulp (850657281 where 850657280 is
// correct); the uncorrected sequence's 32.32 estimate then lands on 90
// instead of 89, d * 90 wraps past 2^32, and a correction step that can only
// add one never recovers: 31 instead of 14. Both sequences are checked over
// the whole ulp window the 8 ulp nudge is claimed to cover.
void udiv_model()
{
    constexpr uint32_t numer = 703787787u, denom = 47721859u;
    const uint32_t quotient = numer / denom, remainder = numer % denom;
    REQUIRE(model_emit_udiv(numer, denom, false, 0) == quotient);
    REQUIRE(model_emit_udiv(numer, denom, false, +1) == 31u);
    REQUIRE(model_emit_udiv(numer, denom, true, +1) == 3519377454u);
    REQUIRE(model_emit_udiv_fp32(numer, denom, false, +1) == quotient);
    REQUIRE(model_emit_udiv_fp32(numer, denom, true, +1) == remainder);

    // Edge values, powers of two, the signed extremes and random pairs. The
    // INT32_MIN / -1 quotient does not fit a signed int, so it is compared
    // against the two's-complement wrap the sequence produces.
    std::vector<uint32_t> edges = {0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u, 15u, 16u, 31u, 32u, 63u,
                                   255u, 256u, 65535u, 65536u, 0x3fffffffu, 0x40000000u,
                                   0x7fffffffu, 0x80000000u, 0x80000001u, 0xfffffffeu,
                                   0xffffffffu, denom, numer};
    for (unsigned bit = 0; bit < 32; ++bit)
        edges.push_back(uint32_t(1) << bit);
    const auto signed_value = [](uint32_t value) { return static_cast<int64_t>(std::bit_cast<int32_t>(value)); };
    const auto exact_quotient = [&](uint32_t n, uint32_t d) {
        const int64_t a = signed_value(n), b = signed_value(d);
        const int64_t magnitude = (a < 0 ? -a : a) / (b < 0 ? -b : b);
        return (a < 0) != (b < 0) ? -magnitude : magnitude;
    };
    const auto exact_remainder = [&](uint32_t n, uint32_t d) {
        const int64_t a = signed_value(n), b = signed_value(d);
        int64_t value = (a < 0 ? -a : a) % (b < 0 ? -b : b);
        if (a < 0)
            value = -value;
        if (value != 0 && (a < 0) != (b < 0))
            value += b;
        return static_cast<uint32_t>(value);
    };

    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    for (const uint32_t n : edges)
        for (const uint32_t d : edges)
            if (d != 0u)
                pairs.emplace_back(n, d);
    pairs.emplace_back(numer, denom);
    pairs.emplace_back(denom, numer);
    std::mt19937 random(1216);
    for (unsigned index = 0; index < 4000; ++index) {
        const uint32_t n = random();
        uint32_t d = random();
        if (d == 0u)
            d = 1u;
        pairs.emplace_back(n, d);
    }

    unsigned checked = 0, uncorrected = 0;
    for (const auto& [n, d] : pairs) {
        for (const int ulp : {-128, -64, -1, 0, 1, 2, 8}) {
            REQUIRE(model_emit_udiv_fp32(n, d, false, ulp) == n / d);
            REQUIRE(model_emit_udiv_fp32(n, d, true, ulp) == n % d);
            REQUIRE(model_idiv(n, d, false, ulp, true) ==
                    static_cast<uint32_t>(exact_quotient(n, d)));
            REQUIRE(model_idiv(n, d, true, ulp, true) == exact_remainder(n, d));
            checked += 4;
            // The same pairs through the uncorrected sequence, for the record:
            // exact at a correctly rounded reciprocal, wrong once Adreno's rcp
            // rounds up. The rate is far below one in a million over the whole
            // 32-bit domain, so this sample only has to show it is not zero.
            uncorrected += model_emit_udiv(n, d, false, ulp) != n / d;
        }
    }
    REQUIRE(uncorrected != 0u);
    std::cout << "udiv-model: " << checked << " divisions exact over the ulp window; the "
                 "uncorrected sequence missed "
              << uncorrected << " of them\n";
}

// The same four operations compiled through the production compiler. The
// fixture loads both operands, so nothing folds and every division reaches
// nir_lower_idiv, where CSE leaves one sequence per sign pair.
//
// emit_udiv_fp32() is recognisable in the decoded program and the 32.32
// sequence it replaces is not:
//
//   rcp                             the reciprocal stays in fp32
//   add.u <r>, <r>, -8              stepped down 8 ulp on its bit pattern
//   mad.f32 <r>, <rcp>, <r>, -512.0 first correction
//   mad.f32 <r>, <rcp>, <r>, -2^-14 second correction
//
// The 32.32 path instead spends a float multiply by 2^32 - 512 and two
// umul_high expansions, which this pin lowers through nir_lower_alu into a
// mull.u/madsh.m16/shr.b cluster. The fixture does no floating point
// arithmetic of its own, so a float multiply anywhere in the program means
// the corrected path did not run.
//
// Measured on this fixture: 192 instructions with the backport, 240 without.
void udiv_correction(const char* path, bool print)
{
    udiv_model();

    Shader shader;
    compile(path, shader);
    const auto program = disassemble(shader.code, print);

    unsigned reciprocals = 0, nudges = 0, corrections = 0, float_multiplies = 0;
    for (size_t index = 0; index < program.size(); ++index) {
        const auto& instr = program[index];
        if (starts(instr, "mad.f32"))
            ++corrections;
        if (starts(instr, "mul.f"))
            ++float_multiplies;
        if (!starts(instr, "rcp"))
            continue;
        ++reciprocals;
        // The nudge consumes the reciprocal, so it is within a few instructions
        // of it once the delay slots are filled.
        for (size_t next = index + 1; next < program.size() && next <= index + 3; ++next) {
            const auto& after = program[next];
            if (starts(after, "add.u") && after.text.find(", -8") != std::string::npos) {
                ++nudges;
                break;
            }
        }
    }
    REQUIRE(reciprocals != 0u);
    REQUIRE(nudges == reciprocals);
    REQUIRE(corrections >= 2u * reciprocals);
    REQUIRE(float_multiplies == 0u);
    REQUIRE(program.size() <= 208u);
    std::cout << "udiv-correction: " << program.size() << " instructions carry " << reciprocals
              << " reciprocal(s), " << nudges << " ulp nudge(s) and " << corrections
              << " fused correction(s)\n";
}

// Upstream Mesa acdc92ace4fe (MR !46098): nir_unsigned_upper_bound for
// nir_op_imul by a constant previously clamped overflowing products to
// (max / C) * C, which is unsound for any non-power-of-two constant C because
// modular multiplication wraps modulo 2^N (for odd C it is a bijection on
// [0, 2^N - 1]).
//
// In pitchsweep's eval_fmt, t = h_prev * 0x297A2D39u feeds
// 1u + (((t ^ (t >> 15)) >> 24) % 254u), which AIR lowers to
// ((t > 0xFDFFFFFFu ? ((t >> 24) + 2u) : (t >> 24)) & 0xFFu) + 1u.
// Without acdc92ace4fe, uub(t) = (0xFFFFFFFFu / 0x297A2D39u) * 0x297A2D39u =
// 0xF8DD0F56u < 0xFDFFFFFFu, so nir_opt_uub folds the comparison to false and
// deletes the wrap-around add/select/mask, leaving 1u + (t >> 24).
void uub_imul_urem(const char* air_path, bool print)
{
    std::ifstream file(air_path, std::ios::binary);
    REQUIRE(file.good());
    const std::vector<uint8_t> air{std::istreambuf_iterator<char>(file), {}};
    REQUIRE(!air.empty());

    struct Result {
        Shader shader;
        const char* error = nullptr;
    } result;
    const auto consume = [](void* context, const uint32_t* words, size_t count,
                            const char* entry, const piano_direct_air_abi* abi) {
        auto& r = *static_cast<Result*>(context);
        return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi,
                                              &r.shader.code, &r.error);
    };
    const uint32_t local[] = {64, 1, 1};
    char error[2048]{};
    if (piano_direct_translate_air(air.data(), air.size(), "uub_imul_urem", local, false,
                                   nullptr, 0, consume, &result, error, sizeof(error)))
        throw std::runtime_error(result.error ? result.error : error);

    const auto program = disassemble(result.shader.code, print);

    // Check that the modulo-254 threshold comparison (0xfdffffff in code or
    // constant pool), the +2 wrap adjustment, and the low-byte mask
    // (and.b ..., 255) survive nir_opt_uub. Without acdc92ace4fe all vanish.
    bool saw_threshold_const = false;
    bool saw_add2 = false;
    bool saw_mask255 = false;
    for (const auto& instr : program) {
        if (mentions(instr, 0xfdffffffu) ||
            instr.text.find("-33554433") != std::string::npos)
            saw_threshold_const = true;
        if (starts(instr, "add.u") && mentions(instr, 2u))
            saw_add2 = true;
        if (instr.opcode == "and.b" && mentions(instr, 255u))
            saw_mask255 = true;
    }
    if (result.shader.code.constant_data_offset &&
        result.shader.code.constant_data_offset < result.shader.code.binary_bytes) {
        const auto* words = reinterpret_cast<const uint32_t*>(
            reinterpret_cast<const uint8_t*>(result.shader.code.binary) +
            result.shader.code.constant_data_offset);
        const size_t count =
            (result.shader.code.binary_bytes - result.shader.code.constant_data_offset) / 4;
        for (size_t i = 0; i < count; ++i) {
            if (words[i] == 0xfdffffffu)
                saw_threshold_const = true;
        }
    }
    REQUIRE(saw_threshold_const);
    REQUIRE(saw_add2);
    REQUIRE(saw_mask255);
    std::cout << "uub-imul-urem: " << program.size()
              << " instructions preserve 0xfdffffff threshold, +2 wrap, and & 255 mask\n";
}

} // namespace

int main(int argc, char** argv)
try {
    if (argc != 3 && !(argc == 4 && std::string_view(argv[1]) == "unroll"))
        throw std::invalid_argument("usage: piano-direct-ir3-tests "
                                    "barrier-sync|mixed-width|signed-fold|narrow-select|native-half|"
                                    "gather-offset|dynamic-offset|unroll-count|udiv-correction|uub-imul-urem|dump INPUT or "
                                    "unroll HINTED NOHINT");
    const std::string_view mode = argv[1];
    // Every check reads the decoded program. Report a Meson skip without it.
    if (std::getenv("PIANO_TEST_NO_DISASSEMBLY") && mode != "dump")
        return 77;
    const bool print = std::getenv("PIANO_TEST_PRINT_DISASSEMBLY") != nullptr;
    if (mode == "barrier-sync")
        barrier_sync(argv[2], print);
    else if (mode == "mixed-width")
        mixed_width(argv[2], print);
    else if (mode == "signed-fold")
        signed_fold(argv[2], print);
    else if (mode == "narrow-select")
        narrow_select(argv[2], print);
    else if (mode == "native-half")
        native_half(argv[2], print);
    else if (mode == "gather-offset")
        gather_offset(argv[2], print);
    else if (mode == "dynamic-offset")
        dynamic_offset(argv[2], print);
    else if (mode == "unroll")
        unroll(argv[2], argv[3], print);
    else if (mode == "unroll-count")
        unroll_count(argv[2], print);
    else if (mode == "udiv-correction")
        udiv_correction(argv[2], print);
    else if (mode == "uub-imul-urem")
        uub_imul_urem(argv[2], print);
    else if (mode == "dump") {
        Shader shader;
        compile(argv[2], shader);
        disassemble(shader.code, true);
    } else
        throw std::invalid_argument("unknown mode");
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
