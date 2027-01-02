// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The gears at which the DRAM really ran, and who asks for how much, as the always-on processor (AOP) has it: it counts the time at each
// gear in its message RAM, and on request writes the DRAM vote of every processor behind that table. Our own counters say only what the
// application processor asks for, and the AOP runs what the largest of all votes needs (docs/drivers/ddr-gears.md).
//
// Layout and the first message: Linux drivers/soc/qcom/qcom_stats.c (facts, no code). The second message, and what it makes the AOP
// write: Xiaomi's qcom_stats.ko (ddr_stats_get_ss_vote_info) and the handler in aop.mbn, both of OS3.0.303.
//
//   +0 magic, +4 number of entries; an entry: name (bits 31:16 MHz, 15:8 type, 1: a gear), count, u64 time in 19.2 MHz ticks
//   behind the last entry, a word for each processor: average in bits 27:14, peak in 13:0, as in an RPMh vote for MC0
// Neither message touches a limit that DarwinBoot set (docs/drivers/ddr-gears.md): the AOP changes its gears only for a `res` of capped,
// fixed, floor or pair, and the host test keeps these out of here.
// Portable; host test: tests/ddr_stats_host.cpp.
#pragma once
#include <stdint.h>

namespace ddrstats {

constexpr uint64_t kBase = 0x0c3f0000;
constexpr uint32_t kBytes = 0x1000, kTable = 0xb8, kMagic = 0xa1157a75, kEntries = 20, kVoters = 28, kSelf = 2;   // apps RSC: drv-2
constexpr uint32_t kWords = 2 + 4 * kEntries + kVoters;
constexpr const char *kSync = "{class: ddr, action: freqsync}";
constexpr const char *kVotes = "{class: ddr, res: drvs_ddr_votes}";
constexpr uint32_t kNobody = 0xdeaddead, kUnread = 0xffffdead;   // no such processor; one whose vote the AOP does not show

struct Gears {
    unsigned count;
    struct {uint32_t mhz, entered; uint64_t ticks;} gear[kEntries];
};

// WORDS from kTable on. False: no table there.
inline bool decode(const uint32_t (&words)[kWords], Gears &gears)
{
    gears = {};
    if (words[0] != kMagic || words[1] > kEntries) return false;
    for (unsigned i = 0; i < words[1]; ++i) {
        const uint32_t *entry = words + 2 + 4 * i;
        if ((entry[0] >> 8 & 0xff) != 1 || !(entry[0] >> 16)) continue;
        gears.gear[gears.count++] = {entry[0] >> 16, entry[1], uint64_t(entry[3]) << 32 | entry[2]};
    }
    return true;
}

// A line for each gear that ever ran: how often, for how long since the start, and how long between the two readings.
template <class Text> bool gears(Text &t, const uint32_t (&before)[kWords], const uint32_t (&now)[kWords])
{
    Gears a, b;
    if (!decode(before, a) || !decode(now, b) || a.count != b.count) return false;
    for (unsigned i = 0; i < b.count; ++i)
        if (b.gear[i].entered || b.gear[i].ticks)
            t.add("  mhz=%u entered=%u total_ms=%llu now_ms=%llu\n", b.gear[i].mhz, b.gear[i].entered,
                  (unsigned long long)(b.gear[i].ticks / 19200), (unsigned long long)((b.gear[i].ticks - a.gear[i].ticks) / 19200));
    return true;
}

// A line for each processor that asks for anything. MC0's peak is kB/s / 1200 on this SoC and a gear 4000 kB/s for each MHz.
template <class Text> void votes(Text &t, const uint32_t (&words)[kWords])
{
    if (words[0] != kMagic || words[1] > kEntries) return;
    const uint32_t *vote = words + 2 + 4 * words[1];
    for (unsigned i = 0; i < kVoters; ++i) {
        const uint32_t average = vote[i] >> 14 & 0x3fff, peak = vote[i] & 0x3fff;
        if (vote[i] == kNobody || vote[i] == kUnread || !(average | peak)) continue;
        t.add("  voter=%u%s average=%u peak=%u about_mhz=%u\n", i, i == kSelf ? " (macOS)" : "", average, peak, peak * 3 / 10);
    }
}

}  // namespace ddrstats
