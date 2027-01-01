// SPDX-License-Identifier: GPL-2.0-or-later
// Frame info for CoreAnimation's heartbeat (native-gop-display-frame-info=1|2, default 1; docs/drivers/native-gop-display.md).
//
// Decoded on 27.3 (QuartzCore 1223.20.4): WindowServer's heartbeat on this display is two CADisplayTimers (IOMFBServer's timer
// branch). Each tick calls IOMFBDisplay::timing_reference and CADisplayTimerAlignPhase, then renders. The reference is fed by one
// function only, IOMFBDisplay::add_timing, called from IOMFBServer::frame_info_callback with a swap's Presentation_time (or a
// nonzero Vbl_FrameTime). add_timing drops a time later than now, counts whole periods since the previous time, publishes time and
// count, and averages the measured period when it is within 1/16 of the mode's. Without a frame-info schema the callback is never
// registered: the timers free-run on the Mac clock at the mode's 120.0000 Hz against a panel at 119.9984 Hz (a beat of about ten
// minutes, in which a swap misses the next heartbeat for a third to a half of the time).
//
// So each new-surface flip reports the time the display worker saw its latch, moved by a phase:
//   phase <= 0: latch + phase (never after the latch);
//   phase > 0:  latch + phase - one period (the same point of the grid, one period back: a time in the future is refused).
// The heartbeat then sits `phase` after every latch, where the swap's completion is already visible to can_update_.
// A swap that was not flipped (copied, re-shown, undrawn) reports nothing, as before: no time is made up.
//
// Min_FrameTime is the earliest time of the next frame: the reported time plus one period of the rate the swap was shown at.
// QuartzCore (IOMFBServer::forward_frame_info_callback) keeps the difference as -[CAWindowServerDisplay minimumFrameTime]. The Metal
// plugin's free wakeup spaces WindowServer's updates by it and takes 1/120 s when it is 0, whatever the mode. Max_FrameTime is not
// offered: with both, SkyLight (SLCADisplay::evaluate_vrr) takes the panel for one of variable rate.
// Classic transport (its first five keys) adapted from yzddmr6/onepluspad-2pro-macos
// drivers/soc/display/NativeGopDisplay/GopFrameInfo.h (BSD-2-Clause-Patent).
#pragma once
#include <stdint.h>

