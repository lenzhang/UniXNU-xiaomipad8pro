// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../PianoPower/CpuIcc.h"
#include "Sm8750GpuLevels.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>

static void put(uint8_t *at, uint32_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i)
        at[i] = uint8_t(value >> (8 * i));
}

static std::unique_ptr<Sm8750CmdDb> fixture(uint32_t unit, uint16_t sh0Width = 16)
{
    constexpr const char *names[] = {"SH1", "SH0", "MC0", "ACV"};
    constexpr unsigned vcd[] = {3, 3, 0, 0};
    constexpr unsigned count = sizeof names / sizeof names[0];
    auto db = std::make_unique<Sm8750CmdDb>();
    db->bytes = Sm8750CmdDbBytes;
    auto *p = db->snapshot;
    put(p + 4, Sm8750CmdDbMagic, 4);
    put(p + 8, Sm8750CmdDbSlaveBcm, 2);
    put(p + 12, count * 24, 2);
    put(p + 14, count, 2);
    for (unsigned i = 0; i < count; ++i) {
        auto *entry = p + Sm8750CmdDbDataOffset + 24 * i;
        std::memcpy(entry, names[i], 3);
        put(entry + 16, 0x50000 + 4 * i, 4);
        put(entry + 20, 8, 2);
        put(entry + 22, 8 * i, 2);
        auto *aux = p + Sm8750CmdDbDataOffset + count * 24 + 8 * i;
        put(aux, unit, 4);
        put(aux + 4, i == 1 ? sh0Width : 16, 2);
        put(aux + 6, vcd[i], 1);
    }
    return db;
}

static void testCpuPath()
{
    auto db = fixture(4000000);
    cpuicc::Path path;
    assert(path.discover(*db) == 0);
    uint32_t mask = 0;
    auto request = path.request(0, mask);
    assert(!request.count && !request.wait_mask && !mask);
    request = path.request(cpuicc::kPeakKBps[1], mask);
    assert(request.count == 4 && request.wait_mask == 0xa && mask == 0x6);
    assert(request.cmd[0].addr == 0x50008 && request.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 10944)); // MC0
    assert(request.cmd[1].addr == 0x5000c && request.cmd[1].data == Sm8750BcmCommand(1, 1, 0, 1));     // ACV
    assert(request.cmd[2].addr == 0x50000 && request.cmd[2].data == Sm8750BcmCommand(0, 1, 0, 1));     // SH1
    assert(request.cmd[3].addr == 0x50004 && request.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 2736));  // SH0
    request = path.request(cpuicc::kPeakKBps[2], mask);
    assert(request.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 0x3fff));
    assert(request.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 4761));
    db->snapshot[Sm8750CmdDbDataOffset + 24 * 3] = 'X';
    assert(path.discover(*db) == Sm8750RpmhNotFound);
    db = fixture(0);
    assert(path.discover(*db) == Sm8750RpmhCorrupt);

    cpuicc::Demand demand;
    constexpr uint64_t ms = 1000000;
    assert(demand.update(1 * ms, true, true, 199, 1499, false) == 0);
    assert(demand.update(2 * ms, true, true, 200, 200, false) == 10944000);
    assert(demand.update(3 * ms, true, true, 500, 500, false) == 19046400);
    assert(demand.update(4 * ms, true, true, 100, 100, false) == 19046400);
    assert(demand.update(963 * ms, true, true, 100, 100, false) == 19046400);
    assert(demand.update(964 * ms, true, true, 100, 100, false) == 0);
    assert(demand.update(965 * ms, true, false, -1, 0, true) == 19046400);
    assert(demand.update(966 * ms, false, false, -1, 0, true) == 0);
    assert(demand.update(967 * ms, true, true, 400, 3000, false) == 19046400);
    assert(demand.update(968 * ms, true, true, -1, 0, false) == 0);
    std::puts("PASS: SM8750 CPU ICC path peak OPPs, VCD order, demand and decay");
}

static void testPeakFields()
{
    // SM8750 K90 aux example from test_sm8750_rpmh.c. Check CPU peak-only
    // X/Y encoding with both x4 scalings, not a fixed aggregate rate.
    auto db = fixture(4800000, 64);
    cpuicc::Path path;
    assert(path.discover(*db) == 0);
    uint32_t mask = 0;
    const auto vote = path.request(cpuicc::kPeakKBps[2], mask);
    assert(vote.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 15872));
    assert(vote.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 15872));
    for (const auto &r : path.resources) {
        assert(!r.peakField(0));
        assert(r.peakField(10944000) == (r.busWidth ? 9120u : 1u));
        assert(r.peakField(18597656) == (r.busWidth ? 15498u : 1u));
        assert(r.peakField(19046400) == (r.busWidth ? 15872u : 1u));
        assert(r.peakField(UINT32_MAX) == (r.busWidth ? 16383u : 1u));
    }
    std::puts("PASS: CPU peak and withdrawal fields with SM8750 command DB scaling");
}

