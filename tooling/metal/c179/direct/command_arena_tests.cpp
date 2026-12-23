/* SPDX-License-Identifier: MIT */
// The render encoder's recording arena (DirectCommandArena.hpp): plain C++ and CoreFoundation, no device.
// test-bundle-host.sh builds and runs it, plain and with PIANO_BUNDLE_SANITIZE (under ASan the pool poisons the
// chunks it keeps, so a read through a released entry faults; under TSan the pool runs under several threads).
#include "DirectCommandArena.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

namespace {

using piano::direct::DirectCommandArena;

int failures = 0;
void check(bool ok, const char* what, long line)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL line %ld: %s\n", line, what);
        ++failures;
    }
}
#define CHECK(x) check((x), #x, __LINE__)

struct Entry {
    Entry* next;
    uint32_t value;
};

// Entries stay where they were written, in order, while later ones fill new chunks.
void test_order_and_alignment()
{
    DirectCommandArena arena;
    Entry* first = nullptr;
    Entry* last = nullptr;
    std::mt19937 random(7);
    std::vector<std::pair<std::byte*, size_t>> blobs;
    for (uint32_t i = 0; i < 20000; ++i) {
        auto* entry = arena.make<Entry>(Entry{nullptr, i});
        CHECK(reinterpret_cast<uintptr_t>(entry) % alignof(Entry) == 0);
        (last ? last->next : first) = entry;
        last = entry;
        const size_t align = size_t(1) << (random() % 7);   // 1 .. 64
        const size_t bytes = 1 + random() % 300;
        auto* blob = static_cast<std::byte*>(arena.allocate(bytes, align));
        CHECK(reinterpret_cast<uintptr_t>(blob) % align == 0);
        std::memset(blob, int(i & 0xff), bytes);
        blobs.emplace_back(blob, bytes);
    }
    uint32_t expect = 0;
    for (Entry* e = first; e; e = e->next)
        CHECK(e->value == expect++);
    CHECK(expect == 20000);
    for (size_t i = 0; i < blobs.size(); ++i) {
        bool same = true;
        for (size_t b = 0; b < blobs[i].second; ++b)
            same = same && blobs[i].first[b] == std::byte(i & 0xff);
        CHECK(same);
    }
    const auto stats = arena.stats();
    CHECK(stats.chunks > 1);
    CHECK(stats.used <= stats.bytes);
}

// Chunks double; the next arena's first chunk is what the last one used, so a repeated frame fits one chunk.
void test_sizing_from_last_use()
{
    DirectCommandArena::last_use().store(0);
    size_t used = 0;
    {
        DirectCommandArena arena;
        for (int i = 0; i < 5000; ++i)
            arena.make<Entry>();
        used = arena.stats().used;
        CHECK(used >= 5000 * sizeof(Entry));
    }
    CHECK(DirectCommandArena::last_use().load() == used);
    {
        DirectCommandArena arena;
        for (int i = 0; i < 5000; ++i)
            arena.make<Entry>();
        CHECK(arena.stats().chunks == 1);
        CHECK(arena.stats().bytes >= used);
    }
    // A big single allocation gets a chunk of its own size.
    {
        DirectCommandArena arena;
        arena.make<Entry>();
        void* big = arena.allocate(1 << 20, 16);
        CHECK(big != nullptr);
        CHECK(arena.stats().bytes >= (1u << 20));
    }
    // The pool keeps no more than the peak of chunk bytes in use at once.
    const auto [kept, peak] = DirectCommandArena::pool_bytes();
    CHECK(kept <= peak);
}

struct Counted {
    static inline std::vector<int>* order = nullptr;
    int id;
    explicit Counted(int i) : id(i) {}
    ~Counted() { order->push_back(id); }
};

// Non-trivial entries are destroyed with the arena, newest first, and arrays element by element.
void test_destructors()
{
    std::vector<int> order;
    Counted::order = &order;
    {
        DirectCommandArena arena;
        for (int i = 0; i < 100; ++i)
            arena.make<Counted>(i);
        CHECK(order.empty());
    }
    CHECK(order.size() == 100);
    bool reversed = true;
    for (int i = 0; i < 100 && i < int(order.size()); ++i)
        reversed = reversed && order[size_t(i)] == 99 - i;
    CHECK(reversed);
    Counted::order = nullptr;

    static int built = 0, gone = 0;
    struct Item {
        Item() { ++built; }
        ~Item() { ++gone; }
    };
    {
        DirectCommandArena arena;
        arena.make_array<Item>(37);
        CHECK(built == 37 && gone == 0);
    }
    CHECK(gone == 37);
}

