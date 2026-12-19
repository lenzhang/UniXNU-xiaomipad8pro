/* SPDX-License-Identifier: MIT */
// The range allocator behind the render encoder's inline copies (DirectInlinePool.hpp): plain C++, no device.
// test-bundle-host.sh builds and runs it, plain and with PIANO_BUNDLE_SANITIZE.
#include "DirectInlinePool.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

namespace {

using Limits = DirectInlinePool::Limits;

struct TestSlab : DirectInlineSlab {
    std::byte* memory = nullptr;
    unsigned id = 0;
    ~TestSlab() { std::free(memory); }
};

// Slabs of `bytes` over page-aligned ordinary memory. `made` counts what the pool asked for; `ids` stamps each new
// slab with the next id; `refuse` makes the next request answer nothing; `shortBy` hands over a slab that much smaller.
struct Maker {
    uint64_t bytes;
    std::atomic<unsigned>* made;
    std::atomic<unsigned>* ids = nullptr;
    std::atomic<bool>* refuse = nullptr;
    uint64_t shortBy = 0;

    std::shared_ptr<DirectInlineSlab> operator()() const
    {
        if (refuse && refuse->exchange(false))
            return {};
        made->fetch_add(1);
        auto slab = std::make_shared<TestSlab>();
        slab->memory = static_cast<std::byte*>(std::aligned_alloc(4096, bytes));
        slab->bytes = slab->memory;
        slab->size = bytes > shortBy ? bytes - shortBy : 0;
        slab->id = ids ? ids->fetch_add(1) : 0;
        slab->offer();
        return slab;
    }
};

int failures = 0;

bool check(bool condition, const char* what)
{
    if (!condition) {
        std::fprintf(stderr, "inline-pool-tests: FAIL %s\n", what);
        ++failures;
    }
    return condition;
}

// Within one slab the free ranges and the live ones are all aligned, all inside it, never overlapping, and cover it
// exactly once; the free ones are sorted and maximal (no two of them neighbours).
bool consistent(const DirectInlineSlab& slab, std::vector<DirectInlineRange> live, uint64_t alignment)
{
    if (slab.freeBytes > slab.size || slab.live != live.size())
        return false;
    uint64_t covered = 0, end = 0;
    bool first = true;
    for (const auto& [offset, bytes] : slab.free) {
        if (offset < end || (!first && end == offset) || offset % alignment || bytes % alignment || !bytes ||
            offset + bytes > slab.size)
            return false;
        first = false;
        end = offset + bytes;
        covered += bytes;
    }
    std::ranges::sort(live, {}, &DirectInlineRange::offset);
    for (size_t i = 0; i < live.size(); ++i) {
        const auto& range = live[i];
        if (range.bytes % alignment || range.offset % alignment || range.offset + range.bytes > slab.size ||
            (i && live[i - 1].offset + live[i - 1].bytes > range.offset))
            return false;
        // A live range never meets a free one: the free entry before it ends before it, the one after starts after it.
        const auto next = slab.free.upper_bound(range.offset);
        if (next != slab.free.begin() && std::prev(next)->first + std::prev(next)->second > range.offset)
            return false;
        if (next != slab.free.end() && next->first < range.offset + range.bytes)
            return false;
        covered += range.bytes;
    }
    return covered == slab.size;
}

// 1. Random takes and releases of many sizes: every range is the aligned extent of its request, inside its slab, and
//    never overlaps a live one; the free list stays sorted, disjoint and maximal.
void randomWalk()
{
    constexpr uint64_t alignment = 64;
    DirectInlinePool pool(Limits{.alignment = alignment, .maxBytes = 4000, .maxSlabs = 256, .idleSlabs = 2});
    std::atomic<unsigned> made{0};
    const Maker maker{.bytes = 16u << 10, .made = &made};
    std::vector<DirectInlineRange> live;
    std::mt19937_64 random(0x57ea7e11);
    const auto verify = [&](const DirectInlineSlab& slab) {
        std::vector<DirectInlineRange> same;
        for (const auto& range : live)
            if (range.slab.get() == &slab)
                same.push_back(range);
        return check(consistent(slab, same, alignment),
                     "random walk: a slab's free list or live ranges are inconsistent");
    };
    unsigned misses = 0;
    for (unsigned step = 0; step < 40000 && !failures; ++step) {
        if (!live.empty() && (random() % 100 < 45 || live.size() >= 1200)) {
            const auto which = random() % live.size();
            const auto range = live[which];
            live.erase(live.begin() + std::ptrdiff_t(which));
            pool.release(range);
            verify(*range.slab);
            continue;
        }
        const uint64_t size = random() % 16 ? 1 + random() % 400 : 1 + random() % 4000;
        const auto range = pool.take(size, maker);
        if (!range) {
            ++misses;
            continue;
        }
        if (!check(range->offset % alignment == 0 && range->bytes % alignment == 0 && range->bytes >= size &&
                   range->bytes < size + alignment && range->offset + range->bytes <= range->slab->size &&
                   range->at() >= range->slab->bytes &&
                   range->at() + range->bytes <= range->slab->bytes + range->slab->size,
                   "random walk: a range is not the aligned extent of its request inside its slab"))
            return;
        live.push_back(*range);
        verify(*range->slab);
    }
    for (const auto& range : live)
        pool.release(range);
    const auto left = pool.count();
    check(misses == 0 && left.liveBytes == 0 && left.slabs <= 2 && left.idle == left.slabs,
          "random walk: a copy was refused with room to spare, or empty slabs were kept past idleSlabs");
}

// A fresh pool over whole slabs of 4096 bytes, with the count of slabs it asked for.
struct Fixture {
    explicit Fixture(Limits limits) : pool(limits) {}
    std::atomic<unsigned> made{0};
    DirectInlinePool pool;
    Maker maker() { return {.bytes = 4096, .made = &made}; }
};

// 2. The lowest free range that fits is taken, and a range is handed out again only once it was returned.
void reuse()
{
    Fixture f(Limits{.alignment = 64, .maxBytes = 4096, .maxSlabs = 4, .idleSlabs = 1});
    const auto maker = f.maker();
    const auto a = f.pool.take(100, maker), b = f.pool.take(100, maker), c = f.pool.take(100, maker);
    if (!check(a && b && c && a->offset == 0 && b->offset == 128 && c->offset == 256 && f.made.load() == 1,
               "reuse: three copies did not take the lowest ranges of one slab in order"))
        return;
    f.pool.release(*b);
    const auto d = f.pool.take(64, maker), e = f.pool.take(64, maker), g = f.pool.take(100, maker);
    check(d && e && g && d->offset == 128 && e->offset == 192 && g->offset == 384 && f.made.load() == 1,
          "reuse: the returned range was not the first one handed out again, or a live one was");
    f.pool.release(*a);
    f.pool.release(*c);
    for (const auto& range : {d, e, g})
        if (range)
            f.pool.release(*range);
}

// 3. Returned neighbours are one free range again, and the whole slab is one range once more.
void merge()
{
    Fixture f(Limits{.alignment = 64, .maxBytes = 4096, .maxSlabs = 4, .idleSlabs = 1});
    const auto maker = f.maker();
    std::array<std::optional<DirectInlineRange>, 4> taken;
    for (auto& range : taken)
        range = f.pool.take(64, maker);
    if (!check(taken[0] && taken[1] && taken[2] && taken[3], "merge: four small copies were refused"))
        return;
    const auto slab = taken[0]->slab;
    // b, d, a, c: each return meets a neighbour that is already free.
    for (const auto which : {1u, 3u, 0u, 2u})
        f.pool.release(*taken[which]);
    check(slab->free.size() == 1 && slab->free.begin()->first == 0 && slab->freeBytes == 4096,
          "merge: four returned neighbours are not one whole slab");
    const auto whole = f.pool.take(4096, maker);
    check(whole && whole->offset == 0 && whole->bytes == 4096 && whole->slab == slab && f.made.load() == 1,
          "merge: the whole slab was not handed out as one range");
    if (whole)
        f.pool.release(*whole);
}

// 4. An empty copy, one larger than a range, a slab that was refused and a slab without room: nothing, and no slab of
//    the pool's. A copy of exactly the largest size is the pool's.
void refused()
{
    Fixture f(Limits{.alignment = 64, .maxBytes = 4096, .maxSlabs = 4, .idleSlabs = 1});
    const auto maker = f.maker();
    check(!f.pool.take(0, maker) && !f.pool.take(4097, maker) && f.made.load() == 0,
          "refused: an empty or oversized copy asked for a slab");
    std::atomic<bool> refuse{true};
    const Maker declining{.bytes = 4096, .made = &f.made, .refuse = &refuse};
    check(!f.pool.take(64, declining) && f.made.load() == 0 && f.pool.count().slabs == 0,
          "refused: a slab that could not be made was kept");
    const Maker hollow{.bytes = 4096, .made = &f.made, .shortBy = 4096};
    check(!f.pool.take(64, hollow) && f.made.load() == 1 && f.pool.count().slabs == 0,
          "refused: a slab without room was kept");
    const auto edge = f.pool.take(4096, maker);
    check(edge && edge->offset == 0 && edge->bytes == 4096, "refused: a copy of exactly the largest size was refused");
    if (edge)
        f.pool.release(*edge);
}

// 5. maxSlabs slabs stand; a full pool answers nothing until a range comes back, and takes that one first.
void cap()
{
    Fixture f(Limits{.alignment = 64, .maxBytes = 4096, .maxSlabs = 2, .idleSlabs = 2});
    const auto maker = f.maker();
    const auto a = f.pool.take(4096, maker), b = f.pool.take(4096, maker);
    if (!check(a && b && a->slab != b->slab && f.made.load() == 2, "cap: two whole slabs were not made"))
        return;
    check(!f.pool.take(64, maker) && f.made.load() == 2,
          "cap: a third slab was made, or a range came out of a full one");
    f.pool.release(*a);
    const auto c = f.pool.take(64, maker);
    check(c && c->slab == a->slab && c->offset == 0 && f.made.load() == 2,
          "cap: a returned range was not used before another slab");
    f.pool.release(*b);
    if (c)
        f.pool.release(*c);
}

// 6. Beyond idleSlabs an empty slab is forgotten; one kept is used before another is made.
void trim()
{
    Fixture f(Limits{.alignment = 64, .maxBytes = 4096, .maxSlabs = 4, .idleSlabs = 1});
    const auto maker = f.maker();
    const auto a = f.pool.take(4096, maker), b = f.pool.take(4096, maker), c = f.pool.take(4096, maker);
    if (!check(a && b && c && f.made.load() == 3 && f.pool.count().slabs == 3, "trim: three whole slabs were not made"))
        return;
    f.pool.release(*a);
    check(f.pool.count().slabs == 3 && f.pool.count().idle == 1, "trim: the first empty slab was not kept");
    f.pool.release(*b);
    check(f.pool.count().slabs == 2 && b->slab->live == 0 && b->slab->freeBytes == 4096,
          "trim: the second empty slab was not forgotten");
    f.pool.release(*c);
    check(f.pool.count().slabs == 1 && f.pool.count().liveBytes == 0, "trim: more than idleSlabs empty slabs were kept");
    const auto again = f.pool.take(4096, maker);
    check(again && again->slab == a->slab && f.made.load() == 3, "trim: a slab was made while an empty one was kept");
    if (again)
        f.pool.release(*again);
}

// 7. Free bytes split among holes serve a copy that fits a hole, from the lowest one, and not one that needs them together.
void holes()
{
    Fixture f(Limits{.alignment = 64, .maxBytes = 4096, .maxSlabs = 4, .idleSlabs = 4});
    const auto maker = f.maker();
    std::array<DirectInlineRange, 8> small;
    for (auto& range : small) {
        const auto taken = f.pool.take(64, maker);
        if (!check(taken.has_value(), "holes: a small copy was refused"))
            return;
        range = *taken;
    }
    const auto big = f.pool.take(3584, maker);
    if (!check(big && big->slab == small[0].slab && big->offset == 512 && f.made.load() == 1,
               "holes: the 3584 free bytes behind eight small copies were not one range"))
        return;
    // Four holes of 64 bytes at 64, 192, 320 and 448: 256 bytes that no single range holds.
    for (const auto which : {1u, 3u, 5u, 7u})
        f.pool.release(small[which]);
    check(small[0].slab->freeBytes == 256 && small[0].slab->free.size() == 4,
          "holes: the four returned ranges are not four holes of 256 bytes");
    const auto wide = f.pool.take(256, maker);
    check(wide && wide->slab != small[0].slab && wide->offset == 0 && f.made.load() == 2,
          "holes: 256 free bytes in holes were taken together, or no slab was made for them");
    const auto tiny = f.pool.take(64, maker);
    check(tiny && tiny->slab == small[0].slab && tiny->offset == 64 && f.made.load() == 2,
          "holes: the lowest hole was not used first");
    for (const auto which : {0u, 2u, 4u, 6u})
        f.pool.release(small[which]);
    f.pool.release(*big);
    if (wide)
        f.pool.release(*wide);
    if (tiny)
        f.pool.release(*tiny);
}

// 8. Eight threads take and return from one pool: no range is ever owned twice, and nothing stays taken.
void threads()
{
    constexpr uint64_t alignment = 64, slabBytes = 4096, perSlab = slabBytes / alignment;
    constexpr unsigned slabCount = 8;
    // idleSlabs equals maxSlabs, so no slab is ever forgotten and each id stays with one slab.
    DirectInlinePool pool(Limits{.alignment = alignment, .maxBytes = 1024, .maxSlabs = slabCount, .idleSlabs = slabCount});
    std::atomic<unsigned> made{0}, ids{0};
    const Maker maker{.bytes = slabBytes, .made = &made, .ids = &ids};
    std::vector<std::atomic<uint8_t>> owned(size_t(slabCount) * perSlab);
    std::atomic<bool> twice{false};
    const auto worker = [&](uint64_t seed) {
        std::mt19937_64 random(seed);
        std::vector<DirectInlineRange> live;
        const auto giveBack = [&](const DirectInlineRange& range) {
            const auto id = static_cast<const TestSlab*>(range.slab.get())->id;
            for (uint64_t at = range.offset; at < range.offset + range.bytes; at += alignment)
                owned[id * perSlab + at / alignment].store(0);
            pool.release(range);
        };
        for (unsigned step = 0; step < 30000 && !twice.load(); ++step) {
            if (!live.empty() && random() % 100 < 45) {
                const auto which = random() % live.size();
                const auto range = live[which];
                live.erase(live.begin() + std::ptrdiff_t(which));
                giveBack(range);
                continue;
            }
            const auto range = pool.take(1 + random() % 1024, maker);
            if (!range)
                continue;
            const auto id = static_cast<const TestSlab*>(range->slab.get())->id;
            for (uint64_t at = range->offset; at < range->offset + range->bytes; at += alignment) {
                uint8_t free = 0;
                if (!owned[id * perSlab + at / alignment].compare_exchange_strong(free, 1))
                    twice.store(true);
            }
            live.push_back(*range);
        }
        for (const auto& range : live)
            giveBack(range);
    };
    std::vector<std::thread> workers;
    for (unsigned index = 0; index < 8; ++index)
        workers.emplace_back(worker, 0x51abu + index);
    for (auto& thread : workers)
        thread.join();
    const auto left = pool.count();
    check(!twice.load(), "threads: one range was handed to two owners at once");
    check(left.liveBytes == 0 && left.slabs == left.idle && made.load() <= slabCount,
          "threads: bytes stayed taken, a slab was forgotten, or more than maxSlabs were made");
}

} // namespace

int main()
{
    randomWalk();
    reuse();
    merge();
    refused();
    cap();
    trim();
    holes();
    threads();
    if (failures) {
        std::fprintf(stderr, "inline-pool-tests: %d failed\n", failures);
        return 1;
    }
    std::puts("inline-pool-tests: PASS (random walk, reuse, merge, refusals, cap, trimming, holes, 8 threads)");
    return 0;
}
