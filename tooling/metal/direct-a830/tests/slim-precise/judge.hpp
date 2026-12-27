// SPDX-License-Identifier: MIT
// The operand rows of reference.py and the judgement of an answer against them, shared by the host run of the final
// ir3 (host.cpp) and the GPU readback (readback.mm).
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

struct Row { uint32_t x, y, want, flushed; double exact, flushedExact, bound; bool denormal, freeZero, exactly; };

struct Rows : std::map<std::string, std::vector<Row>> {
    explicit Rows(const char *path) {
        std::ifstream file(path);
        for (std::string line; std::getline(file, line);) {
            std::stringstream s(line);
            std::string name, flags, f[7];
            s >> name;
            for (std::string &w : f) s >> w;
            s >> flags;
            const auto word = [&](int i) { return strtoull(f[i].c_str(), nullptr, 16); };
            const auto has = [&](char c) { return flags.find(c) != flags.npos; };
            (*this)[name].push_back({uint32_t(word(0)), uint32_t(word(1)), uint32_t(word(2)), uint32_t(word(4)), std::bit_cast<double>(word(3)),
                                     std::bit_cast<double>(word(5)), atof(f[6].c_str()), has('d'), has('z'), has('x')});
        }
        if (empty()) { fprintf(stderr, "no operand rows in %s\n", path); exit(2); }
    }
};

enum class Kind { Fine, Off, Special, Sign };
struct Verdict { Kind kind; double ulp; };

// The distance of `got` from the unrounded answer, in units of the last place the answer has.
inline Verdict against(uint32_t bits, uint32_t want, double exact, double bound, bool freeZero, bool exactly) {
    const float got = std::bit_cast<float>(bits), w = std::bit_cast<float>(want);
    if (std::isnan(w) || std::isnan(got)) return {std::isnan(w) == std::isnan(got) ? Kind::Fine : Kind::Special, 0};
    if (bits == want) return {Kind::Fine, std::isfinite(exact) && std::isfinite(w) ? std::fabs(double(got) - exact) / std::ldexp(1.0, std::max(exact == 0 ? -126 : std::ilogb(exact), -126) - 23) : 0};
    if (got == 0 && w == 0) return {freeZero ? Kind::Fine : Kind::Sign, 0};
    if (exact == 0 || std::isinf(exact)) return {Kind::Special, 0};
    // An overflow past the bound of the largest number, or its absence, is measured as if the range went on.
    const double value = std::isinf(got) ? std::copysign(0x1p128, got) : double(got);
    const double ulp = std::fabs(value - exact) / std::ldexp(1.0, std::min(std::max(std::ilogb(exact), -126), 127) - 23);
    if (std::signbit(got) != std::signbit(w) && got != 0) return {Kind::Sign, ulp};
    if (exactly || bound <= 0.5) return {Kind::Off, ulp};       // one right answer, and this is another
    return {ulp <= bound ? Kind::Fine : Kind::Off, ulp};
}

// The A8xx reads a denormal float as a zero and writes a zero for one, which Metal allows. A row marked denormal may
// also have the answer that keeps them.
inline Verdict judge(const Row &r, uint32_t bits) {
    const Verdict v = against(bits, r.want, r.exact, r.bound, r.freeZero, r.exactly);
    if (v.kind == Kind::Fine || !r.denormal) return v;
    const float got = std::bit_cast<float>(bits), flushed = std::bit_cast<float>(r.flushed);
    if (got == 0 && std::fabs(flushed) <= 0x1.00002p-126f && (std::signbit(got) == std::signbit(flushed) || r.freeZero)) return {Kind::Fine, 0};
    return against(bits, r.flushed, r.flushedExact, r.bound, r.freeZero, false);
}

struct Tally {
    size_t rows = 0, off = 0, special = 0, sign = 0, bits = 0;
    double worst = 0, bound = 0;
    size_t bins[7] = {};                 // up to .5, 1, 2, 4, 16, 1024 ulp and more
    Row at{};
    uint32_t got = 0;
    void take(const Row &r, uint32_t answer) {
        const Verdict v = judge(r, answer);
        ++rows, bound = r.bound;
        bits += answer == r.want;
        off += v.kind == Kind::Off, special += v.kind == Kind::Special, sign += v.kind == Kind::Sign;
        if (v.kind != Kind::Fine && getenv("ROWS")) printf("  %08x %08x got %08x want %08x or %08x, %g ulp\n", r.x, r.y, answer, r.want, r.flushed, v.ulp);
        const double edges[] = {0.5, 1, 2, 4, 16, 1024};
        ++bins[std::upper_bound(edges, edges + 6, v.ulp, [](double a, double b) { return a <= b; }) - edges];
        if ((v.kind != Kind::Fine && !failures()) || (v.ulp > worst)) at = r, got = answer;
        worst = std::max(worst, v.ulp);
    }
    size_t failures() const { return off + special + sign; }
    static void head() { printf("%-16s %5s %6s %6s %6s %5s %5s %9s %5s  %-44s worst row\n", "kernel", "instr", "rows", "bits=", "ulp>", "spec", "sign", "max ulp", "bound", "ulp <=.5 <=1 <=2 <=4 <=16 <=1024 more"); }
    void print(const std::string &name, int instructions) const {
        printf("%-16s %5d %6zu %6zu %6zu %5zu %5zu %9.4g %5g  ", name.c_str(), instructions, rows, bits, off, special, sign, worst, bound);
        for (size_t b : bins) printf("%5zu ", b);
        printf("  %08x %08x got %08x want %08x\n", at.x, at.y, got, at.want);
    }
};
