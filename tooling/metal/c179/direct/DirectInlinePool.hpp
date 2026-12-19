/* SPDX-License-Identifier: MIT */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

// Ranges of standing slabs, for the copies an encoder makes from the caller's bytes.
//
// Metal's setBytes:... copies at the call and the copy lives until the command buffer that encoded it completes. A fresh
// buffer object for each copy was the expensive way to keep that contract on the Direct device: one kernel buffer object per
// copy, made with four kernel calls on the encoding thread (BoAlloc, BoMap, BoCpuMap and the CPU map) and released with
// three on the worker at completion. The pool keeps a few large slabs and hands out aligned ranges of them. A range is
// returned when its last view is destroyed, which the owner arranges to be after the GPU work that reads it retires.
//
// The pool knows nothing of buffers, the device or the GPU: the owner supplies each slab (its CPU mapping and size) and
// keeps its storage alive for as long as the slab object lives. All members may be called from any thread.
struct DirectInlineSlab {
    std::byte* bytes = nullptr;          // the slab's CPU mapping, at least `size` bytes
    uint64_t size = 0;                   // bytes a range can cover; a caller rounds them down to its alignment
    std::map<uint64_t, uint64_t> free;   // free ranges by offset, maximal and disjoint
    uint64_t freeBytes = 0;
    size_t live = 0;                     // ranges taken and not yet returned

    // A whole slab is one free range.
    void offer()
    {
        free.clear();
        free.emplace(0, size);
        freeBytes = size;
        live = 0;
    }
};

struct DirectInlineRange {
    std::shared_ptr<DirectInlineSlab> slab;
    uint64_t offset = 0;
    uint64_t bytes = 0;                  // the extent: the request rounded up to the alignment

    std::byte* at() const noexcept { return slab->bytes + offset; }
};

class DirectInlinePool {
public:
    struct Limits {
        uint64_t alignment = 64;         // of every range's offset and extent
        uint64_t maxBytes = 64u << 10;   // a larger copy is not the pool's
        size_t maxSlabs = 16;            // standing slabs at most
        size_t idleSlabs = 2;            // empty slabs kept for what comes next
    };
    // Returns a new whole slab, or nothing when one could not be made. Called with the pool's lock held.
    using MakeSlab = std::function<std::shared_ptr<DirectInlineSlab>()>;

    explicit DirectInlinePool(Limits limits) : limits_(limits) {}
    DirectInlinePool(const DirectInlinePool&) = delete;
    DirectInlinePool& operator=(const DirectInlinePool&) = delete;

    // A range of at least `bytes` from a slab with room, else from a new slab. Nothing when the copy is empty or larger
    // than maxBytes, every slab is taken and there are maxSlabs of them, or the new slab was not made.
    std::optional<DirectInlineRange> take(uint64_t bytes, const MakeSlab& makeSlab)
    {
        if (!bytes || bytes > limits_.maxBytes)
            return {};
        const uint64_t extent = (bytes + limits_.alignment - 1) & ~(limits_.alignment - 1);
        std::shared_ptr<DirectInlineSlab> spare;   // a new slab that does not serve goes after the unlock
        std::lock_guard lock(mutex_);
        for (const auto& slab : slabs_) {
            if (auto range = carve(slab, extent))
                return range;
        }
        if (slabs_.size() >= limits_.maxSlabs)
            return {};
        spare = makeSlab();
        if (!spare || spare->size < extent || spare->freeBytes < extent || spare->live)
            return {};
        if (auto range = carve(spare, extent)) {
            slabs_.push_back(std::move(spare));
            return range;
        }
        return {};
    }

    // Returns a range. When its slab is empty by that and more than idleSlabs slabs are, the pool forgets the slab: its
    // storage goes with the caller's last reference to it, and nothing references an empty slab for long.
    void release(const DirectInlineRange& range)
    {
        if (!range.slab)
            return;
        auto& slab = *range.slab;
        std::lock_guard lock(mutex_);
        auto next = slab.free.lower_bound(range.offset);
        uint64_t begin = range.offset, end = range.offset + range.bytes;
        if (next != slab.free.begin()) {
            const auto previous = std::prev(next);
            if (previous->first + previous->second == begin) {
                begin = previous->first;
                slab.free.erase(previous);
            }
        }
        if (next != slab.free.end() && next->first == end) {
            end = next->first + next->second;
            slab.free.erase(next);
        }
        slab.free.emplace(begin, end - begin);
        slab.freeBytes += range.bytes;
        if (--slab.live)
            return;
        const size_t idle = size_t(std::ranges::count_if(slabs_, [](const auto& entry) { return !entry->live; }));
        if (idle <= limits_.idleSlabs)
            return;
        std::erase_if(slabs_, [&](const auto& entry) { return entry.get() == &slab; });
    }

    struct Count {
        size_t slabs = 0, idle = 0;
        uint64_t liveBytes = 0;
    };
    Count count() const
    {
        std::lock_guard lock(mutex_);
        Count result;
        for (const auto& slab : slabs_) {
            ++result.slabs;
            result.idle += !slab->live;
            result.liveBytes += slab->size - slab->freeBytes;
        }
        return result;
    }

private:
    // First fit, from the lowest free address. Every free range starts aligned (the slab starts at zero and each extent is
    // a multiple of the alignment), so the padding is zero in practice.
    std::optional<DirectInlineRange> carve(const std::shared_ptr<DirectInlineSlab>& slab, uint64_t extent) const
    {
        if (slab->freeBytes < extent)
            return {};
        for (auto it = slab->free.begin(); it != slab->free.end(); ++it) {
            const uint64_t end = it->first + it->second;
            const uint64_t start = (it->first + limits_.alignment - 1) & ~(limits_.alignment - 1);
            if (start > end || extent > end - start)
                continue;
            const uint64_t pad = start - it->first, rest = end - start - extent;
            slab->free.erase(it);
            if (pad)
                slab->free.emplace(start - pad, pad);
            if (rest)
                slab->free.emplace(start + extent, rest);
            slab->freeBytes -= extent;
            ++slab->live;
            return DirectInlineRange{slab, start, extent};
        }
        return {};
    }

    const Limits limits_;
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<DirectInlineSlab>> slabs_;
};
