// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../PianoPower/CpuIcc.h"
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

int main()
{
    testCpuPath();
    testPeakFields();
    testVoteAllowed();
}
