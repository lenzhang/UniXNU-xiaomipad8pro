// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from drivers/board/erhai/touch/tests/{irq,wake}.cpp. On Piano
// the edge rises, raw status latches, and the PDC wake bit stays clear.
#include "TouchWake.h"
#include "Se2Bus.h"
#include "../common/PianoIrq.h"
#include <cassert>
#include <cstdio>

using namespace pianotouch;

struct Controller {
    TouchWakeMachine machine;
    uint64_t now = 10;
    unsigned pending = 0, frames = 0, uploads = 0, sleeps = 0;
    bool summary = true;
    bool armed = false, failed = false, race = false, quiet = false;
    FrameResult next = FrameResult::usable;

    uint64_t timeMs() const { return now; }
    bool quiescing() const { return quiet; }
    void onSleep() { ++sleeps; armed = false; }
    void maskAndClearIrq() { armed = false; if (pending) --pending; }
    bool irqLive() const { return summary; }
    bool irqLatched() const { return pending != 0; }
    void armIrq() { armed = true; if (race) { ++pending; race = false; } }
    bool reloadFirmware() { assert(!armed); ++uploads; return !failed; }
    uint32_t readAnnounced() { assert(!armed); ++frames; machine.recovery.observed(next); return 0; }
    unsigned step(bool sleep = false, bool live = true) { summary = live; return machine.step(*this, sleep); }
};

int main() {
    using namespace pianoirq::tlmm;
    static_assert(pianoirq::intid(pianoirq::kSpiTlmmSummary) == 240);
    static_assert(kGpio[kIrq] == 162 && !reserved(162));
    static_assert(kGpio[kMiso] == 40 && kGpio[kCs] == 43 && reserved(48));
    constexpr auto masked = intrCfg(~0u, Trigger::rising, false);
    constexpr auto armed = intrCfg(masked, Trigger::rising, true);
    static_assert(targetsKpss(armed) && (armed & kCfgDetectMask) == (1u << kCfgDetectShift));
    static_assert((armed & kCfgPolarity) != 0 && (armed & kCfgRawStatus) != 0 && !(armed & kCfgWakeupEnable));
    static_assert((armed ^ masked) == kCfgEnable && intrCfg(armed, Trigger::rising, false) == masked);
    Controller t;
    assert(t.step() == 60000 && t.armed && !t.frames);
    assert(t.step(true) == 60000 && !t.armed);
    assert(t.step(true) == 60000 && t.sleeps == 1 && !t.frames);
    t.pending = 4;  // pre-reset stale latch, three new frames
    t.race = true;
    assert(t.step() == 0 && t.frames == 3 && t.uploads == 1 && t.armed);
    assert(t.step() == 60000 && t.frames == 4 && !t.pending);
    t.pending = 11;
    assert(t.step() == 2 && t.frames == 12 && t.pending == 3 && !t.armed);
    assert(t.step() == 60000 && t.frames == 15 && t.armed);
    t.pending = 4;
    t.next = FrameResult::watchdog;
    assert(t.step() == 2 && t.frames == 19 && !t.armed);
    t.failed = true;
    assert(t.step() == 1500 && t.uploads == 2 && !t.armed);
    t.now += 1499;
    assert(t.step() == 1 && t.uploads == 2);
    ++t.now;
    t.failed = false;
    assert(t.step() == 60000 && t.uploads == 3 && t.armed);
    assert(t.machine.wakes == 1 && t.machine.reloadFailures == 1 && t.machine.reloads == 2);
    Controller noSummary;
    assert(noSummary.step(false, false) == 20 && !noSummary.armed && !noSummary.frames);
    noSummary.pending = 1;
    assert(noSummary.step(false, false) == 20 && noSummary.frames == 1);
    puts("PASS: rising latch, sleep, arm race, bounded drain, watchdog, retry and missing summary");
}
