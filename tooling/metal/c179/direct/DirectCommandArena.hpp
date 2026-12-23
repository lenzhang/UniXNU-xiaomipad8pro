/* SPDX-License-Identifier: MIT */
// One command buffer's recorded commands: a bump allocator released when the buffer retires.
//
// A render encoder records each Metal call as a typed entry here (DirectRender.inc) instead of a
// copied block in an array: one allocation per chunk instead of one per command, and one
// release at retirement instead of a block dispose per command (Mesa's vk_cmd_queue records
// into a linear context and frees it whole, vk_cmd_queue_gen.py:174-196, 409, 422-437).
// Entries are trivially destructible unless they register a destructor (make()). The objects
// an entry names are retained once by hold() and released when the arena is destroyed: no
// entry outlives them, retained command buffer or not.
//
// Chunks: the first is as large as the last arena of this process used (the previous frame's
// recording, whole), the next ones double; every size is rounded up to a power of two, so a
// recording a little larger than the last one still fits the chunk it returned. Released chunks
// are kept for reuse while the kept bytes stay within the peak of chunk bytes ever in use at
// once, so the pool is bounded by the workload itself; a larger chunk evicts smaller kept ones
// to stay within it, since a request is served only by a chunk at least its size.
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define DIRECT_ARENA_POISON(p, n) __asan_poison_memory_region((p), (n))
#define DIRECT_ARENA_UNPOISON(p, n) __asan_unpoison_memory_region((p), (n))
#endif
#endif
#ifndef DIRECT_ARENA_POISON
#define DIRECT_ARENA_POISON(p, n) ((void)(p), (void)(n))
#define DIRECT_ARENA_UNPOISON(p, n) ((void)(p), (void)(n))
#endif

namespace piano::direct {

class DirectCommandArena {
public:
    struct Stats {
        size_t chunks = 0, bytes = 0, used = 0, held = 0;
    };
    // Process totals (the frontend's 10 s effect line): arenas released, chunks they took, chunks
    // that came from malloc rather than the pool (the recording's heap allocations), bytes used.
    struct Totals {
        uint64_t arenas = 0, chunks = 0, mallocs = 0, used_bytes = 0;
    };

    DirectCommandArena() = default;
    DirectCommandArena(const DirectCommandArena&) = delete;
    DirectCommandArena& operator=(const DirectCommandArena&) = delete;

    ~DirectCommandArena()
    {
        for (Destructor* d = destructors_; d; d = d->next)
            d->destroy(d->object);
        for (CFTypeRef object : held_)
            CFRelease(object);
        size_t used = 0;
        for (Chunk* chunk = chunk_; chunk;) {
            Chunk* previous = chunk->previous;
            used += chunk->used;
            Pool::instance().put(chunk);
            chunk = previous;
        }
        last_use().store(used, std::memory_order_relaxed);
        auto& t = counters();
        t.arenas.fetch_add(1, std::memory_order_relaxed);
        t.used_bytes.fetch_add(used, std::memory_order_relaxed);
    }

    void* allocate(size_t bytes, size_t align)
    {
        if (chunk_) {
            if (void* p = take(chunk_, bytes, align))
                return p;
        }
        const size_t need = bytes + align;
        size_t size = chunk_ ? chunk_->size * 2 : std::max(last_use().load(std::memory_order_relaxed), size_t(512));
        size = std::bit_ceil(std::max(size, need));
        Chunk* chunk = Pool::instance().get(size);
        chunk->previous = chunk_;
        chunk_ = chunk;
        return take(chunk, bytes, align);   // fits: `need` covers any padding
    }

    // An entry of type T, constructed in place; its destructor runs when the arena goes.
    template<class T, class... Args>
    T* make(Args&&... args)
    {
        void* memory = allocate(sizeof(T), alignof(T));
        T* object = new (memory) T(std::forward<Args>(args)...);
        if constexpr (!std::is_trivially_destructible_v<T>)
            on_destroy(object, [](void* p) { static_cast<T*>(p)->~T(); });
        return object;
    }

    // An array of `count` T, default-constructed; destroyed with the arena.
    template<class T>
    T* make_array(size_t count)
    {
        T* items = static_cast<T*>(allocate(sizeof(T) * std::max<size_t>(count, 1), alignof(T)));
        for (size_t i = 0; i < count; ++i)
            new (items + i) T();
        if constexpr (!std::is_trivially_destructible_v<T>) {
            struct Array {
                T* items;
                size_t count;
            };
            auto* array = static_cast<Array*>(allocate(sizeof(Array), alignof(Array)));
            *array = {items, count};
            on_destroy(array, [](void* p) {
                auto* a = static_cast<Array*>(p);
                for (size_t i = a->count; i-- > 0;)
                    a->items[i].~T();
            });
        }
        return items;
    }

    // Keeps `object` alive until the arena is destroyed. Each object is retained once while it
    // stays in the recent-object cache; a repeat after eviction retains it again (and releases
    // it again), never fewer times.
    void hold(CFTypeRef object)
    {
        if (!object)
            return;
        auto& slot = recent_[(reinterpret_cast<uintptr_t>(object) >> 4) & (recent_.size() - 1)];
        if (slot == object)
            return;
        CFRetain(object);
        held_.push_back(object);
        slot = object;
    }

