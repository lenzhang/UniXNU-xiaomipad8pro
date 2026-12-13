/* SPDX-License-Identifier: MIT */
#pragma once

#include "pm4.hpp"
#include <cstdio>
#include <map>

namespace piano::a830::detail::timing {

unsigned mode();

struct Shader {
    uint64_t hash;
    uint32_t units, regs, shared;
    auto operator<=>(const Shader&) const = default;
};

enum class Point : uint8_t {
    start, launch, issued, boundary, idle, cche, cache, end
};

struct Batch {
    std::vector<Point> points;
    std::vector<Shader> shaders; // Physical launches, including grid slabs.
};

// Re-encode only a validated primary. On capacity exhaustion leave it untouched.
bool instrument(unsigned mode, GpuRange samples, std::span<const uint32_t> primary,
                std::span<const uint32_t> preamble, size_t max_words,
                std::vector<uint32_t>& output, Batch& batch);

struct Row {
    uint64_t launches = 0, pipelined = 0, ticks = 0, drain = 0, issue = 0;
    std::vector<uint64_t> spans;
};

struct Summary {
    uint64_t ibs = 0, invalid = 0, span = 0, gap = 0, shader = 0, drain = 0;
    uint64_t cache = 0, cche = 0, cache_wait = 0, idle = 0, previous_end = 0;
    bool contiguous = false;
    std::map<Shader, Row> rows;

    void add(const Batch&, std::span<const uint64_t> ticks);
    void print(FILE*, unsigned mode, uint64_t completed, size_t limit);
};

} // namespace piano::a830::detail::timing
