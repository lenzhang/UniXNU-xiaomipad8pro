/* SPDX-License-Identifier: MIT */
// A bump allocator with one release, and the process pool its chunks come from.
//
// Two kinds of recording use it: a command buffer's recorded calls (DirectCommandArena.hpp) and a
// render encoder's bindings and draws (PassArena, DirectRenderEngine.hpp). Objects are trivially
// destructible unless make() registers their destructor; everything goes with the arena (Mesa's
// vk_cmd_queue records into a linear context and frees it whole, vk_cmd_queue_gen.py:174-196, 409,
// 422-437).
//
// Chunks: the first is as large as the last arena of its kind used, the next ones double; every
// size is a power of two, so a recording a little larger than the last one still fits the chunk it
// returned. Released chunks are kept for reuse while the kept bytes stay within the peak of chunk
// bytes ever in use at once, so the pool is bounded by the workload itself; a larger chunk evicts
// smaller kept ones to stay within it, since a request is served only by a chunk at least its size.
#pragma once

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

namespace piano::a830::render {

class BumpArena {
public:
    struct Stats {
        size_t chunks = 0, bytes = 0, used = 0;
    };
    // Process totals of one kind of arena: arenas released, chunks they took, chunks that came from
    // malloc rather than the pool (the recording's heap allocations), bytes used.
    struct Totals {
        uint64_t arenas = 0, chunks = 0, mallocs = 0, used_bytes = 0;
    };
    // What a kind of arena shares: its totals, and what its last arena used, the first chunk size
    // of the next one. Kinds differ in size by orders of magnitude and must not size each other.
    struct Kind {
        std::atomic<size_t> last_use{0};
        std::atomic<uint64_t> arenas{0}, chunks{0}, mallocs{0}, used_bytes{0};
        Totals totals() const
        {
            return {arenas.load(std::memory_order_relaxed), chunks.load(std::memory_order_relaxed),
                    mallocs.load(std::memory_order_relaxed), used_bytes.load(std::memory_order_relaxed)};
        }
    };

    explicit BumpArena(Kind& kind) noexcept : kind_(&kind) {}
    BumpArena(BumpArena&& other) noexcept
        : kind_(other.kind_), chunk_(std::exchange(other.chunk_, nullptr)),
          destructors_(std::exchange(other.destructors_, nullptr)) {}
    BumpArena& operator=(BumpArena&& other) noexcept
    {
        if (this != &other) {
            release();
            kind_ = other.kind_;
            chunk_ = std::exchange(other.chunk_, nullptr);
            destructors_ = std::exchange(other.destructors_, nullptr);
        }
        return *this;
    }
    ~BumpArena() { release(); }

    void* allocate(size_t bytes, size_t align)
    {
        if (chunk_) {
            if (void* p = take(chunk_, bytes, align))
                return p;
        }
        const size_t need = bytes + align;
        const size_t size = chunk_ ? chunk_->size * 2
                                   : std::max(kind_->last_use.load(std::memory_order_relaxed), size_t(512));
        bool fresh = false;
        Chunk* chunk = Pool::instance().get(std::bit_ceil(std::max(size, need)), fresh);
        kind_->chunks.fetch_add(1, std::memory_order_relaxed);
        if (fresh)
            kind_->mallocs.fetch_add(1, std::memory_order_relaxed);
        chunk->previous = chunk_;
        chunk_ = chunk;
        return take(chunk, bytes, align);   // fits: `need` covers any padding
    }