// hold() keeps each object alive until the arena goes and leaves the retain count as it found it,
// across cache hits and evictions.
void test_hold_balance()
{
    std::vector<CFMutableArrayRef> objects;
    for (int i = 0; i < 300; ++i)
        objects.push_back(CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks));
    std::vector<CFIndex> before;
    for (auto o : objects)
        before.push_back(CFGetRetainCount(o));
    {
        DirectCommandArena arena;
        std::mt19937 random(3);
        for (int i = 0; i < 20000; ++i)
            arena.hold(objects[random() % objects.size()]);
        arena.hold(nullptr);
        bool alive = true;
        for (size_t i = 0; i < objects.size(); ++i)
            alive = alive && CFGetRetainCount(objects[i]) >= before[i];
        CHECK(alive);
        // An object the client drops stays alive while the arena holds it.
        CFMutableArrayRef dropped = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        CFArrayAppendValue(dropped, objects[0]);
        arena.hold(dropped);
        CFRelease(dropped);
        CHECK(CFArrayGetCount(dropped) == 1);
    }
    bool balanced = true;
    for (size_t i = 0; i < objects.size(); ++i)
        balanced = balanced && CFGetRetainCount(objects[i]) == before[i];
    CHECK(balanced);
    for (auto o : objects)
        CFRelease(o);
}

// Arenas of several recording threads share the pool; each frees on another thread, as the cleanup queue does.
void test_threads()
{
    std::vector<std::thread> threads;
    std::vector<int> bad(4, 0);
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([t, &bad] {
            for (int frame = 0; frame < 200; ++frame) {
                auto arena = std::make_unique<DirectCommandArena>();
                Entry* first = nullptr;
                Entry* last = nullptr;
                for (uint32_t i = 0; i < 300; ++i) {
                    auto* e = arena->make<Entry>(Entry{nullptr, i ^ uint32_t(t)});
                    (last ? last->next : first) = e;
                    last = e;
                }
                std::thread release([arena = std::move(arena), first, t, &bad]() mutable {
                    uint32_t i = 0;
                    for (Entry* e = first; e; e = e->next, ++i)
                        bad[size_t(t)] += e->value != (i ^ uint32_t(t));
                    arena.reset();
                });
                release.join();
            }
        });
    }
    for (auto& thread : threads)
        thread.join();
    for (int b : bad)
        CHECK(b == 0);
    const auto [kept, peak] = DirectCommandArena::pool_bytes();
    CHECK(kept <= peak);
}

// The process totals of the 10 s effect line: an arena released counts once with its used bytes, every
// chunk it took counts, and a chunk the pool held is no malloc.
void test_totals()
{
    {
        DirectCommandArena warm;
        warm.make<Entry>();
    }
    const auto before = DirectCommandArena::totals();
    size_t used = 0;
    {
        DirectCommandArena arena;
        arena.make<Entry>();
        used = arena.stats().used;
        CHECK(arena.stats().chunks == 1);
    }
    const auto after = DirectCommandArena::totals();
    CHECK(after.arenas == before.arenas + 1);
    CHECK(after.chunks == before.chunks + 1);
    CHECK(after.mallocs == before.mallocs);   // the warm arena's chunk came back from the pool
    CHECK(after.used_bytes == before.used_bytes + used);
}

// A recording that grows a little every frame (the CA host's steady state: ~100 KiB per command
// buffer, a little more each frame) comes from the pool: a malloc only when it outgrows its chunk
// size class, not one per command buffer. Smaller kept chunks give way to the larger one, so a
// recording that outgrew them does not miss the pool for good. The sizes are above every chunk
// the tests before leave in the pool (the process has one pool).
void test_pool_reuse_growing()
{
    const auto record = [](size_t kib) {
        DirectCommandArena arena;
        for (size_t i = 0; i < kib; ++i)
            arena.allocate(1024, 16);
    };
    record(8 << 10);   // warm: a chain of doubling chunks, the largest smaller than the recording
    const auto before = DirectCommandArena::totals();
    for (size_t frame = 0; frame < 64; ++frame)
        record((8 << 10) + 4 * (frame + 1));
    const auto after = DirectCommandArena::totals();
    CHECK(after.arenas == before.arenas + 64);
    CHECK(after.chunks == before.chunks + 64);
    CHECK(after.mallocs - before.mallocs <= 1);
    const auto [kept, peak] = DirectCommandArena::pool_bytes();
    CHECK(kept <= peak);
}

} // namespace

int main()
{
    test_order_and_alignment();
    test_sizing_from_last_use();
    test_destructors();
    test_hold_balance();
    test_threads();
    test_totals();
    test_pool_reuse_growing();
    if (failures) {
        std::fprintf(stderr, "command-arena-tests: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("command-arena-tests: OK (7 tests)\n");
    return 0;
}
