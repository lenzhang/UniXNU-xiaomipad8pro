/* SPDX-License-Identifier: MIT */
// Regression checks that compile shader fixtures through the production
// Direct compiler and inspect the decoded A830 program.
#include "PianoGpuInputs.h"
#include "compiler.h"
#include "spirv_file.hpp"

#include "freedreno/isa/ir3-isa.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#define REQUIRE(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

namespace {

struct Instruction {
    std::string text;      // decoded line without label definitions
    bool sy = false, ss = false;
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

std::vector<Instruction> disassemble(const piano_direct_shader& shader, bool print)
{
    char* text = nullptr;
    size_t bytes = 0;
    FILE* stream = open_memstream(&text, &bytes);
    REQUIRE(stream);
    isa_decode_options options{};
    options.gpu_id = 800;
    options.show_errors = true;
    const auto code_bytes = shader.constant_data_offset ? shader.constant_data_offset : shader.binary_bytes;
    ir3_isa_disasm(shader.binary, code_bytes, stream, &options);
    REQUIRE(fclose(stream) == 0);
    std::unique_ptr<char, decltype(&std::free)> owned(text, std::free);
    if (print)
        std::cout << std::string_view(text, bytes);

    static const std::regex flags(R"(^((?:\([a-z0-9]+\)\s*)*)([a-z][a-z0-9_.]*)\s*(.*)$)");
    std::vector<Instruction> program;
    std::string_view rest(text, bytes);
    while (!rest.empty()) {
        const auto newline = rest.find('\n');
        std::string line(rest.substr(0, newline));
        rest.remove_prefix(newline == rest.npos ? rest.size() : newline + 1);
        line.erase(0, line.find_first_not_of(" \t"));
        std::smatch m;
        if (line.empty() || line.back() == ':' || !std::regex_match(line, m, flags))
            continue;
        Instruction instr;
        instr.text = line;
        instr.sy = m[1].str().find("(sy)") != std::string::npos;
        instr.ss = m[1].str().find("(ss)") != std::string::npos;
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

} // namespace

int main(int argc, char** argv)
try {
    if (argc != 3)
        throw std::invalid_argument("usage: piano-direct-ir3-tests "
                                    "barrier-sync|mixed-width|signed-fold|narrow-select|native-half|gather-offset|dump INPUT");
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