    // An object of type T, constructed in place; its destructor runs when the arena goes.
    template<class T, class... Args>
    T* make(Args&&... args)
    {
        // The destructor's node first: once T exists, nothing can fail before it is registered.
        Destructor* node = nullptr;
        if constexpr (!std::is_trivially_destructible_v<T>)
            node = static_cast<Destructor*>(allocate(sizeof(Destructor), alignof(Destructor)));
        T* object = new (allocate(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
        if (node)
            on_destroy(node, object, [](void* p) { static_cast<T*>(p)->~T(); });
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
            on_destroy(static_cast<Destructor*>(allocate(sizeof(Destructor), alignof(Destructor))), array,
                       [](void* p) {
                           auto* a = static_cast<Array*>(p);
                           for (size_t i = a->count; i-- > 0;)
                               a->items[i].~T();
                       });
        }
        return items;
    }

    Stats stats() const
    {
        Stats s;
        for (const Chunk* chunk = chunk_; chunk; chunk = chunk->previous) {
            ++s.chunks;
            s.bytes += chunk->size;
            s.used += chunk->used;
        }
        return s;
    }

    // Chunks kept for reuse and the bound on them (host tests read both).
    static std::pair<size_t, size_t> pool_bytes() { return Pool::instance().bytes(); }

    // One block of the pool on its own, for an object that lives and dies as often as an arena but
    // outlives it. `fresh` reports a malloc.
    static void* take_block(size_t bytes, bool& fresh)
    {
        return Pool::instance().get(std::bit_ceil(bytes), fresh)->data();
    }
    static void return_block(void* block) noexcept
    {
        if (block)
            Pool::instance().put(reinterpret_cast<Chunk*>(static_cast<std::byte*>(block) - sizeof(Chunk)));
    }
    static constexpr size_t block_alignment = 16;   // malloc's, kept past the chunk header

protected:
    // Runs the registered destructors, newest first. A derived arena calls it before it releases
    // what its objects still name.
    void destroy_objects() noexcept
    {
        for (Destructor* d = std::exchange(destructors_, nullptr); d; d = d->next)
            d->destroy(d->object);
    }

private:
    struct alignas(block_alignment) Chunk {
        Chunk* previous;   // in an arena: the chunk before it; in the pool: the next kept one
        size_t size;       // usable bytes after the header, a power of two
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

        Chunk* get(size_t size, bool& fresh)
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                // The smallest kept size that fits, the most recently returned chunk of it: arenas
                // of very different sizes share the pool, and a small one must not take the large
                // chunk the next command buffer needs.
                if (const uint64_t fits = classes_ & ~(uint64_t(size) - 1)) {
                    Chunk* chunk = pop(unsigned(std::countr_zero(fits)));
                    grow_live(chunk->size);
                    DIRECT_ARENA_UNPOISON(chunk->data(), chunk->size);
                    chunk->used = 0;
                    chunk->previous = nullptr;
                    fresh = false;
                    return chunk;
                }
                grow_live(size);
            }
            fresh = true;
            void* memory = std::malloc(sizeof(Chunk) + size);
            if (!memory) {
                std::lock_guard<std::mutex> lock(mutex_);
                live_ -= size;
                throw std::bad_alloc();
            }
            return new (memory) Chunk{nullptr, size, 0};
        }

        void put(Chunk* chunk) noexcept
        {
            std::lock_guard<std::mutex> lock(mutex_);
            live_ -= chunk->size;
            // Smaller kept chunks give way: a recording that outgrew them would otherwise get a
            // fresh chunk from malloc every time while they hold the budget.
            while (kept_ + chunk->size > peak_ && classes_ && (classes_ & (~classes_ + 1)) < chunk->size) {
                Chunk* evicted = pop(unsigned(std::countr_zero(classes_)));
                DIRECT_ARENA_UNPOISON(evicted->data(), evicted->size);
                std::free(evicted);
            }
            if (kept_ + chunk->size > peak_) {
                std::free(chunk);
                return;
            }
            kept_ += chunk->size;
            DIRECT_ARENA_POISON(chunk->data(), chunk->size);
            const unsigned size_class = unsigned(std::countr_zero(chunk->size));
            chunk->previous = free_[size_class];
            free_[size_class] = chunk;
            classes_ |= uint64_t(chunk->size);
        }

        std::pair<size_t, size_t> bytes()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return {kept_, peak_};
        }

    private:
        Chunk* pop(unsigned size_class)
        {
            Chunk* chunk = free_[size_class];
            free_[size_class] = chunk->previous;
            if (!free_[size_class])
                classes_ &= ~uint64_t(chunk->size);
            kept_ -= chunk->size;
            return chunk;
        }
        void grow_live(size_t size)
        {
            live_ += size;
            peak_ = std::max(peak_, live_);
        }

        std::mutex mutex_;
        std::array<Chunk*, 64> free_{};   // kept chunks by log2 of their size, newest first
        uint64_t classes_ = 0;            // the sizes free_ holds, as their own bit
        size_t kept_ = 0, live_ = 0, peak_ = 0;
    };

    struct Destructor {
        Destructor* next;
        void* object;
        void (*destroy)(void*);
    };

    void release() noexcept
    {
        destroy_objects();
        if (!chunk_)
            return;
        size_t used = 0;
        for (Chunk* chunk = std::exchange(chunk_, nullptr); chunk;) {
            Chunk* previous = chunk->previous;
            used += chunk->used;
            Pool::instance().put(chunk);
            chunk = previous;
        }
        kind_->last_use.store(used, std::memory_order_relaxed);
        kind_->arenas.fetch_add(1, std::memory_order_relaxed);
        kind_->used_bytes.fetch_add(used, std::memory_order_relaxed);
    }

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

    void on_destroy(Destructor* node, void* object, void (*destroy)(void*))
    {
        *node = {destructors_, object, destroy};   // newest first: destroyed in reverse order
        destructors_ = node;
    }

    Kind* kind_;
    Chunk* chunk_ = nullptr;
    Destructor* destructors_ = nullptr;
};

} // namespace piano::a830::render