    Stats stats() const
    {
        Stats s{.held = held_.size()};
        for (const Chunk* chunk = chunk_; chunk; chunk = chunk->previous) {
            ++s.chunks;
            s.bytes += chunk->size;
            s.used += chunk->used;
        }
        return s;
    }

    // What the last destroyed arena used: the first chunk size of the next one.
    static std::atomic<size_t>& last_use()
    {
        [[clang::no_destroy]] static std::atomic<size_t> value{0};
        return value;
    }

    // Chunks kept for reuse and the bound on them (host tests read both).
    static std::pair<size_t, size_t> pool_bytes() { return Pool::instance().bytes(); }

    static Totals totals()
    {
        const auto& t = counters();
        return {t.arenas.load(std::memory_order_relaxed), t.chunks.load(std::memory_order_relaxed),
                t.mallocs.load(std::memory_order_relaxed), t.used_bytes.load(std::memory_order_relaxed)};
    }

private:
    struct Counters {
        std::atomic<uint64_t> arenas{0}, chunks{0}, mallocs{0}, used_bytes{0};
    };
    static Counters& counters()
    {
        [[clang::no_destroy]] static Counters value;
        return value;
    }

    struct Chunk {
        Chunk* previous;
        size_t size;   // usable bytes after the header
        size_t used;
        std::byte* data() { return reinterpret_cast<std::byte*>(this + 1); }
    };

    class Pool {
    public:
        static Pool& instance()
        {
            [[clang::no_destroy]] static Pool pool;
            return pool;
        }

        Chunk* get(size_t size)
        {
            counters().chunks.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                // Most recent first: the best-sized chunk is usually the one just returned.
                for (size_t i = free_.size(); i-- > 0;) {
                    if (free_[i]->size >= size) {
                        Chunk* chunk = free_[i];
                        free_.erase(free_.begin() + ptrdiff_t(i));
                        kept_ -= chunk->size;
                        live_ += chunk->size;
                        DIRECT_ARENA_UNPOISON(chunk->data(), chunk->size);
                        chunk->used = 0;
                        return chunk;
                    }
                }
                live_ += size;
                peak_ = std::max(peak_, live_);
            }
            counters().mallocs.fetch_add(1, std::memory_order_relaxed);
            void* memory = std::malloc(sizeof(Chunk) + size);
            if (!memory) {
                std::lock_guard<std::mutex> lock(mutex_);
                live_ -= size;
                throw std::bad_alloc();
            }
            return new (memory) Chunk{nullptr, size, 0};
        }

        void put(Chunk* chunk)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            live_ -= chunk->size;
            // Smaller kept chunks give way: a recording that outgrew them would otherwise get a
            // fresh chunk from malloc every time while they hold the budget.
            while (kept_ + chunk->size > peak_) {
                auto smallest = std::min_element(free_.begin(), free_.end(),
                                                 [](const Chunk* a, const Chunk* b) { return a->size < b->size; });
                if (smallest == free_.end() || (*smallest)->size >= chunk->size)
                    break;
                Chunk* evicted = *smallest;
                free_.erase(smallest);
                kept_ -= evicted->size;
                DIRECT_ARENA_UNPOISON(evicted->data(), evicted->size);
                std::free(evicted);
            }
            if (kept_ + chunk->size <= peak_) {
                kept_ += chunk->size;
                DIRECT_ARENA_POISON(chunk->data(), chunk->size);
                free_.push_back(chunk);
                return;
            }
            std::free(chunk);
        }

        std::pair<size_t, size_t> bytes()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return {kept_, peak_};
        }

    private:
        std::mutex mutex_;
        std::vector<Chunk*> free_;
        size_t kept_ = 0, live_ = 0, peak_ = 0;
    };

    struct Destructor {
        Destructor* next;
        void* object;
        void (*destroy)(void*);
    };

    // `bytes` at the next address of `chunk` aligned to `align` (a power of two), or null if they do not fit.
    static void* take(Chunk* chunk, size_t bytes, size_t align)
    {
        const uintptr_t base = reinterpret_cast<uintptr_t>(chunk->data());
        const size_t at = ((base + chunk->used + align - 1) & ~uintptr_t(align - 1)) - base;
        if (at + bytes > chunk->size)
            return nullptr;
        chunk->used = at + bytes;
        return chunk->data() + at;
    }

    void on_destroy(void* object, void (*destroy)(void*))
    {
        auto* d = static_cast<Destructor*>(allocate(sizeof(Destructor), alignof(Destructor)));
        *d = {destructors_, object, destroy};   // newest first: destroyed in reverse order
        destructors_ = d;
    }

    Chunk* chunk_ = nullptr;
    Destructor* destructors_ = nullptr;
    std::array<CFTypeRef, 64> recent_{};
    std::vector<CFTypeRef> held_;
};

} // namespace piano::direct
