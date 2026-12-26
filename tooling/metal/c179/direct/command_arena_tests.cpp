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

// What the arena knows about a held object: the accesses its command buffer already has, and the encoder that compared
// its storage with its attachments. A model keeps every tracked range; the cache may forget, never invent.
void test_held_accesses()
{
    std::vector<CFMutableArrayRef> objects;
    for (int i = 0; i < 200; ++i)
        objects.push_back(CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks));
    struct Known {
        uint64_t read = UINT64_MAX, write = UINT64_MAX, tested = UINT64_MAX, by = 0;
    };
    std::vector<Known> model(objects.size());
    std::mt19937 random(11);
    size_t skipped = 0;
    {
        DirectCommandArena arena;
        uint64_t encoder = 1;
        for (int i = 0; i < 100000; ++i) {
            if (random() % 40 == 0)
                ++encoder;
            const size_t which = random() % (random() % 3 ? 20 : objects.size());
            const uint64_t offset = random() % 8 * 256;
            const bool write = random() % 2, rest = random() % 4;
            auto& held = arena.hold(objects[which]);
            auto& known = model[which];
            if (held.covers(offset, write)) {
                ++skipped;
                CHECK((write ? known.write : std::min(known.read, known.write)) <= offset);
            } else if (rest) {
                const bool lowerRead = held.write && !write;   // not kept beside the write: tracked again next time
                held.track(offset, write);
                CHECK(held.covers(offset, write) || lowerRead);
                (write ? known.write : known.read) = std::min(offset, write ? known.write : known.read);
            }
            if (held.untested(encoder, offset, rest)) {
                if (rest) {
                    known.tested = known.by == encoder ? std::min(known.tested, offset) : offset;
                    known.by = encoder;
                }
            } else {
                CHECK(known.by == encoder && known.tested <= offset);
            }
        }
    }
    CHECK(skipped > 1000);   // how many depends on which addresses share a slot
    for (auto o : objects)
        CFRelease(o);

    // A part tracks nothing beyond itself; a read is not a write; an earlier offset is new.
    CFMutableArrayRef object = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    {
        DirectCommandArena arena;
        auto& held = arena.hold(object);
        CHECK(!held.covers(4096, false) && held.untested(1, 4096, true));
        held.track(4096, false);
        CHECK(held.covers(4096, false) && held.covers(8192, false));
        CHECK(!held.covers(4096, true) && !held.covers(0, false));
        held.track(8192, true);
        CHECK(held.covers(8192, true) && held.covers(8192, false) && !held.covers(4096, true));
        CHECK(!held.untested(1, 4096, true) && held.untested(1, 0, false) && held.untested(1, 0, true));
        CHECK(!held.untested(1, 0, false) && held.untested(2, 0, true));
    }
    CFRelease(object);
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
    // Warm: a chain of doubling chunks, none as large as the recording. 1 KiB above a size class, so
    // the frames below stay in the class above it.
    constexpr size_t start = (8 << 10) + 1;
    record(start);
    const auto before = DirectCommandArena::totals();
    for (size_t frame = 0; frame < 64; ++frame)
        record(start + 4 * (frame + 1));
    const auto after = DirectCommandArena::totals();
    CHECK(after.arenas == before.arenas + 64);
    CHECK(after.chunks == before.chunks + 64);
    CHECK(after.mallocs - before.mallocs <= 1);
    const auto [kept, peak] = DirectCommandArena::pool_bytes();
    CHECK(kept <= peak);
}

// A second kind of arena, as small and as frequent as a render pass's (PassArena).
class SmallArena : public piano::a830::render::BumpArena {
public:
    SmallArena() noexcept : BumpArena(kind()) {}
    static Kind& kind()
    {
        static Kind kind;
        return kind;
    }
};

// Two kinds share the pool, not their sizes: a small arena neither starts with the large one's chunk
// size nor takes the large chunk the next command buffer needs, and the other way round.
void test_two_kinds()
{
    const auto large = [] {
        DirectCommandArena arena;
        for (int i = 0; i < 3 << 10; ++i)
            arena.allocate(1024, 16);
        return arena.stats();
    };
    const auto small = [] {
        SmallArena arena;
        for (int i = 0; i < 4; ++i)
            arena.allocate(1024, 16);
        return arena.stats();
    };
    for (int warm = 0; warm < 3; ++warm) {
        large();
        small();
    }
    const auto before = DirectCommandArena::totals();
    const auto small_before = SmallArena::kind().totals();
    for (int frame = 0; frame < 100; ++frame) {
        const auto big = large();
        CHECK(big.chunks == 1 && big.used >= 3u << 20);
        SmallArena open[4];   // passes recorded while the command buffer's own arena is not there
        for (auto& arena : open)
            arena.allocate(4096, 16);
        const auto little = small();
        CHECK(little.chunks == 1 && little.used < 8192);
    }
    CHECK(DirectCommandArena::totals().mallocs == before.mallocs);
    CHECK(SmallArena::kind().totals().mallocs - small_before.mallocs <= 4);
    CHECK(SmallArena::kind().last_use.load() < 8192 && DirectCommandArena::last_use().load() >= 3u << 20);
}

// An arena moved from is empty and usable; what it held goes with the arena it moved to.
void test_move()
{
    std::vector<int> order;
    Counted::order = &order;
    {
        SmallArena keeper;
        {
            SmallArena arena;
            arena.make<Counted>(1);
            keeper = std::move(arena);
            arena.make<Counted>(2);
            CHECK(arena.stats().chunks == 1 && keeper.stats().chunks == 1);
        }
        CHECK(order == std::vector<int>{2});
        SmallArena next(std::move(keeper));
        CHECK(!keeper.stats().chunks && order.size() == 1);
        keeper = std::move(next);
        CHECK(order.size() == 1);
    }
    CHECK((order == std::vector<int>{2, 1}));
    Counted::order = nullptr;
}

// Single blocks: the block returned last comes back first, and a block is no arena.
void test_blocks()
{
    using piano::a830::render::BumpArena;
    bool fresh = false;
    void* block = BumpArena::take_block(3000, fresh);
    CHECK(reinterpret_cast<uintptr_t>(block) % BumpArena::block_alignment == 0);
    std::memset(block, 1, 3000);
    BumpArena::return_block(block);
    BumpArena::return_block(nullptr);
    CHECK(BumpArena::take_block(3000, fresh) == block && !fresh);
    BumpArena::return_block(block);
}

} // namespace

int main()
{
    test_order_and_alignment();
    test_sizing_from_last_use();
    test_destructors();
    test_hold_balance();
    test_held_accesses();
    test_threads();
    test_totals();
    test_pool_reuse_growing();
    test_two_kinds();
    test_move();
    test_blocks();
    if (failures) {
        std::fprintf(stderr, "command-arena-tests: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("command-arena-tests: OK (11 tests)\n");
    return 0;
}
