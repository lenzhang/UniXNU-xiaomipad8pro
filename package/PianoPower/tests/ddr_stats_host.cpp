// SPDX-License-Identifier: BSD-2-Clause-Patent
// DdrStats.h: the AOP's table of DRAM gears and the processors' votes behind it, decoded from pictures made by hand from the layout.
#include <PianoObserve.h>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "DdrStats.h"

using namespace ddrstats;
static int failures;
#define CHECK(c) do { if (!(c)) { printf("ddr_stats: line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static char line[2048];
static pianoobserve::Text text() {line[0] = 0; return {line, sizeof line};}
static void entry(uint32_t (&words)[kWords], unsigned i, uint32_t name, uint32_t count, uint64_t ticks)
{
    uint32_t *at = words + 2 + 4 * i;
    at[0] = name, at[1] = count, at[2] = uint32_t(ticks), at[3] = uint32_t(ticks >> 32);
}

int main()
{
    static_assert(kTable + 4 * kWords <= kBytes);
    static_assert(sizeof "{class: ddr, res: drvs_ddr_votes}" <= 0x64);   // QcomQmp.h's message length
    // A reading must not take a faulty tablet's limit back: the AOP does that for these values of `res` only, `val: 0` included.
    for (const char *message : {kSync, kVotes})
        for (const char *limit : {"capped", "fixed", "floor", "pair", "val"}) CHECK(!strstr(message, limit));
    static uint32_t a[kWords], b[kWords];
    Gears seen;
    auto t = text();
    CHECK(!decode(a, seen) && !gears(t, a, b));        // never written
    memset(a, 0xff, sizeof a);
    CHECK(!decode(a, seen));                           // no memory behind it
    votes(t, a);
    CHECK(!line[0]);

    memset(a, 0, sizeof a);
    a[0] = kMagic, a[1] = 5;
    entry(a, 0, 0xd4, 7, 19200);                       // a sleep state, no gear
    entry(a, 1, 547u << 16 | 1 << 8 | 1, 3, 19200000);
    entry(a, 2, 2092u << 16 | 1 << 8 | 5, 2, 0x100000000ull);
    entry(a, 3, 3187u << 16 | 1 << 8 | 7, 0, 0);       // never ran
    entry(a, 4, 1 << 8 | 9, 4, 4);                     // an unused row
    for (unsigned i = 0; i < kVoters; ++i) a[2 + 4 * 5 + i] = i < 12 ? 0 : i < 16 ? kUnread : kNobody;
    a[22 + kSelf] = 1u << 29 | 100u << 14 | 6975;      // ours, with the valid bit
    a[22 + 7] = 10623;                                 // another one, above
    memcpy(b, a, sizeof b);
    entry(b, 2, 2092u << 16 | 1 << 8 | 5, 2, 0x100000000ull + 200 * 19200);
    t = text();
    CHECK(gears(t, a, b) && !strcmp(line, "  mhz=547 entered=3 total_ms=1000 now_ms=0\n  mhz=2092 entered=2 total_ms=223896 now_ms=200\n"));
    t = text();
    votes(t, b);
    CHECK(!strcmp(line, "  voter=2 (macOS) average=100 peak=6975 about_mhz=2092\n  voter=7 average=0 peak=10623 about_mhz=3186\n"));

    b[1] = kEntries + 1;                               // more rows than there is room for
    t = text();
    CHECK(!gears(t, a, b));
    votes(t, b);
    CHECK(!line[0]);
    if (failures) return 1;
    puts("ddr_stats: PASS (no table, the gears that ran, the time between two readings, the voters, the bounds)");
}
