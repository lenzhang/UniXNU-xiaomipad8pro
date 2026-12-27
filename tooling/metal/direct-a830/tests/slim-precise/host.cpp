// SPDX-License-Identifier: MIT
// host VECTORS CAPTURE MODE: run every probe kernel's final ir3 on the reference rows and report the units of the last
// place. CAPTURE.isa and CAPTURE.spv are capture's directories. MODE says what the compiler flags leave precise, which
// is what must be within Metal's bounds; the rest is only reported.
//   precise, contract  every function and division
//   arcp               every function, and the division without the flag
//   noarcp             the divisions of a fast module that keeps them
//   fast               the functions called by their precise names
#include "ir3.hpp"
#include "judge.hpp"

#include <filesystem>

static void flushDenormals(bool on) {
    uint64_t v;
    asm volatile("mrs %0, fpcr" : "=r"(v));
    v = on ? v | 1ull << 24 : v & ~(1ull << 24);
    asm volatile("msr fpcr, %0" : : "r"(v));
}

// Every significand pair, and every divisor's exponents against a few dividends: a half quotient rounded once.
static size_t halves(const ir3::Program &p, int unit, size_t &pairs) {
    ir3::Lane lane;
    lane.unit = unit;
    size_t wrong = 0;
    const auto one = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        const ir3::u32 in[2][4] = {{a | c << 16}, {b | d << 16}};
        ir3::u32 out[4] = {};
        lane.run(p, in, out);
        const uint32_t got[2] = {out[0] & 0xffff, out[0] >> 16}, x[2] = {a, c}, y[2] = {b, d};
        for (int i = 0; i < 2; ++i) {
            // A double quotient of halves cannot be near enough a tie to round twice wrongly.
            const __fp16 want = __fp16(double(ir3::f16(x[i])) / double(ir3::f16(y[i])));
            const uint32_t w = std::bit_cast<uint16_t>(want);
            const bool nan = std::isnan(float(want)), gotNan = std::isnan(ir3::f16(got[i]));
            wrong += nan || gotNan ? nan != gotNan : w != got[i];
            ++pairs;
        }
    };
    for (uint32_t a = 0; a < 1024; ++a)
        for (uint32_t b = 0; b < 1024; b += 2) one(0x3c00 | a, 0x3c00 | b, 0x3c00 | a, 0x3c00 | (b + 1));
    for (uint32_t a = 0; a < 0x10000; a += 61)
        for (uint32_t b = 0; b < 0x10000; b += 127) one(a, b, b, a);
    return wrong;
}

// Left to an instruction of the device, whose places only a readback measures.
static bool device(const std::string &name) { return name == "exp2" || name == "rsqrt" || name.starts_with("log"); }

static std::string contents(const std::filesystem::path &path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// Each kernel's final ir3. The compiler's dump keeps one file for kernels of the same SPIR-V, named for the first.
static std::map<std::string, std::string> captured(const std::string &capture) {
    std::map<std::string, std::string> labels, words, kernels;
    for (const auto &file : std::filesystem::directory_iterator(capture + ".isa"))
        if (file.path().extension() == ".isa") {
            std::ifstream f(file.path());
            std::string line;
            std::getline(f, line);
            const auto at = line.find("label=") + 6;
            labels[line.substr(at, line.find(' ', at) - at)] = file.path();
        }
    const std::filesystem::path spv = capture + ".spv";
    for (const auto &[label, isa] : labels) words[contents(spv / (label + ".spv"))] = isa;
    for (const auto &file : std::filesystem::directory_iterator(spv)) {
        const std::string name = file.path().stem();
        const auto found = words.find(contents(file.path()));
        if (found == words.end()) { fprintf(stderr, "no ir3 of %s\n", name.c_str()); exit(2); }
        kernels[name] = found->second;
    }
    return kernels;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    const Rows rows(argv[1]);
    const std::string mode = argv[3];
    const bool all = mode == "precise" || mode == "contract", functions = all || mode == "arcp", divisions = all || mode == "noarcp";
    if (!functions && !divisions && mode != "fast") return 2;
    const auto kernels = captured(argv[2]);
    if (kernels.empty()) return 2;
    size_t failed = 0, run = 0;
    Tally::head();
    for (const auto &[kernel, path] : kernels) {
        const ir3::Program program(path);
        const std::string prefix = kernel.substr(0, kernel.find('_')), name = kernel.substr(kernel.find('_') + 1);
        if (kernel == "half_div") {
            for (int unit = -1; unit <= 1; ++unit) {
                size_t pairs = 0;
                const size_t wrong = halves(program, unit, pairs);
                printf("%-22s %zu pairs, unit %+d, %zu not correctly rounded, %d instructions\n", kernel.c_str(), pairs, unit, wrong, program.instructions);
                if (divisions) failed += wrong;
            }
            continue;
        }
        const bool pair = kernel == "sincos_pair", vector = prefix == "v", fast = prefix == "fast";
        for (int part = 0; part <= int(pair); ++part) {
            const auto found = rows.find(pair ? (part ? "cos" : "sin") : name);
            if (found == rows.end()) { fprintf(stderr, "no rows for %s\n", kernel.c_str()); return 2; }
            const std::vector<Row> &r = found->second;
            Tally worst;
            for (int flush = 0; flush < 2; ++flush)
                for (int unit = -1; unit <= 1; ++unit) {
                    Tally t;
                    ir3::Lane lane;
                    lane.unit = unit;
                    const size_t width = vector ? 4 : 1;
                    for (size_t i = 0; i < r.size(); i += width) {
                        ir3::u32 in[2][4] = {}, out[4] = {};
                        for (size_t l = 0; l < width; ++l) in[0][l] = r[(i + l) % r.size()].x, in[1][l] = r[(i + l) % r.size()].y;
                        flushDenormals(flush);
                        lane.run(program, in, out);
                        flushDenormals(false);
                        // The unit has no other denormal mode: without the flush those rows say nothing.
                        for (size_t l = 0; l < width; ++l)
                            if (const Row &row = r[(i + l) % r.size()]; flush || !row.denormal) t.take(row, out[pair ? part : l]);
                    }
                    if (t.failures() > worst.failures() || (t.failures() == worst.failures() && t.worst >= worst.worst)) worst = t;
                }
            worst.print(kernel + (part ? ".cos" : ""), program.instructions);
            ++run;
            if (prefix == "precise" || (!fast && !device(name) && (name == "div" ? divisions : functions))) failed += worst.failures();
        }
    }
    printf("%s: %zu kernel results, %zu failures\n", mode.c_str(), run, failed);
    return failed != 0;
}
