// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "AdspIpcc.h"
#include <PianoIrq.h>

namespace cdspirq {
constexpr uint32_t kPollMs = 20;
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

constexpr uint32_t sliceMs(uint32_t requested, bool edge)
{
    return edge && requested > kPollMs ? kPollMs : requested;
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
