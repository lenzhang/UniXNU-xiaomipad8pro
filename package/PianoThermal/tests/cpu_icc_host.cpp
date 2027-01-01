// SPDX-License-Identifier: GPL-2.0-or-later
// The CPU clusters' part of the shared RPMh words, and PianoCpuIcc.cpp itself over a kernel of the test (cpu_icc_kernel).
#include "../../PianoPower/CpuIcc.h"
#include "Sm8750GpuLevels.h"
// The transport is test_sm8750_rpmh.c's and test_bandwidth.cpp's: here it says what it was sent and can refuse.
static int hostCpuIcc(const Sm8750RpmhIo *, const Sm8750RpmhRequest *, uint32_t, Sm8750RpmhResult *);
#define Sm8750RpmhCpuIcc hostCpuIcc
#include "../PianoCpuIcc.cpp"
#undef Sm8750RpmhCpuIcc
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

constexpr uint32_t kMid = 10944000, kTop = Sm8750BandwidthHighestPeak;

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

__attribute__((noinline)) static void testCpuPath()
{
    auto db = fixture(4000000);
    cpuicc::Path path;
    assert(path.discover(*db) == 0);
    uint32_t mask = 0;
    auto request = path.request(0, mask);
    assert(!request.count && !request.wait_mask && !mask);
    request = path.request(kMid, mask);
    assert(request.count == 4 && request.wait_mask == 0xa && mask == 0x6);
    assert(request.cmd[0].addr == 0x50008 && request.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 10944)); // MC0
    assert(request.cmd[1].addr == 0x5000c && request.cmd[1].data == Sm8750BcmCommand(1, 1, 0, 1));     // ACV
    assert(request.cmd[2].addr == 0x50000 && request.cmd[2].data == Sm8750BcmCommand(0, 1, 0, 1));     // SH1
    assert(request.cmd[3].addr == 0x50004 && request.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 2736));  // SH0
    request = path.request(kTop, mask);
    assert(request.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 0x3fff));
    assert(request.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 4761));
    db->snapshot[Sm8750CmdDbDataOffset + 24 * 3] = 'X';
    assert(path.discover(*db) == Sm8750RpmhNotFound);
    db = fixture(0);
    assert(path.discover(*db) == Sm8750RpmhCorrupt);
    std::puts("PASS: SM8750 CPU ICC path, the clusters' peaks and VCD order");
}

__attribute__((noinline)) static void testPeakFields()
{
    // SM8750 K90 aux example from test_sm8750_rpmh.c. Check CPU peak-only
    // X/Y encoding with both x4 scalings, not a fixed aggregate rate.
    auto db = fixture(4800000, 64);
    cpuicc::Path path;
    assert(path.discover(*db) == 0);
    uint32_t mask = 0;
    const auto vote = path.request(kTop, mask);
    assert(vote.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 15870));
    assert(vote.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 15870));
    for (const auto &r : path.resources) {
        assert(!r.peakField(0));
        assert(r.peakField(10944000) == (r.busWidth ? 9120u : 1u));
        assert(r.peakField(18597656) == (r.busWidth ? 15498u : 1u));
        assert(r.peakField(kTop) == (r.busWidth ? 15870u : 1u));
        assert(r.peakField(UINT32_MAX) == (r.busWidth ? 16383u : 1u));
    }
    std::puts("PASS: CPU peak and withdrawal fields with SM8750 command DB scaling");
}

__attribute__((noinline)) static void testVoteAllowed()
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
    std::puts("PASS: SM8750 CPU ICC voteAllowed hard conditions");
}

// A cluster at its top clock asks for no less than any DDR level PianoA830 votes, so the higher of the two peaks, which is what DRV-2
// composes (Sm8750Rpmh.c compose_word), never falls because the GPU's word goes.
__attribute__((noinline)) static void testTopCoversTheGpu()
{
    auto db = fixture(4800000, 64);
    cpuicc::Path path;
    assert(path.discover(*db) == 0);
    for (const unsigned cluster : {0u, 1u}) {
        const uint32_t top = Sm8750ClusterMemoryKbps(cluster, cluster ? 4320000 : 3532800);
        for (unsigned level = 0; level < Sm8750DtDdrLevels; ++level) {
            assert(top >= Sm8750DtDdrKbps[level]);
            for (const auto &r : path.resources) assert(r.peakField(top) >= r.peakField(Sm8750DtDdrKbps[level]));
        }
    }
    std::puts("PASS: a cluster's top clock covers every GPU DDR level");
}

// ---- PianoCpuIcc.cpp
namespace bus = pianothermal::cpuBus;
static std::unique_ptr<Sm8750CmdDb> memory;
static std::vector<uint8_t> rsc(0x10000);
void *host::window(uint64_t base, uint32_t bytes)
{
    if (base == 0x16520000 && bytes == 0x10000) return rsc.data();
    assert(base == 0x81c60000 && bytes == Sm8750CmdDbBytes);
    return memory->snapshot;
}
static std::vector<uint32_t> sent;   // MC0's peak field, 0 for a withdrawal
static int refusal;
static unsigned tries;
static int hostCpuIcc(const Sm8750RpmhIo *io, const Sm8750RpmhRequest *request, uint32_t mask, Sm8750RpmhResult *result)
{
    assert(io && result && !host::spinning);
    ++tries;
    if (refusal) return refusal;
    assert(!request || (request->count == 4 && mask == 6));
    sent.push_back(request ? request->cmd[0].data & 0x3fff : 0);
    return 0;
}
static uint32_t clusterKbps[2];
static uint32_t peakOf(unsigned cluster) { assert(host::spinning && cluster < 2); return clusterKbps[cluster]; }
static void pass(unsigned ms)
{
    for (; ms; --ms) {
        host::now += 1000000;
        for (thread_call_t c : hostCalls)
            if (c && c->at <= host::now) {
                c->at = UINT64_MAX;
                c->function(nullptr, nullptr);
            }
    }
}
static uint32_t field(uint32_t mhz) { return mhz * 4; }   // MC0, 4 bytes wide, a unit of 4 MB/s: MB/s of a channel

