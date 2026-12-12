/* SPDX-License-Identifier: MIT */
#pragma once

#include "pm4.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>

namespace piano::a830::detail {

// lo > hi means the expression has no proof. All arithmetic runs in
// uint64_t on nonnegative 31-bit operands. Check every intermediate,
// including before a right shift, a select or address alignment.
struct StorageBounds {
    uint32_t lo = 1, hi = 0;
    bool known() const { return lo <= hi; }

    static StorageBounds checked(uint64_t low, uint64_t high)
    {
        if (low > high || high > INT32_MAX)
            return {};
        return {uint32_t(low), uint32_t(high)};
    }
};

using InlineViews = std::array<std::span<const std::byte>, PIANO_DIRECT_BINDINGS>;

class StorageIntervals {
    std::array<StorageBounds, PIANO_INTERVAL_TERMS + 1> values_;
    const piano_direct_intervals& graph_;

    static StorageBounds evaluate(const piano_interval_term& t, StorageBounds x, StorageBounds y,
                                  const uint32_t* groups, std::span<const uint32_t> push,
                                  const InlineViews& bytes, std::span<const GpuRange> roots)
    {
        const uint64_t v = t.value;
        switch (t.op) {
        case PIANO_CONSTANT:
            return StorageBounds::checked(v, v);
        case PIANO_LOCAL_ID:
            return StorageBounds::checked(0, v - 1);
        case PIANO_GROUP_ID:
        case PIANO_GROUP_COUNT:
            if (t.aux >= 3 || !groups[t.aux])
                return {};
            if (t.op == PIANO_GROUP_ID)
                return StorageBounds::checked(0, groups[t.aux] * v - 1);
            return StorageBounds::checked(groups[t.aux], groups[t.aux]);
        case PIANO_PUSH_WORD:
            if (v >= PIANO_DIRECT_AIR_BLOB_DWORD || v >= push.size())
                return {};
            return StorageBounds::checked(push[v], push[v]);
        case PIANO_INTERSECT:
            if (!x.known() || !y.known())
                return x.known() ? x : y;
            return {std::max(x.lo, y.lo), std::min(x.hi, y.hi)};
        case PIANO_BELOW:
            if (!x.known() || !x.hi)
                return {};
            return {0, x.hi - 1};
        case PIANO_INLINE_WORD: {
            const unsigned shift = t.value >> 16;
            const unsigned components = (t.value >> 8) & 255, channel = t.value & 255;
            if (!x.known() || x.lo != x.hi || shift >= 32 || t.aux >= bytes.size() ||
                channel >= components)
                return {};
            const uint64_t offset = uint64_t(x.lo) << shift;
            auto src = bytes[t.aux];
            if (src.size() > UINT32_MAX || offset > INT32_MAX || offset + 4 * components > src.size())
                return {};
            uint32_t word;
            std::memcpy(&word, src.data() + offset + 4 * channel, sizeof(word));
            return StorageBounds::checked(word, word);
        }
        case PIANO_CHECKED_WORD: {
            // Checked AIR root stores redirect a failed span to the
            // private sink. Intersect the tile expression with the last
            // possible aligned address on the successful path.
            const uint64_t span = v & 65535, delta = v >> 16;
            if (!x.known() || delta + 4 > span || (delta & 3))
                return {};
            uint64_t last = x.hi;
            if (t.aux < roots.size()) {
                const uint64_t length = roots[t.aux].bytes;
                // No surviving address means there is no store to this
                // root. Keep the old conservative term for unions.
                if (length >= span && x.lo <= length - span)
                    last = std::min(last, length - span);
            }
            return StorageBounds::checked((uint64_t(x.lo) & ~uint64_t(3)) + delta,
                                          (last & ~uint64_t(3)) + delta + 4);
        }
        case PIANO_ACCESS: {
            const unsigned shift = t.aux & 127;
            if (!x.known() || shift >= 32)
                return {};
            const uint64_t mask = (t.aux & 128) ? ~uint64_t(3) : ~uint64_t(0);
            const uint64_t delta = v >> 16, width = v & 65535;
            return StorageBounds::checked(((uint64_t(x.lo) << shift) & mask) + delta,
                                          ((uint64_t(x.hi) << shift) & mask) + delta + width);
        }
        default:
            break;
        }
        if (!x.known() || !y.known())
            return {};
        switch (t.op) {
        case PIANO_ADD:
            return StorageBounds::checked(uint64_t(x.lo) + y.lo, uint64_t(x.hi) + y.hi);
        case PIANO_SUB:
            if (x.lo < y.hi)
                return {};
            return {x.lo - y.hi, x.hi - y.lo};
        case PIANO_MUL:
            return StorageBounds::checked(uint64_t(x.lo) * y.lo, uint64_t(x.hi) * y.hi);
        case PIANO_SHL:
        case PIANO_SHR:
            if (y.lo != y.hi || y.hi >= 32)
                return {};
            if (t.op == PIANO_SHL)
                return StorageBounds::checked(uint64_t(x.lo) << y.lo, uint64_t(x.hi) << y.lo);
            return {x.lo >> y.lo, x.hi >> y.lo};
        case PIANO_MIN:
            return {std::min(x.lo, y.lo), std::min(x.hi, y.hi)};
        case PIANO_MASK:
            if (x.lo == x.hi && y.lo == y.hi)
                return {x.lo & y.lo, x.lo & y.lo};
            return {0, std::min(x.hi, y.hi)};
        case PIANO_OR:
            // x | y lies between max(x,y) and x+y, even for overlapping bits.
            return StorageBounds::checked(std::max(x.lo, y.lo), uint64_t(x.hi) + y.hi);
        case PIANO_MAX:
            return {std::max(x.lo, y.lo), std::max(x.hi, y.hi)};
        case PIANO_UNION:
            return {std::min(x.lo, y.lo), std::max(x.hi, y.hi)};
        default:
            return {};
        }
    }

public:
    StorageIntervals(const piano_direct_intervals& graph, const uint32_t* groups,
                     std::span<const uint32_t> push, const InlineViews& bytes,
                     std::span<const GpuRange> roots = {})
        : graph_(graph)
    {
        if (!groups || !groups[0] || !groups[1] || !groups[2] || graph.count > PIANO_INTERVAL_TERMS)
            return;
        for (unsigned i = 0; i < graph.count; ++i) {
            const auto& t = graph.terms[i];
            if (t.a <= i && t.b <= i)
                values_[i + 1] = evaluate(t, values_[t.a], values_[t.b], groups, push, bytes, roots);
        }
    }

    StorageBounds operator[](unsigned slot) const
    {
        if (slot >= PIANO_DIRECT_BINDINGS)
            return {};
        const unsigned ref = graph_.root[slot];
        return ref <= PIANO_INTERVAL_TERMS ? values_[ref] : StorageBounds{};
    }
};

} // namespace piano::a830::detail
