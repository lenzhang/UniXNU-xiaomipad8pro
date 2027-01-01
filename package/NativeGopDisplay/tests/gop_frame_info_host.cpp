// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of GopFrameInfo.h (native-gop-display-frame-info): schema, packet, hand-off, the reported time, and a model of the
// 27.3 consumer (IOMFBDisplay::add_timing + the heartbeat timer's phase alignment) fed by a 119.9984 Hz panel.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "GopFrameInfo.h"

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

using namespace gopframeinfo;

static void testSchema()
{
    CHECK(validMode(0) && validMode(1) && validMode(2) && !validMode(3));
    CHECK(validPhaseUs(kPhaseDefaultUs) && ratePhaseUs(kPhaseDefaultUs, 120) == -3000);   // W-494: the beat comes earlier at 120 Hz alone
    for (uint32_t hz : {60u, 90u, 144u}) CHECK(ratePhaseUs(kPhaseDefaultUs, hz) == 500);
    for (uint32_t hz : {60u, 120u}) CHECK(ratePhaseUs(500, hz) == 500 && ratePhaseUs(-4000, hz) == -4000);   // what root sets counts
    CHECK(validPhaseUs(0) && validPhaseUs(500) && validPhaseUs(-4000) && validPhaseUs(4000) && !validPhaseUs(4001) && !validPhaseUs(-4001));
    CHECK(enabled(1, 2, true, 120, 120, true, true, true, false) && enabled(2, 2, true, 120, 120, true, true, true, false));
    CHECK(!enabled(0, 2, true, 120, 120, true, true, true, false));    // off
    CHECK(!enabled(3, 2, true, 120, 120, true, true, true, false));
    CHECK(!enabled(1, 1, true, 120, 120, true, true, true, false));    // 27.0.1 layout
    CHECK(!enabled(1, 2, false, 120, 120, true, true, true, false));   // the display that is only memory (piano-dp-fake)
    for (uint32_t mode : {1u, 2u}) CHECK(enabledExternal(mode, 2, true, true));   // the USB-C display, whatever its rate (W-511)
    CHECK(!enabledExternal(0, 2, true, true) && !enabledExternal(3, 2, true, true) && !enabledExternal(1, 1, true, true));
    CHECK(!enabledExternal(1, 2, false, true) && !enabledExternal(1, 2, true, false));
    CHECK(!enabled(1, 2, true, 60, 60, true, true, true, false) && !enabled(1, 2, true, 120, 60, true, true, true, false));
    CHECK(!enabled(1, 2, true, 120, 120, false, true, true, false));   // no refresh contract
    CHECK(!enabled(1, 2, true, 120, 120, true, false, true, false));   // copies
    CHECK(!enabled(1, 2, true, 120, 120, true, true, false, false));   // completion before the latch
    CHECK(!enabled(1, 2, true, 120, 120, true, true, true, true));     // dynamic 60/120
    unsigned count = 9, flags = 9;
    char name[64];
    std::memset(name, 'x', sizeof name);
    CHECK(enumerate(0, &count, name, &flags) && count == 6 && flags == 0 && !std::strcmp(name, "Presentation_time"));
    CHECK(enumerate(1, &count, name, &flags) && !std::strcmp(name, "Presentation_delta"));
    CHECK(!enumerate(6, &count, name, &flags) && count == 6 && name[0] == 0);
    CHECK(!enumerate(0, nullptr, name, &flags) && !enumerate(0, &count, nullptr, &flags) && !enumerate(0, &count, name, nullptr));

}

static void testPacket()
{
    const uint64_t t = 0x0000001234567890ull, prev = t - 200000;
    Packet p = pack(0x40000003u, 77, t, prev);
    CHECK(p.count == 4 && p.args[0] == 0x40000003u && p.args[1] == 77 && p.args[2] == t && p.args[3] == 200000);
    p = pack(kSplit | 1, 0, t, 0);
    CHECK(p.count == 4 && p.args[0] == 0x80000001u && !p.args[1] && p.args[2] == 0x34567890u && p.args[3] == 0x12u);
    CHECK(!pack(2, 5, t, 0).args[2] && !pack(2, 5, prev, t).args[2]);
}

static void testHandoff()
{
    Pending p{0, 500};
    CHECK(p.take(1) == 0 && p.take(0) == 0);                  // a mismatch consumes it
    p = {0, 500};
    CHECK(p.take(0) == 500 && p.take(0) == 0);                // swap ID 0
}

