// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "AdspIpcc.h"
#include <PianoIrq.h>

namespace cdspirq {
constexpr uint32_t kPollMs = 20;
// The armed edge's watchdog while nothing waits on it: the doorbell IRQ delivered every message so far (no missed
// doorbell in the guard's run) and no bridge send or close is being retried. pad2 Step 3.6.80, settled desktop idle
// 2026-12-20: the 20 ms watchdog was 47.6 wakes/s (9,136 in 192 s) with misses=0 since boot. A missed doorbell is
// still found within this bound (and PianoAdsp's own timeout drain hands CDSP IDs over), then the run drops the
// watchdog back to kPollMs until a doorbell is delivered again.
constexpr uint32_t kQuietWatchdogMs = 250;
constexpr uint32_t kDoorbells = adspipcc::kEvSmp2p | adspipcc::kEvGlink;
constexpr uint32_t kPolledBell = 1u << 6; // PianoAdsp's timeout drain found a CDSP receive ID
constexpr uint32_t kPoll = 1u << 7;
constexpr uint32_t kWatchdog = 1u << 8;

// The edge owner reads both switches before arming, independent of kext start order.
constexpr bool requested(bool cdspIrq, bool fastrpc, bool fastrpcIrq = true)
{
    return cdspIrq && (!fastrpc || fastrpcIrq);
}

struct GlinkWakes {
    uint64_t irq, recovered;

    void record(uint32_t bits, bool received)
    {
        if (bits & adspipcc::kEvGlink) __atomic_add_fetch(&irq, 1, __ATOMIC_RELAXED);
        else if (received && (bits & (kPoll | kPolledBell)))
            __atomic_add_fetch(&recovered, 1, __ATOMIC_RELAXED);
    }
};

constexpr bool shouldArm(bool edge, bool enabled, bool sharedLineLive, const pianoirq::MissGuard &guard)
{
    return edge && enabled && sharedLineLive && !guard.dead;
}

// quiet: the IRQ is armed, the miss guard's run is 0 and no bridge request is being retried (quietWatchdog()).
constexpr uint32_t sliceMs(uint32_t requested, bool edge, bool quiet = false)
{
    const uint32_t bound = quiet ? kQuietWatchdogMs : kPollMs;
    return edge && requested > bound ? bound : requested;
}

constexpr bool quietWatchdog(bool armed, const pianoirq::MissGuard &guard, bool bridgeRetrying)
{
    return armed && !guard.dead && guard.run == 0 && !bridgeRetrying;
}

constexpr uint32_t events(uint32_t pending, bool edge, bool armed, bool timedOut)
{
    if (!edge) return pending;
    if (!armed) return pending | kPoll;
    if (timedOut) return pending | kPoll | kWatchdog;
    return pending;
}

// Look for new work on either timeout path. A latched ID recovered by ADSP
// after our watchdog already serviced it must not count the same edge twice.
inline bool fellBack(pianoirq::MissGuard &guard, uint32_t bits, bool irq, bool progress)
{
    const bool missed = (bits & (kPolledBell | kWatchdog)) && progress;
    if (irq) guard.delivered();
    return !irq && missed && guard.miss();
}
}