namespace gopframeinfo {

constexpr uint32_t kCount = 6, kSplit = 0x80000000u;
inline constexpr const char *kNames[kCount] = {
    "Presentation_time", "Presentation_delta", "Requested_presentation", "Flags", "CA_mode", "Min_FrameTime",
};
enum : uint32_t { kOff = 0, kContinuous = 1, kAbsolute = 2 };   // the clock of the reported time
constexpr int32_t kPhaseDefaultUs = 0, kPhaseMinUs = -4000, kPhaseMaxUs = 4000;   // 0: the rate's own, ratePhaseUs

// The phase decides how long before a latch WindowServer's beat comes, and so whether a picture is ready for the next refresh. Measured
// with injected touches, touch to picture (W-494): at 120 Hz with 500 an app's picture was 1.8 ms too late for the next refresh and
// waited for the one after it, 20 ms; with -3000 15 to 17 ms, windows and animations as before. At 60 Hz -3000 is worse (29 ms, 25 with
// 500), at 144 Hz both are the same.
constexpr int32_t ratePhaseUs(int32_t set, uint32_t hz) { return set ? set : hz == 120 ? -3000 : 500; }

constexpr bool validMode(uint32_t mode) { return mode <= kAbsolute; }
// machdep.native_gop_frame_info_send (root, 0|1; boot arg native-gop-display-frame-info-send, default 1), the same-boot control and
// the live kill switch: with 0 a flipped swap reports nothing, exactly like a swap that was not flipped (the schema stays
// published: WindowServer asked for it when it opened the display). Booted with 0, no time ever reaches add_timing and the timers
// free-run at the mode's 120.0000 Hz from their start phase, as without the arg: today's heartbeat. Set to 1, the next flipped
// swap's time locks them (add_timing counts whole periods since its last time). Set back to 0 after a lock, they keep the last
// reference and the averaged (panel) period, so they drift only slowly: that arm is not today's beat; the phase sysctl sweeps
// the heartbeat across the period instead.
constexpr bool validSend(int64_t value) { return value == 0 || value == 1; }
constexpr bool validPhaseUs(int64_t us) { return us >= kPhaseMinUs && us <= kPhaseMaxUs; }
// The internal panel's verified 120 Hz scanout, with completion at the worker's end (the latch).
constexpr bool enabled(uint32_t mode, unsigned abi, bool internal, uint32_t modeHz, uint32_t publishedHz, bool contract, bool flip,
                       bool deferred, bool hardwarePair)
{
    return mode != kOff && validMode(mode) && abi == 2 && internal && modeHz == 120 && publishedHz == 120 && contract && flip &&
           deferred && !hardwarePair;
}
// The USB-C display, at its own rate: each of its pictures is WindowServer's surface, and its swap completes once the output latched it
// (NativeGopDisplay runDpJob). Without this its updates are spaced by the plugin's 1/120 s, whatever the display's rate (W-511).
constexpr bool enabledExternal(uint32_t mode, unsigned abi, bool physical, bool deferred)
{
    return mode != kOff && validMode(mode) && abi == 2 && physical && deferred;
}
constexpr uint32_t kTags = (1u << kCount) - 1;

// Selector 74 (supported_frame_info): the count, and the name at index.
inline bool enumerate(unsigned index, unsigned *count, char *name, unsigned *flags)
{
    if (!count || !name || !flags)
        return false;
    *count = kCount;
    *flags = 0;
    for (unsigned i = 0; i < 64; ++i)
        name[i] = 0;
    if (index >= *count)
        return false;
    for (unsigned i = 0; kNames[index][i]; ++i)
        name[i] = kNames[index][i];
    return true;
}

// The time to report for a latch seen at `latch` (clock ticks), one refresh period of `period` ticks, a phase of `phase` ticks.
// Never after the latch; 0 (nothing to report) without a latch or when the result would not be a positive time.
constexpr uint64_t stamp(uint64_t latch, uint64_t period, int64_t phase)
{
    if (!latch || !period)
        return 0;
    const int64_t back = phase > 0 ? phase - int64_t(period) : phase;
    if (back > 0 || uint64_t(-back) >= latch)
        return 0;
    return latch - uint64_t(-back);
}

// The time the completing swap hands to notify_swap_done_gated: its stamp while sending, else 0 (nothing is sent for it).
constexpr uint64_t reported(bool send, uint64_t latch, uint64_t period, int64_t phase)
{
    return send ? stamp(latch, period, phase) : 0;
}

struct Packet {
    uint64_t args[2 + 2 * kCount] = {};
    unsigned count = 0;
};
// Classic type-3 async result. Echo optional mask bits and serialize the
// requested known words only. Bit 31 requests low and high halves.
inline Packet pack(uint32_t mask, uint32_t swap, uint64_t time, uint64_t previous,
                   uint64_t requested = 0, uint64_t flags = 0, uint64_t caMode = 0, uint64_t period = 0)
{
    Packet p;
    p.args[0] = mask;
    p.args[1] = swap;
    p.count = 2;
    const uint64_t words[] = {time, previous && time >= previous ? time - previous : 0, requested, flags, caMode,
                              time && period ? time + period : 0};
    for (unsigned bit = 0; bit < kCount; ++bit) {
        if (!(mask & (1u << bit)))
            continue;
        const uint64_t value = words[bit];
        if (mask & kSplit) {
            p.args[p.count++] = uint32_t(value);
            p.args[p.count++] = uint32_t(value >> 32);
        } else {
            p.args[p.count++] = value;
        }
    }
    return p;
}

// Work loop: the completing swap's time until notify_swap_done_gated asks for it. Swap ID 0 is a valid ID.
struct Pending {
    uint32_t swap = 0;
    uint64_t time = 0, absoluteLatch = 0, period = 0;   // period: one refresh at the rate this swap was shown at
    uint64_t take(uint32_t expected, uint64_t *latch = nullptr, uint64_t *refresh = nullptr)
    {
        const bool matches = swap == expected;
        const uint64_t result = matches ? time : 0;
        if (latch)
            *latch = matches ? absoluteLatch : 0;
        if (refresh)
            *refresh = matches ? period : 0;
        time = absoluteLatch = period = 0;
        return result;
    }
};
struct Stats {
    uint64_t queries = 0, masks = 0, badMasks = 0, stamped = 0, unstamped = 0, packets = 0, sendErrors = 0, notAdvancing = 0;
    uint64_t noPort = 0;  // packets not sent because reference word 0 had no wake port (the kernel would report success anyway)
    uint64_t held = 0;   // latched swaps not reported because machdep.native_gop_frame_info_send was 0 (also in unstamped)
};

// IOUserClient::sendAsyncResult64WithOptions masks the two flag bits in reference word 0 and silently sends nothing for zero.
constexpr bool hasAsyncPort(uint64_t reference) { return (reference & ~uint64_t(3)) != 0; }
#define GOP_FRAME_INFO_STATS_FORMAT \
    "frame info: mode %u phase %d us send %u; since boot %llu schema queries, %llu masks (%llu refused), %llu swaps " \
    "reported with their latch, %llu without one (not flipped or send 0: nothing sent; %llu latched while send 0), " \
    "%llu packets, %llu send errors, %llu times that did not advance, %llu no port\n"

}  // namespace gopframeinfo