static void testRelbufInfo()
{
    constexpr uint64_t presented = 0x1234567890ull, requested = 0xfedcba9876ull, latch = 0x9034567890ull;
    const char *names[] = {"Presentation_time", "Presentation_delta", "Requested_presentation", "Flags", "CA_mode", "Min_FrameTime"};
    for (unsigned index = 0; index < 7; ++index) {
        unsigned count = 0, flags = 9;
        char name[64];
        std::memset(name, 'x', sizeof name);
        CHECK(enumerate(index, &count, name, &flags) == (index < 6));
        CHECK(count == 6 && flags == 0);
        char expected[64] = {};
        if (index < 6)
            std::strcpy(expected, names[index]);
        CHECK(std::memcmp(name, expected, sizeof name) == 0);
    }
    for (unsigned mask = 0; mask < 64; ++mask) {
        for (unsigned split : {0u, kSplit}) {
            const uint64_t values[] = {presented, 200000, requested, 42, 0, presented + 400000};
            uint64_t expected[14] = {mask | split, 21};
            unsigned count = 2;
            for (unsigned bit = 0; bit < 6; ++bit) {
                if (mask & (1u << bit)) {
                    if (!split) { expected[count++] = values[bit]; continue; }
                    expected[count++] = uint32_t(values[bit]);
                    expected[count++] = values[bit] >> 32;
                }
            }
            const auto packet = pack(mask | split, 21, presented, presented - 200000, requested, 42, 0, 400000);
            CHECK(packet.count == count);
            CHECK(std::memcmp(packet.args, expected, count * sizeof(uint64_t)) == 0);
        }
    }
    uint64_t absolute = 0;
    Pending swap{21, presented, latch};
    CHECK(swap.take(21, &absolute) == presented && absolute == latch);
    CHECK(swap.take(21, &absolute) == 0 && absolute == 0);
    swap = {21, presented, latch};
    CHECK(swap.take(20, &absolute) == 0 && absolute == 0);
    CHECK(swap.take(21, &absolute) == 0 && absolute == 0);
}

// What the Metal plugin's free wakeup makes of our packets. QuartzCore: minimumFrameTime = Min_FrameTime - Presentation_time, 0
// without the key. The plugin (DirectMetal, patch 0019, wakeRefreshOf and wakeNext): 0 is taken for 1/120 s; before the last update's
// start + a refresh - 0.5 ms it answers the earlier of that and the refresh grid, later the least that is 1.25 refreshes + 1 ms past the
// start. SkyLight adds 0.5 ms and draws when the last start is 1.25 of the mode's frames before that, else asks again then.
static double wokenEvery(uint32_t hz, bool &onGrid)
{
    const uint64_t period = 24000000ull / hz, presented = 0x1234567890ull;
    Pending swap{7, presented, presented, period};
    uint64_t kept = 0, minimum = 0;
    CHECK(swap.take(7, nullptr, &kept) == presented && kept == period && !swap.period);
    const Packet p = pack(kTags, 7, presented, presented - period, 0, 0, 0, kept);
    for (unsigned index = 0, count = 0, flags = 0; index < kCount; ++index) {
        char name[64];
        CHECK(enumerate(index, &count, name, &flags) && std::strcmp(name, "Max_FrameTime"));
        if (!std::strcmp(name, "Min_FrameTime"))
            minimum = p.args[2 + index] - presented;
    }
    const double refresh = minimum ? minimum / 24e6 : 1.0 / 120, frame = 1.0 / hz, wake = 0.0005, first = 100 + wake;
    double start = first, now = start + 0.001;
    unsigned updates = 0;
    onGrid = true;
    while (updates < 2000) {
        const double grid = 100 + (std::floor((now - 100) / frame) + 1) * frame, due = start + refresh - wake;
        const double answer = now < due ? std::fmin(due, grid) : std::fmax(now, start + 1.25 * refresh + 0.001);
        if (start < answer + wake - 1.25 * frame) {
            start = now;
            now += 0.001;
            ++updates;
            onGrid = onGrid && std::fabs(std::remainder(start - 100 - wake, frame)) < 0.0002;
        } else {
            now = std::fmax(answer + wake, now) + 0.00005;   // the timer's own latency
        }
    }
    return (start - first) / updates;
}

