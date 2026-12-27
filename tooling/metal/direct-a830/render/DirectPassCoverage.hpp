// SPDX-License-Identifier: MIT
#pragma once

#include "DirectRenderEngine.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>

namespace piano::a830::render::detail {

// What the draws of a pass really covered, from the GPU's own sample counter, as Turnip's autotuner keeps it.
// The CPU only knows each draw's viewport and scissor. A compositor draws a small quad through a full viewport,
// so by those its passes look like many full layers; that is how Step 82 came to tile WindowServer's.
//
// A pass is known by its shape. The first of a shape is counted while it renders in memory, and the count is read
// when a later one asks: nobody waits for it.
class PassCoverage {
public:
    static constexpr unsigned shapes = 64;
    static constexpr uint32_t refresh = 64;  // passes of a shape between two counts
    static constexpr uint32_t spacing = 32;  // passes of any shape between two counts: a counted pass is a job of its own

    struct Slot { // what an occlusion query writes
        uint64_t begin, result, end, pad;
    };
    struct Answer {
        std::optional<uint64_t> samples_per_draw;
        std::optional<unsigned> count; // render this pass in memory and count into this slot
    };

    // `results` holds one Slot per shape.
    Answer ask(uint64_t shape, uint32_t draws, const RenderBuffer& results)
    {
        std::lock_guard guard(lock_);
        ++clock_;
        Entry* entry = nullptr;
        for (auto& e : entries_) {
            if (e.used && e.shape == shape) {
                entry = &e;
                break;
            }
            if (!e.pending && (!entry || e.used < entry->used))
                entry = &e;
        }
        if (!entry)
            return {};
        if (!entry->used || entry->shape != shape)
            *entry = {.shape = shape};
        entry->used = clock_;
        ++entry->since;
        const auto index = unsigned(entry - entries_.data());
        auto* const slot = reinterpret_cast<Slot*>(results.contents().data()) + index;
        if (entry->pending) {
            const auto end = std::atomic_ref(slot->end).load(std::memory_order_acquire);
            const auto begin = std::atomic_ref(slot->begin).load(std::memory_order_relaxed);
            const auto samples = std::atomic_ref(slot->result).load(std::memory_order_relaxed);
            if (end != unwritten && begin != unwritten && (samples || end == begin)) {
                const auto mean = samples / entry->draws;
                entry->samples = entry->samples ? (*entry->samples + mean) / 2 : mean;
                entry->pending = false;
            } else if (entry->since > 4 * refresh) {
                entry->pending = false; // never submitted
            }
        }
        if (!entry->pending && (!entry->samples || entry->since >= refresh) &&
            (!counted_ || clock_ - counted_ >= spacing)) {
            *slot = {.begin = unwritten, .end = unwritten};
            entry->pending = true;
            entry->draws = draws;
            entry->since = 0;
            counted_ = clock_;
            return {.count = index};
        }
        return {.samples_per_draw = entry->samples};
    }

private:
    static constexpr uint64_t unwritten = ~0ull;
    struct Entry {
        uint64_t shape = 0, used = 0;
        std::optional<uint64_t> samples;
        uint32_t since = 0, draws = 1;
        bool pending = false;
    };
    std::mutex lock_;
    std::array<Entry, shapes> entries_{};
    uint64_t clock_ = 0, counted_ = 0;
};

} // namespace piano::a830::render::detail
