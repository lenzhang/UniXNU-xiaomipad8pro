// SPDX-License-Identifier: MIT
// What the kernels must have written, worked out on the CPU without running their loops.
#pragma once
#include <cstddef>
#include <cstdint>

namespace answers {

// value -> value * 1664525 + 1013904223, `count` times: the pair (factor, addend) by repeated squaring.
struct Steps {
    uint32_t factor = 1, addend = 0;
};
inline Steps steps(uint32_t count) {
    Steps all, power{1664525u, 1013904223u};
    for (; count; count >>= 1) {
        if (count & 1) all = {all.factor * power.factor, all.addend * power.factor + power.addend};
        power = {power.factor * power.factor, power.addend * power.factor + power.addend};
    }
    return all;
}

// The first wrong word, or `words` when all are right.
inline size_t firstWrongTurns(const uint32_t *got, size_t words, uint32_t count) {
    const Steps s = steps(count);
    for (size_t at = 0; at < words; ++at)
        if (got[at] != uint32_t(at) * s.factor + s.addend) return at;
    return words;
}

// `dispatches` dispatches of 64 words each went round `slots` slots.
inline size_t firstWrongTouch(const uint32_t *got, size_t slots, uint64_t dispatches) {
    for (size_t at = 0; at < slots * 64; ++at)
        if (got[at] != uint32_t(dispatches / slots + (at / 64 < dispatches % slots))) return at;
    return slots * 64;
}

inline size_t firstWrongMark(const uint32_t *got, size_t words, uint32_t seed) {
    for (size_t at = 0; at < words; ++at)
        if (got[at] != (seed ^ uint32_t(at))) return at;
    return words;
}

}  // namespace answers