static void testFreeWakeup()
{
    for (uint32_t hz : {60u, 90u, 120u, 144u}) {
        bool onGrid = false;
        CHECK(std::fabs(wokenEvery(hz, onGrid) * hz - 1) < 0.001);   // one update a refresh at every rate of the panel
        CHECK(onGrid);
    }
    CHECK(!pack(kTags, 1, 5000, 0).args[2 + 5]);   // no period, no minimum
    CHECK(!pack(kTags, 1, 0, 0, 0, 0, 0, 200000).args[2 + 5]);
    static_assert(2 + 2 * kCount <= 16, "IOKit's kMaxAsyncArgs");
}

static void testStamp()
{
    const uint64_t P = 200000, L = 1000000000ull;             // 24 MHz ticks: 8.33 ms
    CHECK(stamp(L, P, 0) == L);                               // the latch itself
    CHECK(stamp(L, P, -2400) == L - 2400);                    // before the latch
    CHECK(stamp(L, P, 12000) == L + 12000 - P);               // 0.5 ms after a latch: the same grid point one period back
    CHECK(stamp(L, P, int64_t(P)) == L);                      // a whole period is the latch
    for (int64_t phase : {int64_t(-96000), int64_t(-1), int64_t(0), int64_t(1), int64_t(12000), int64_t(96000)}) {
        const uint64_t s = stamp(L, P, phase);
        CHECK(s && s <= L && L - s < P + 96001);              // never in the future
        CHECK((int64_t(s) - int64_t(L) - phase) % int64_t(P) == 0);   // on the grid latch + phase
        CHECK(stamp(L + P, P, phase) == s + P);               // consecutive latches: consecutive times
    }
    CHECK(stamp(0, P, 0) == 0 && stamp(L, 0, 0) == 0 && stamp(100, P, -100) == 0 && stamp(100, P, 12000) == 0);
    CHECK(stamp(L, P, int64_t(P) + 1) == 0);                  // more than a period ahead: refused
}

// The consumer (decoded IOMFBDisplay::add_timing): drops a time after now; n = round(delta / nominal); publishes the time; averages
// delta / n (up to 256 samples, then exponentially) when within nominal / 16. The heartbeat timer aligns to the last time and
// that period.
struct Consumer {
    double nominal, last = 0, sum = 0, period;
    unsigned samples = 0, refused = 0;
    explicit Consumer(double n) : nominal(n), period(n) {}
    void add(double t, double now)
    {
        if (t > now) {++refused; return;}
        if (last == 0) {last = t; return;}
        if (last >= t) return;
        const double n = std::round((t - last) / nominal);
        if (n == 0) return;
        const double per = (t - last) / n;
        last = t;
        if (std::fabs(per - nominal) > nominal / 16) return;
        if (samples < 256) {sum += per; period = sum / ++samples;}
        else {sum = sum - sum / 256 + per; period = sum / 256;}
    }
    double tickAfter(double t) const { return last + std::ceil((t - last) / period) * period; }
};

static void testPhaseLock()
{
    const double nominal = 1.0 / 120, panel = 1.0 / 119.9984, tick = 1.0 / 24e6;
    const uint64_t P = 200000;
    for (int phaseUs : {-1000, 0, 500, 2000}) {
        Consumer ca(nominal);
        const int64_t phase = int64_t(phaseUs) * 24;
        double worst = 0, free0 = 0, freeMax = 0;
        unsigned sent = 0;
        uint64_t previous = 0;
        for (unsigned k = 1; k < 120 * 700; ++k) {            // 700 s: more than one whole beat of the free-running timer
            if (k % 2 && k % 1000 > 100) continue;            // a 60 /s stretch, with 120 /s bursts
            const double latch = 100 + k * panel, jitter = ((k * 2654435761u) >> 20 & 0xff) * 1e-6 / 4;   // worker wake-up: 0..64 us
            const uint64_t seen = uint64_t((latch + jitter) / tick);
            const uint64_t s = stamp(seen, P, phase);
            const Packet p = pack(3, k, s, previous);
            CHECK(p.count == 4);
            previous = s;
            ++sent;
            ca.add(s * tick, (seen + 240) * tick);            // delivered 10 us later
            // the next heartbeat after this latch, against the grid latch + phase
            const double next = ca.tickAfter(latch + 100e-6), want = latch + phaseUs * 1e-6;
            double off = std::fmod(next - want, panel);
            if (off > panel / 2) off -= panel;
            if (k > 600 && std::fabs(off) > worst) worst = std::fabs(off);
            // the free-running timer of today, same check
            double f = std::fmod(100 + std::ceil((latch - 100) / nominal) * nominal - latch, panel);
            if (k == 601) free0 = f;
            if (k > 601 && std::fabs(f - free0) > freeMax) freeMax = std::fabs(f - free0);
        }
        CHECK(ca.refused == 0 && sent > 40000);
        CHECK(std::fabs(1 / ca.period - 119.9984) < 0.05);    // the averaged period follows the panel (noisy by the wake-up jitter)
        CHECK(worst < 150e-6);                                // locked: within the worker's wake-up jitter for the whole run
        CHECK(freeMax > 7e-3);                                // today's timer sweeps (nearly) a whole period in the same time
    }
    // A time in the future is refused by the consumer: stamp never produces one.
    Consumer ca(nominal);
    ca.add(10.0, 9.999);
    CHECK(ca.refused == 1);
}

