// SPDX-License-Identifier: GPL-2.0-or-later
// Host policy experiment. No VM calls, speculative writes or real page claims.
// Indices are 4K pages within one aligned 64K window. A mask bit denotes one
// page. The demand fault has already succeeded before we consider neighbors.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum { PAGES = 16, BATCH = 3 };
enum { DISABLED = 1, PRESSURE = 2, COW = 4, PAGER = 8, SHARED = 16,
       WIRED = 32, DEVICE = 64, NO_ZERO = 128, READ = 256, RANDOM = 512 };
struct view {
    uint64_t map, window;              // map identity and aligned VA window number
    uint64_t version, object, offset;  // offset of the demand page in the object
    unsigned demand, end, flags;       // end excludes entry, object and protection boundaries
    uint16_t occupied;                 // resident, busy, compressed or already mapped
};
struct history {
    uint64_t map, window, object, version, offset;
    unsigned index, run;
};
struct stats {
    unsigned candidates, granted, returned, installed, aborted;
};

static uint16_t plan(struct history *h, struct view v)
{
    if (v.flags || v.demand >= PAGES || v.demand >= v.end ||
        !(v.occupied & (1u << v.demand))) {
        h->run = 0;
        return 0;
    }
    // Only completed, adjacent, demanded writes count. Speculation cannot
    // extend this history. Restart after a gap or a change of mapping.
    bool adjacent = h->run && h->map == v.map && h->window == v.window &&
                    h->object == v.object && h->version == v.version &&
                    h->index + 1 == v.demand && v.offset && v.offset - 1 == h->offset;
    *h = (struct history){v.map, v.window, v.object, v.version, v.offset,
                          v.demand, adjacent ? h->run + 1 : 1};
    if (h->run < 3) return 0;
    uint16_t mask = 0;
    for (unsigned i = v.demand + 1; i < PAGES && i < v.end && i <= v.demand + BATCH; ++i) {
        if ((v.occupied & (1u << i)) || UINT64_MAX - v.offset < i - v.demand) break;
        mask |= 1u << i;
    }
    return mask;
}

// Re-lookup after dropping locks. All selected neighbors must still be
// eligible. This models a single commit point, with ordinary demand-only
// fallback on a short grant, zeroing failure or revalidation failure.
static uint16_t finish(struct view before, struct view now, uint16_t mask,
                       uint16_t granted, uint16_t zeroed, struct stats *s)
{
    unsigned count = __builtin_popcount(mask);
    s->candidates += count;
    s->granted += __builtin_popcount(granted);
    uint16_t in_bounds = now.end >= PAGES ? UINT16_MAX : (1u << now.end) - 1;
    if (before.map != now.map || before.window != now.window ||
        before.object != now.object || before.version != now.version ||
        before.offset != now.offset || before.demand != now.demand ||
        now.demand >= PAGES || !(now.occupied & (1u << now.demand)) ||
        now.flags || (mask & ~in_bounds) || (now.occupied & mask) ||
        granted != mask || (zeroed & mask) != mask) {
        s->returned += __builtin_popcount(granted);
        ++s->aborted;
        return 0;
    }
    s->installed += count;
    return mask;
}

static struct view demand(unsigned i, unsigned end)
{
    return (struct view){.map = 1, .window = 23, .object = 1, .version = 9,
                         .offset = 80 + i, .demand = i,
                         .end = end, .occupied = (1u << (i + 1)) - 1};
}

int main(void)
{
    unsigned bounds = 0;
    for (unsigned end = 1; end <= PAGES; ++end) {
        struct history h = {0};
        for (unsigned i = 0; i < end; ++i) {
            struct view v = demand(i, end);
            uint16_t mask = plan(&h, v);
            for (unsigned j = 0; j < PAGES; ++j) {
                bool selected = i >= 2 && j > i && j < end && j - i <= BATCH;
                assert(!!(mask & (1u << j)) == selected);
                ++bounds;
            }
        }
    }
    struct history h = {0};
    assert(!plan(&h, demand(0, PAGES)));
    assert(!plan(&h, demand(1, PAGES)));
    struct view v = demand(2, PAGES);
    struct history pair = h;
    uint16_t mask = plan(&h, v);
    assert(mask == 0x38);
    struct stats s = {0};
    assert(finish(v, v, mask, mask, mask, &s) == mask);
    // A change wholly beyond the batch does not affect its bounds.
    struct view shorter = v;
    shorter.end = 6;
    struct stats clipped = {0};
    assert(finish(v, shorter, mask, mask, mask, &clipped) == mask);
    // Neither a gap nor a same-page refault is evidence of another write in sequence.
    h = pair;
    assert(!plan(&h, demand(4, PAGES)));
    assert(!plan(&h, demand(4, PAGES)));
    assert(!plan(&h, demand(5, PAGES)));
    assert(plan(&h, demand(6, PAGES)) == 0x380);
    for (unsigned bit = 1; bit <= RANDOM; bit <<= 1) {
        struct view blocked = v;
        blocked.flags = bit;
        h = pair;
        assert(!plan(&h, blocked) && !h.run);
        assert(!finish(v, blocked, mask, mask, mask, &s));
    }
    struct view changed[] = {v, v, v, v, v, v, v, v};
    ++changed[0].version;
    ++changed[1].object;
    ++changed[2].offset;
    changed[3].demand = 0;
    changed[4].end = 3;
    changed[5].occupied = 0;
    ++changed[6].map;
    ++changed[7].window;
    for (unsigned i = 0; i < sizeof(changed) / sizeof(changed[0]); ++i) {
        h = pair;
        assert(!plan(&h, changed[i]));
        assert(!finish(v, changed[i], mask, mask, mask, &s));
    }
    for (unsigned j = 3; j <= 5; ++j) {
        struct view race = v;
        race.occupied |= 1u << j;
        h = pair;
        assert(plan(&h, race) == (mask & ((1u << j) - 1)));
        assert(!finish(v, race, mask, mask, mask, &s));
        uint16_t partial = mask & ~(1u << j);
        assert(!finish(v, v, mask, partial, partial, &s));
        assert(!finish(v, v, mask, mask, partial, &s));
    }
    assert(s.granted == s.returned + s.installed && s.installed == BATCH);
    printf("fault-around bounds=%u aborted batches=%u granted=%u returned=%u installed=%u\n",
           bounds, s.aborted, s.granted, s.returned, s.installed);
}
