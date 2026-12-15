/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectTextureDescriptors.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace piano::a830::tex {

enum class SlotKind : uint8_t { sampled, storage, sampler, buffer };

struct TableUse {
    uint64_t root, begin, end; // Allocation token and half-open byte interval.
    bool write;

    bool operator==(const TableUse&) const = default;
};

struct Slot {
    uint32_t index; // Compiler heap_index after expanding pairs and arrays.
    SlotKind kind;
    TextureDescriptor words;
    uint64_t root, begin, end; // Shorthand for one memory interval.
    std::span<const TableUse> ranges{}; // Exact intents, including flags and auxiliary storage.
};

// The caller passes only the logical extent to materialize and keeps any sentinel outside it.
inline std::size_t binding_table_extent(std::span<const Slot> slots)
{
    uint64_t extent = 0;
    for (const Slot& slot : slots)
        extent = std::max(extent, uint64_t{slot.index} + 1);
    if (extent > std::numeric_limits<std::size_t>::max() / sizeof(TextureDescriptor))
        throw std::length_error("descriptor table extent is too large");
    return static_cast<std::size_t>(extent);
}

// Replace the entire root. The caller owns the backing and any prior snapshot.
// Keep per-binding provenance with the input ranges when recording stage, data, flag,
// or sampler border storage uses. This flat list folds only exact alias records.
inline void materialize(std::span<TextureDescriptor> dst, std::span<const Slot> slots,
                        std::vector<TableUse>& uses)
{
    std::map<uint32_t, const Slot*> bindings;
    std::vector<TableUse> next_uses;
    const auto add_use = [&](const TableUse& use) {
        if (use.begin >= use.end)
            throw std::invalid_argument("descriptor memory interval is empty or reversed");
        next_uses.push_back(use);
    };

    for (const Slot& slot : slots) {
        if (slot.index >= dst.size())
            throw std::invalid_argument("descriptor index exceeds table capacity");
        if (slot.kind > SlotKind::buffer)
            throw std::invalid_argument("invalid descriptor slot kind");

        const auto [entry, inserted] = bindings.try_emplace(slot.index, &slot);
        if (!inserted) {
            const Slot& first = *entry->second;
            if (first.kind != slot.kind || first.words != slot.words ||
                !std::ranges::equal(first.ranges, slot.ranges) ||
                (slot.ranges.empty() && std::tie(first.root, first.begin, first.end) !=
                                        std::tie(slot.root, slot.begin, slot.end)))
                throw std::invalid_argument("conflicting descriptors at one heap index");
            continue;
        }

        if (!slot.ranges.empty()) {
            for (const TableUse& use : slot.ranges)
                add_use(use);
        } else if (slot.kind == SlotKind::sampler) {
            if (slot.root || slot.begin || slot.end)
                throw std::invalid_argument("sampler backing requires explicit ranges");
        } else {
            add_use({slot.root, slot.begin, slot.end, false});
            if (slot.kind == SlotKind::storage || slot.kind == SlotKind::buffer)
                add_use({slot.root, slot.begin, slot.end, true});
        }
    }

    std::ranges::sort(next_uses, {}, [](const TableUse& use) {
        return std::tuple{use.root, use.write, use.begin, use.end};
    });
    next_uses.erase(std::ranges::unique(next_uses).begin(), next_uses.end());

    // Validation and allocations are complete before either output changes.
    std::size_t next_index = 0;
    for (const auto& [index, slot] : bindings) {
        std::ranges::fill(dst.subspan(next_index, index - next_index), TextureDescriptor{});
        TextureDescriptor words = slot->words;
        if (slot->kind == SlotKind::sampler)
            std::fill(words.begin() + SamplerDescriptor{}.size(), words.end(), 0u);
        dst[index] = words;
        next_index = std::size_t{index} + 1;
    }
    std::ranges::fill(dst.subspan(next_index), TextureDescriptor{});
    uses.swap(next_uses);
}

} // namespace piano::a830::tex