// machdep.native_gop_frame_info_send: 0 reports nothing for a latched swap (the consumer keeps its reference and its timer
// free-runs at the mode's period), 1 re-locks at the next flipped swap; the switch never makes a time in the future.
static void testSendSwitch()
{
    CHECK(validSend(0) && validSend(1) && !validSend(2) && !validSend(-1));
    const uint64_t P = 200000, L = 1000000000ull;
    for (int64_t phase : {int64_t(-24000), int64_t(0), int64_t(12000)}) {
        CHECK(reported(true, L, P, phase) == stamp(L, P, phase));
        CHECK(reported(false, L, P, phase) == 0);
        CHECK(reported(true, 0, P, phase) == 0 && reported(false, 0, P, phase) == 0);
    }
    // The same-boot A/B on the consumer model: 120 s locked, 120 s with send 0, 120 s locked again.
    const double nominal = 1.0 / 120, panel = 1.0 / 119.9984, tick = 1.0 / 24e6;
    const int64_t phase = 500 * 24;
    Consumer ca(nominal);
    uint64_t previous = 0, sent = 0, heldCount = 0;
    double lockedWorst = 0, offDrift = 0, offStart = 0;
    for (unsigned k = 1; k < 120 * 360; ++k) {
        const unsigned second = k / 120;
        const bool send = second < 120 || second >= 240;
        const double latch = 100 + k * panel;
        const uint64_t seen = uint64_t(latch / tick);
        const uint64_t s = reported(send, seen, P, phase);
        if (!send) ++heldCount;
        if (s) {
            const Packet p = pack(3, k, s, previous);
            CHECK(p.count == 4);
            CHECK(s * tick <= latch + 1e-9);   // never in the future
            previous = s;
            ++sent;
            ca.add(s * tick, (seen + 240) * tick);
        }
        const double next = ca.tickAfter(latch + 100e-6), want = latch + 500e-6;
        double off = std::fmod(next - want, panel);
        if (off > panel / 2) off -= panel;
        if (off < -panel / 2) off += panel;
        if ((second >= 10 && second < 120) || second >= 250)
            lockedWorst = std::fabs(off) > lockedWorst ? std::fabs(off) : lockedWorst;
        if (k == 120 * 121) offStart = off;
        if (second >= 121 && second < 240 && std::fabs(off - offStart) > offDrift) offDrift = std::fabs(off - offStart);
    }
    CHECK(ca.refused == 0 && heldCount == 120 * 120 && sent > 120 * 230);
    CHECK(lockedWorst < 50e-6);   // locked before the switch-off and again within 10 s after the switch-on
    // Held after a lock, the consumer keeps the panel's averaged period, not the nominal one: the drift over 120 s stays well under
    // a period, so that arm is "free-running at the last lock", not today's beat (the tablet A/B boots with send 0 for today's).
    CHECK(offDrift < panel / 4);
    // Booted with send 0: no time reaches the consumer, its timer runs at the nominal period from its start: today's beat, which
    // sweeps more than 7 ms against the panel in 700 s (as testPhaseLock's free-running check).
    Consumer cold(nominal);
    double coldStart = 0, coldDrift = 0;
    for (unsigned k = 1; k < 120 * 700; ++k) {
        const double latch = 100 + k * panel;
        CHECK(reported(false, uint64_t(latch / tick), P, phase) == 0);
        double f = std::fmod(cold.tickAfter(latch) - latch, panel);
        if (k == 1) coldStart = f;
        if (std::fabs(f - coldStart) > coldDrift) coldDrift = std::fabs(f - coldStart);
    }
    CHECK(cold.samples == 0 && cold.last == 0 && coldDrift > 7e-3);
}

