// SPDX-License-Identifier: BSD-2-Clause-Patent
// CxHolders.h: the AOP's CX log decoded from message RAM pictures made by hand from its layout.
#include <PianoObserve.h>
#include <cstdio>
#include <cstring>
#include "CxHolders.h"

using namespace cxholders;
static int failures;
#define CHECK(c) do { if (!(c)) { printf("cx_holders: line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static uint32_t ram[kBytes / 4];
static void put(unsigned line, uint32_t stamp, unsigned client, uint8_t value)
{
    uint32_t *at = ram + 2 + line * kLineWords;
    at[0] = stamp;
    at[1 + client / 4] = (at[1 + client / 4] & ~(0xffu << 8 * (client % 4))) | uint32_t(value) << 8 * (client % 4);
}
static const char *said(const Seen &seen)
{
    static char line[256];
    pianoobserve::Text t{line, sizeof line};
    line[0] = 0;
    holders(t, seen);
    return line;
}

int main()
{
    static_assert(kCount == 26 && kLineWords == 8 && kLinesMax == 31);
    static_assert(sizeof "{class: lpm_mon, type: cxpc, dur: 1000, flush: 1, log_once: 1}" <= 0x64);   // QcomQmp.h's message length
    Seen seen;
    CHECK(!decode(ram, seen) && !seen.lines);          // never written
    memset(ram, 0xff, sizeof ram);
    CHECK(!decode(ram, seen));                         // no clock, no memory behind it

    memset(ram, 0, sizeof ram);
    ram[0] = 0xcc | 31u << 8;
    ram[1] = 1000 | 1u << 16 | 5u << 24;
    CHECK(decode(ram, seen) && !seen.lines && !strcmp(said(seen), " nobody"));
    put(0, 100, 2, 3);                                 // HLOS: our own votes
    put(0, 100, 25, 1);
    put(1, 200, 2, 7);
    put(1, 200, 5, 0x80);
    put(2, 300, 0, 0);                                 // nobody: CX went off
    CHECK(decode(ram, seen) && seen.lines == 3 && seen.off == 1 && seen.first == 200 && seen.last == 600);
    CHECK(seen.held[2] == 2 && seen.low[2] == 3 && seen.high[2] == 7 && seen.held[5] == 1 && seen.held[25] == 1);
    CHECK(!strcmp(said(seen), " apps 2 adsp 1 arc-cprf 1"));

    // A full log, a head that claims more lines than the RAM has, and another log's head.
    for (unsigned i = 0; i < kLinesMax; ++i) put(i, i + 1, 8, 1);
    ram[0] = 0xcc | 0xffu << 8;
    CHECK(decode(ram, seen) && seen.lines == kLinesMax && seen.held[8] == kLinesMax);
    ram[1] |= 0xffu << 16;                             // a shift past the word
    CHECK(decode(ram, seen) && seen.last == kLinesMax);
    ram[0] = 0xaa | 31u << 8;
    CHECK(!decode(ram, seen));
    if (failures) return 1;
    puts("cx_holders: PASS (an empty, a short and a full log, the head's bounds, CX off, other logs refused)");
}
