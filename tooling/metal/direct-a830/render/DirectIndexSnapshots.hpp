/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectRenderEngine.hpp"

#include <dispatch/dispatch.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <mutex>
#include <new>

namespace piano::a830::render {

class IndexSnapshotPool : public std::enable_shared_from_this<IndexSnapshotPool> {
public:
    static constexpr size_t min_block = 64 * 1024;
    static constexpr size_t max_block = 4 * 1024 * 1024;

    explicit IndexSnapshotPool(size_t capacity = 16 * 1024 * 1024, bool defer_releases = false)
        : capacity_(capacity), defer_releases_(defer_releases) { idle_.reserve(capacity / min_block); }

    struct Block {
        RenderBuffer buffer;
        bool pooled;
        bool allocated;
    };

    template<class Allocate>
    Block acquire(size_t size, Allocate&& allocate)
    {
        bool pooled;
        {
            std::lock_guard lock(mutex_);
            auto best = idle_.end();
            for (auto it = idle_.begin(); it != idle_.end(); ++it) {
                if (it->size() >= size && (best == idle_.end() || it->size() < best->size()))
                    best = it;
            }
            if (best != idle_.end()) {
                auto buffer = std::move(*best);
                if (best != idle_.end() - 1)
                    *best = std::move(idle_.back());
                idle_.pop_back();
                return {std::move(buffer), true, false};
            }
            pooled = size >= min_block && size <= max_block && size <= capacity_ - reserved_;
            if (pooled)
                reserved_ += size;
            else
                ++fallbacks_;
        }
        try {
            auto buffer = allocate(size);
            if (pooled) {
                std::lock_guard lock(mutex_);
                high_water_ = std::max(high_water_, reserved_);
            }
            return {std::move(buffer), pooled, true};
        } catch (...) {
            if (pooled) {
                std::lock_guard lock(mutex_);
                reserved_ -= size;
            }
            throw;
        }
    }

    void recycle(std::vector<Block> blocks) noexcept
    {
        size_t spill_bytes = 0;
        {
            std::lock_guard lock(mutex_);
            for (auto& block : blocks) {
                if (block.pooled)
                    idle_.push_back(std::move(block.buffer));
                else
                    spill_bytes = std::min(max_block, spill_bytes + std::min(max_block, size_t(block.buffer.size())));
            }
        }
        // Release spill BOs together. Bound deferred memory and release
        // immediately under sustained pressure, outside the pool lock.
        if (!defer_releases_ || !spill_bytes || spill_bytes >= max_block ||
            releasing_.exchange(true, std::memory_order_acq_rel))
            return;
        auto* spill = new (std::nothrow) Spill{shared_from_this(), std::move(blocks)};
        if (!spill) {
            releasing_.store(false, std::memory_order_release);
            return;
        }
        dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), spill, [](void* work) {
            std::unique_ptr<Spill> pending(static_cast<Spill*>(work));
            pending->blocks.clear();
            pending->pool->releasing_.store(false, std::memory_order_release);
        });
    }

    struct Stats { size_t high_water_bytes, fallbacks; };
    Stats stats() const
    {
        std::lock_guard lock(mutex_);
        return {high_water_, fallbacks_};
    }

private:
    struct Spill {
        std::shared_ptr<IndexSnapshotPool> pool;
        std::vector<Block> blocks;
    };
    const size_t capacity_;
    const bool defer_releases_;
    std::atomic<bool> releasing_{false};
    mutable std::mutex mutex_;
    std::vector<RenderBuffer> idle_;
    size_t reserved_ = 0, high_water_ = 0, fallbacks_ = 0;
};

// One arena per Metal command buffer. A full block stays put because an
// earlier encoder may have already submitted commands that name its IOVA.
// The shared lease is also carried by RenderCommands independently of the
// Metal object, including queued, unretired and quarantined submissions.
class IndexSnapshots : public std::enable_shared_from_this<IndexSnapshots> {
public:
    static constexpr size_t alignment = 64;

    explicit IndexSnapshots(std::shared_ptr<IndexSnapshotPool> pool) : pool_(std::move(pool)) {}
    ~IndexSnapshots() { pool_->recycle(std::move(blocks_)); }

    static size_t add_hint(size_t hint, size_t bytes)
    {
        constexpr size_t cap = IndexSnapshotPool::max_block;
        return bytes > cap ? std::max(hint, IndexSnapshotPool::min_block) : std::min(cap, hint + aligned(bytes));
    }

    struct Snapshot { BufferView view; uint32_t max_index; };
    struct Stats { size_t bytes, allocations, spills; };
    Stats stats() const
    {
        return {bytes_, size_t(std::ranges::count(blocks_, true, &IndexSnapshotPool::Block::allocated)),
                size_t(std::ranges::count(blocks_, false, &IndexSnapshotPool::Block::pooled))};
    }

    template<class Allocate>
    Snapshot copy(std::span<const std::byte> source, vfd::IndexType type, bool restart,
                  size_t hint, Allocate&& allocate)
    {
        const auto size = source.size();
        const size_t element = type == vfd::IndexType::UInt16 ? 2 : 4;
        if (!size || size % element)
            throw std::invalid_argument("unaligned Direct index snapshot");
        auto offset = aligned(cursor_);
        if (blocks_.empty() || offset > blocks_.back().buffer.size() ||
            size > blocks_.back().buffer.size() - offset) {
            size_t capacity = size;
            if (size <= IndexSnapshotPool::max_block)
                capacity = std::bit_ceil(std::max({size, next_capacity_,
                                                  std::min(hint, IndexSnapshotPool::max_block)}));
            if (blocks_.size() == blocks_.capacity())
                blocks_.reserve(std::max(size_t(1), blocks_.size() * 2));
            try {
                blocks_.push_back(pool_->acquire(capacity, allocate));
            } catch (const std::exception&) {
                if (capacity == size)
                    throw;
                // The growth hint is optional under aperture/BO pressure.
                // This block can still be safely held until retirement.
                blocks_.push_back(pool_->acquire(size, allocate));
            }
            if (size <= IndexSnapshotPool::max_block)
                next_capacity_ = std::min(capacity, IndexSnapshotPool::max_block / 2) * 2;
            offset = 0;
        }
        auto view = blocks_.back().buffer.suballocate(offset, size, shared_from_this());
        auto bytes = view.contents();
        std::memcpy(bytes.data(), source.data(), size);
        const uint32_t sentinel = element == 2 ? 0xffffu : 0xffffffffu;
        uint32_t max = 0;
        for (size_t i = 0; i < size; i += element) {
            uint32_t index = 0;
            std::memcpy(&index, bytes.data() + i, element);
            if (!restart || index != sentinel)
                max = std::max(max, index);
        }
        cursor_ = offset + size;
        bytes_ += size;
        return {{std::move(view), 0, size}, max};
    }

private:
    static size_t aligned(size_t bytes) { return (bytes + alignment - 1) & ~(alignment - 1); }

    std::shared_ptr<IndexSnapshotPool> pool_;
    std::vector<IndexSnapshotPool::Block> blocks_;
    size_t cursor_ = 0, next_capacity_ = IndexSnapshotPool::min_block, bytes_ = 0;
};

} // namespace piano::a830::render