// CADisplayLink quantization on a 120 Hz panel picks ProMotion intervals whose length is a whole
// number of half-refresh periods: 24, 30, 40, 48, 60, 80 and 120 Hz. A presented flip lands on the
// panel's latch grid (so 48/80 alternate 2,3 and 1,2 refresh periods); the phase-stamped times
// must still keep the consumer averaged at the panel's real period with no phase drift.
static void testProMotionRates()
{
    const double nominal = 1.0 / 120, panel = 1.0 / 119.9984, tick = 1.0 / 24e6;
    const uint64_t P = 200000;
    const double rates[] = {24, 30, 40, 48, 60, 80, 120};
    for (double hz : rates) {
        for (int phaseUs : {0, 500}) {
            Consumer ca(nominal);
            const int64_t phase = int64_t(phaseUs) * 24;
            uint64_t previous = 0, sent = 0, edge = 1;
            double worst = 0;
            const double ratio = 120.0 / hz;   // refresh periods between requested presents
            unsigned k = 0;
            while (k < 240 * 200) {           // 200 s at 120 Hz
                const double exact = 1 + k * ratio;
                const uint64_t wantEdge = uint64_t(std::llround(exact));
                if (edge < wantEdge) {
                    ++edge;
                    continue;                 // no flip at this refresh
                }
                const double latch = 100 + double(edge) * panel + ((k * 2654435761u) >> 20 & 0xff) * 1e-6 / 4;
                const uint64_t seen = uint64_t(latch / tick);
                const uint64_t s = stamp(seen, P, phase);
                const Packet p = pack(3, k + 1, s, previous);
                CHECK(p.count == 4);
                CHECK(s && s * tick <= latch + 1e-9);
                previous = s;
                ++sent;
                ca.add(s * tick, (seen + 240) * tick);
                const double next = ca.tickAfter(latch + 100e-6), want = latch + phaseUs * 1e-6;
                double off = std::fmod(next - want, panel);
                if (off > panel / 2) off -= panel;
                if (off < -panel / 2) off += panel;
                if (k > 600 && std::fabs(off) > worst) worst = std::fabs(off);
                ++k;
            }
            CHECK(ca.refused == 0 && sent > 200);
            CHECK(std::fabs(1 / ca.period - 119.9984) < 0.05);
            CHECK(worst < 150e-6);
        }
    }
}

static void testStatsFormat()
{
    CHECK(!hasAsyncPort(0) && !hasAsyncPort(1) && !hasAsyncPort(2) && !hasAsyncPort(3));
    CHECK(hasAsyncPort(4) && hasAsyncPort(0x1000) && hasAsyncPort(0x1001));
    Stats s;
    s.queries = 6;
    s.masks = 3;
    s.badMasks = 0;
    s.stamped = 3600;
    s.unstamped = 4;
    s.held = 2;
    s.packets = 3599;
    s.sendErrors = 1;
    s.notAdvancing = 1;
    s.noPort = 0;
    char line[512];
    const int length = std::snprintf(line, sizeof line, GOP_FRAME_INFO_STATS_FORMAT, 2, 500, 1, s.queries, s.masks, s.badMasks,
                                     s.stamped, s.unstamped, s.held, s.packets, s.sendErrors, s.notAdvancing, s.noPort);
    const char expected[] =
        "frame info: mode 2 phase 500 us send 1; since boot 6 schema queries, 3 masks (0 refused), 3600 swaps reported with "
        "their latch, 4 without one (not flipped or send 0: nothing sent; 2 latched while send 0), 3599 packets, 1 send errors, "
        "1 times that did not advance, 0 no port\n";
    CHECK(length == int(std::strlen(expected)) && !std::strcmp(line, expected));
}

int main()
{
    testSchema();
    testPacket();
    testHandoff();
    testRelbufInfo();
    testFreeWakeup();
    testStamp();
    testPhaseLock();
    testProMotionRates();
    testSendSwitch();
    testStatsFormat();
    std::printf("gop_frame_info_host: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
