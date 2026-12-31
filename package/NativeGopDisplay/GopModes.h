// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "GopRefresh.h"

namespace gopmodes {

// Backing pixels, in the order of the display override. Piano's eighth is
// 400 x 267. Rounding to integral points first loses a row at odd eighths.
constexpr unsigned kPanelEighths[] = {9, 8, 7, 6, 5};
constexpr unsigned kPanelSizeCount = sizeof kPanelEighths / sizeof kPanelEighths[0];

constexpr unsigned kColorID = 100, kTimingID = 1000;
constexpr bool wantsPair(uint32_t option, unsigned abi, bool external, unsigned bootHz, bool builtin, bool direct)
{
    return option == 1 && abi == 2 && !external && bootHz == 120 && (builtin || !direct);
}

constexpr bool readyPair(bool requested, bool dpuReady, unsigned verifiedHz)
{
    return requested && dpuReady && verifiedHz == 120;
}

struct Timing {
    unsigned id, hz;
};
// The rates System Settings and Piano Monitor offer, the preferred one first. The stock group's 50, 48 and 30 Hz are its video and
// still-picture rates and stay with the driver.
constexpr Timing kTimings[] = {{kTimingID, 120}, {kTimingID + 1, 60}, {kTimingID + 2, 144}, {kTimingID + 3, 90}};
constexpr unsigned kMaxTimings = sizeof kTimings / sizeof kTimings[0];
// The timings of 50, 48 and 30 Hz that earlier versions offered. WindowServer may still have one saved, and QuartzCore ends it on any
// error: a saved one selects the preferred rate.
constexpr unsigned kLastRetiredID = kTimingID + 6;

constexpr unsigned count(bool paired, bool native = false) { return paired ? (native ? kMaxTimings : 2) : 1; }
constexpr Timing timing(bool paired, unsigned fixedHz, unsigned index)
{
    return paired ? kTimings[index] : Timing{kTimingID, fixedHz};
}

// What IOMobileFramebufferGetDigitalOutMode asks [binary, 26C91]: get_block 0x41, 44 bytes, of which it hands on the word at 4 (colour
// id) and the one at 8 (timing id), in the order of set_digital_out_mode.
constexpr unsigned kOutModeBlock = 0x41, kOutModeSize = 44;

constexpr unsigned indexOf(unsigned hz)
{
    for (unsigned i = 0; i < kMaxTimings; ++i)
        if (kTimings[i].hz == hz)
            return i;
    return 0;
}

enum class Action { badColor, badTiming, unchanged, change };
struct Selection {
    Action action;
    unsigned index = 0;
};

constexpr Selection select(bool paired, unsigned activeHz, unsigned color, unsigned id, bool native = false)
{
    if (color != kColorID)
        return {Action::badColor};
    if (paired && native && id >= kTimingID + kMaxTimings && id <= kLastRetiredID)
        id = kTimings[0].id;
    for (unsigned i = 0; i < count(paired, native); ++i) {
        const Timing candidate = timing(paired, activeHz, i);
        if (candidate.id == id)
            return {candidate.hz == activeHz ? Action::unchanged : Action::change, i};
    }
    return {Action::badTiming};
}

enum class Presentation { online, disconnected, quarantined };

// Wait releases the family gate. Keep one owner across power waits, and
// let each following request observe the preceding request's actual result.
template <class Status, class Wait, class Wake, class Run>
Status serialize(bool &active, const bool &closing, Status offline, Wait wait, Wake wake, Run run)
{
    while (active && !closing)
        wait();
    if (closing)
        return offline;
    active = true;
    const Status result = run();
    active = false;
    wake();
    return result;
}

// QuartzCore calls abort() on any error for a built-in display (IOMFBDisplay::update_framebuffer_locked [binary, 26B131]). WindowServer
// then starts again, asks for the panel's highest rate and aborts again. With keepOldMode (the built-in panel) a request that left the
// old mode running and verified therefore answers success; the caller sees from the unchanged rate that it was refused, and publishes it.
template <class Status, class Latch, class Commit, class Disconnect>
Status switchMode(unsigned index, unsigned previousHz, Status success, Status aborted, Status offline,
                  Status notReady, Latch latch, Commit commit, Disconnect disconnect, bool keepOldMode = false)
{
    const unsigned hz = kTimings[index].hz;
    unsigned verified = 0;
    const Status result = latch(hz, verified);
    if (result == notReady)   // power or colour deferred the request before any timing store
        return keepOldMode ? success : result;
    if (result == success && verified == hz) {
        if (hz != previousHz)
            commit(index);
        return success;
    }
    const bool rolledBack = result == aborted && verified == previousHz;
    if (rolledBack && keepOldMode)
        return success;
    disconnect(rolledBack ? Presentation::disconnected : Presentation::quarantined);
    return rolledBack ? aborted : offline;
}

constexpr uint64_t modeDeadline(uint64_t due, uint64_t now, uint64_t period)
{
    return due ? goprefresh::nextDeadline(0, now, period) : 0;
}

// The hardware still scans at 120 Hz. Cap promotion of new swaps at the
// software rate, including submissions and immediate completion callbacks.
struct PresentationPace {
    uint64_t nextSwap = 0;

    uint64_t deferUntil(uint64_t now) const { return now < nextSwap ? nextSwap : 0; }
    void didProgram(uint64_t now, uint64_t period) { nextSwap = now + period; }
};

}  // namespace gopmodes