static void testVoteAllowed()
{
    // all hard inputs OK: a thermal step is not an input, so the vote is allowed
    assert(cpuicc::voteAllowed(false, false, false, true, true, false, false, true, true));
    assert(!cpuicc::voteAllowed(true, false, false, true, true, false, false, true, true));   // critical
    assert(!cpuicc::voteAllowed(false, true, false, true, true, false, false, true, true));   // unresolved
    assert(!cpuicc::voteAllowed(false, false, true, true, true, false, false, true, true));   // battery hot
    assert(!cpuicc::voteAllowed(false, false, false, false, true, false, false, true, true)); // thermal 0 invalid
    assert(!cpuicc::voteAllowed(false, false, false, true, false, false, false, true, true)); // thermal 1 invalid
    assert(!cpuicc::voteAllowed(false, false, false, true, true, true, false, true, true));   // cut 0
    assert(!cpuicc::voteAllowed(false, false, false, true, true, false, true, true, true));   // cut 1
    assert(!cpuicc::voteAllowed(false, false, false, true, true, false, false, false, true)); // domain 0 not ok
    assert(!cpuicc::voteAllowed(false, false, false, true, true, false, false, true, false)); // domain 1 not ok

    cpuicc::Demand demand;
    constexpr uint64_t ms = 1000000;
    assert(demand.update(1 * ms, true, true, 500, 500, false) == cpuicc::kPeakKBps[2]);
    assert(cpuicc::kPeakKBps[2] == 19046400);
    for (uint64_t t = 2; t < 2000; ++t) {
        const bool sampled = t % 5 == 0;
        assert(demand.update(t * ms, true, sampled, sampled ? 500 : 0, sampled ? 500 : 0, false) == 19046400);
    }
    assert(demand.update(2001 * ms, false, true, 500, 500, false) == 0);
    assert(demand.peak() == 0);
    std::puts("PASS: SM8750 CPU ICC voteAllowed hard conditions and a steady top tier");
}

// piano-cpufreq-mem-bcm=1 under schedutil=1 (schedutil-snap, 2026-12-13): the CPU's DDR/LLCC vote follows the busiest core's busy
// time, never its clock, so a schedutil-lowered clock cannot lower it while a c0 or c1 core works (a 1785 MHz core at 100 % busy
// votes the top tier exactly as a 4320 MHz one), and its top tier is at or above every DDR level PianoA830 votes (the bus table's
// top, 18,597,656 kBps). The two clients never fight: DRV-2 composes the CPU overlay over the GPU's word (Sm8750Rpmh.c
// compose_word, peak = the higher, average = the sum; test_sm8750_rpmh.c), so either client's vote stands whatever the other's is.
static void testSchedutilCoexistence()
{
    constexpr uint64_t ms = 1000000;
    // Busy only: either cluster's busiest core at 50 % or more is the top tier at once; the fence waits of a schedutil CPU
    // (busy under 20 %) end it only after the 960 ms down hold.
    for (const int32_t c0 : {0, 500, 1000})
        for (const int32_t c1 : {0, 500, 1000}) {
            cpuicc::Demand demand;
            const int32_t busiest = c0 > c1 ? c0 : c1;
            const uint32_t want = demand.update(1 * ms, true, true, busiest, uint32_t(c0 + c1), false);
            assert(want == (busiest >= 500 ? cpuicc::kPeakKBps[2] : 0u));
        }
    cpuicc::Demand demand;
    assert(demand.update(1 * ms, true, true, 1000, 1000, false) == 19046400);
    for (uint64_t t = 5; t < 960; t += 5) assert(demand.update(t * ms, true, true, 150, 150, false) == 19046400);
    assert(demand.update(966 * ms, true, true, 150, 150, false) == 0);
    // At or above every DDR level the GPU votes, in kBps and in the MC0/SH0 peak fields DRV-2 composes.
    auto db = fixture(4800000, 64);
    cpuicc::Path path;
    assert(path.discover(*db) == 0);
    for (unsigned level = 0; level < Sm8750DtDdrLevels; ++level) {
        assert(cpuicc::kPeakKBps[2] >= Sm8750DtDdrKbps[level]);
        for (const auto &r : path.resources) assert(r.peakField(cpuicc::kPeakKBps[2]) >= r.peakField(Sm8750DtDdrKbps[level]));
    }
    std::puts("PASS: CPU DDR/LLCC vote under schedutil: busy-driven (clock-independent) top tier for c0 or c1, at or above every GPU DDR level");
}

int main()
{
    testCpuPath();
    testPeakFields();
    testVoteAllowed();
    testSchedutilCoexistence();
}