__attribute__((noinline)) static void testModule()
{
    memory = fixture(4000000);
    // Before it runs every call is taken and does nothing; what start() could not get it gives back.
    bus::need(); bus::allow(false); bus::allow(true); bus::park(); bus::resume();
    assert(!bus::status().ready && !tries);
    for (unsigned at = 1; at <= 6; ++at) {
        host::allocations = 0;
        host::failAt = at;
        bus::start(peakOf);
        assert(!bus::status().ready && bus::status().error && !host::live && !tries);
    }
    host::failAt = 0;
    memory->snapshot[Sm8750CmdDbDataOffset + 24 * 3] = 'X';                    // no ACV in the command DB
    bus::start(peakOf);
    assert(!bus::status().ready && bus::status().error == Sm8750RpmhNotFound && !host::live);
    memory = fixture(4000000);

    clusterKbps[0] = clusterKbps[1] = 547 * 4000;
    bus::start(peakOf);
    assert(bus::status().ready && !bus::status().error);
    pass(1);
    assert(sent == std::vector<uint32_t>({field(547)}));

    // More after 8 ms, less after 64 ms, the higher cluster counts, and nothing is sent twice.
    sent.clear();
    clusterKbps[1] = 3187 * 4000;
    bus::need();
    pass(7);
    assert(sent.empty());
    pass(1);
    assert(sent == std::vector<uint32_t>({field(3187)}) && bus::status().appliedKBps == 3187 * 4000 && bus::status().changes == 2);
    clusterKbps[0] = 2092 * 4000;
    bus::need();
    pass(100);
    clusterKbps[1] = 547 * 4000;
    bus::need();
    for (unsigned i = 0; i < 63; ++i) { bus::need(); pass(1); }
    assert(sent.size() == 1);
    pass(1);
    assert(sent == std::vector<uint32_t>({field(3187), field(2092)}));

    // Heat withdraws it, for as long as it lasts; saying so at every pass sends nothing more.
    bus::allow(false);
    pass(1);
    assert(!sent.back() && sent.size() == 3 && !bus::status().requestedKBps);
    clusterKbps[1] = kTop;
    for (unsigned i = 0; i < 100; ++i) { bus::allow(false); bus::need(); pass(1); }
    assert(sent.size() == 3);
    bus::allow(true);
    pass(1);
    assert(sent.size() == 4 && sent.back() == 0x3fff);                         // at once: the clock has been there all along

    // Asleep it is withdrawn when park() returns, also over a pending rise, and stays so until resume().
    bus::park();
    assert(!sent.back() && sent.size() == 5 && !bus::status().parkFailures);
    bus::allow(true); bus::need();
    pass(200);
    assert(sent.size() == 5);
    clusterKbps[1] = 547 * 4000;
    bus::resume();
    pass(1);
    assert(sent.size() == 6 && sent.back() == field(2092));

    // A refusal is tried again every 64 ms, not at every pass; the last need is what goes out.
    refusal = Sm8750RpmhTimeout;
    clusterKbps[0] = kTop;
    bus::need();
    const unsigned before = tries;
    for (unsigned i = 0; i < 8 + 640; ++i) { bus::allow(true); bus::need(); pass(1); }
    assert(tries == before + 11 && bus::status().failures == 11 && bus::status().error == Sm8750RpmhTimeout);
    assert(bus::status().appliedKBps == 2092 * 4000 && bus::status().requestedKBps == kTop);
    clusterKbps[0] = 547 * 4000;
    bus::need();
    pass(64);
    refusal = 0;
    pass(64);
    assert(sent.size() == 7 && sent.back() == field(547) && !bus::status().error);
    refusal = Sm8750RpmhTimeout;
    bus::park();
    assert(bus::status().parkFailures == 1);
    refusal = 0;
    pass(64);
    assert(!sent.back() && sent.size() == 8);                                  // what sleep could not withdraw is withdrawn later
    std::puts("PASS: PianoCpuIcc.cpp: start and its failures, 8 ms up, 64 ms down, heat, sleep and refusals");
}

// The boot line's gears (W-540): they are in effect before the first vote, the read-out has them, and one line of the log says so.
__attribute__((noinline)) static void testLeftOut()
{
    assert(host::log.empty() && !bus::status().ddrSkipMhz && !bus::status().ddrMaxMhz && !Sm8750RpmhDdrLeftOut(nullptr, nullptr));
    memory = fixture(4800000, 64);
    struct { uint32_t skip, max, skipUsed, maxUsed; const char *line; } rows[] = {
        {4761, 0, 4761, 0, "skip=4761 max=0 MHz"}, {4000, 4224, 0, 4224, "skip=0 max=4224 MHz"}, {4000, 0, 0, 0, "skip=0 max=0 MHz"}};
    for (const auto &row : rows) {
        host::ddrSkip = row.skip;
        host::ddrMax = row.max;
        host::log.clear();
        bus::start(peakOf);
        const auto status = bus::status();
        assert(status.ddrSkipMhz == row.skipUsed && status.ddrMaxMhz == row.maxUsed);
        assert(host::log.find(row.line) != std::string::npos && std::count(host::log.begin(), host::log.end(), '\n') == 1);
    }
    std::puts("PASS: the gears of the DRAM that the boot line leaves out");
}

int main()
{
    testCpuPath();
    testPeakFields();
    testVoteAllowed();
    testTopCoversTheGpu();
    testModule();
    testLeftOut();
}
