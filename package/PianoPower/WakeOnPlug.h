// SPDX-License-Identifier: BSD-2-Clause-Patent
// wake-on-plug (2026-12-01 owner UX): plugging external power while the display is dark lights the display, the way iPad and
// Android do it. The request is IOPMrootDomain::requestUserActive, the API macOS itself uses for this: with a display wrangler
// it is wrangler->activityTickle (xnu iokit/Kernel/IOPMrootDomain.cpp); piano has no wrangler, so the kernel messages powerd
// with kIOPMMessageRequestUserActive and powerd makes the system user-active: the display comes back (the lock screen shows).
// It wakes the display without waking the system from real sleep: in S3 the request is not what does it - the charger attach is
// already a wake source when armed (piano-sleep-wake bit 4, USB-C), and that wake ends in a full wake with the display on.
// That behaviour stays unchanged: the display request only runs while the system is awake.
//
// Between the two there is the way into sleep (some seconds: the drivers go down one after another). The kernel's wake source is
// the CHANGE of the supply against what it reads at the freeze (k27 0206, piano_wake_baseline), so a plug on the way in is part of
// that baseline: no change follows, and only an unplug or a key wakes the tablet (measured 2026-12-30: 228 s, until the key).
// wopCancelsSleep() is the rule for it: such a plug cancels the sleep, as a wakeup event during suspend entry aborts it on Linux.
//
// The rules, host-tested (tests/wake_on_plug_host.cpp): the gate machdep.piano_power_wake_on_plug (default 1, boot argument
// piano-power-wake-on-plug=0 for off), attach edges only (a detach never wakes), the system awake, the display KNOWN dark (an
// unknown display is never guessed), the keyboard cover not closed (PianoKeyboard's piano-keyboard-hall 0), and at most one
// request per 10 s so a flapping cable cannot storm the display. The state is one word; the caller owns it.
#ifndef PIANO_POWER_WAKE_ON_PLUG_H
#define PIANO_POWER_WAKE_ON_PLUG_H
#include <stdint.h>

namespace pianopower {

enum WopEdge : int { kWopEdgeNone = 0, kWopEdgeSource = 1, kWopEdgePlan = 2 };
constexpr uint32_t kWopMinMs = 10000;   // the flapping cable's bound: one request per this long at most

struct WopInput {
  bool gate = false;         // machdep.piano_power_wake_on_plug
  int edge = kWopEdgeNone;   // the attach edge seen this pass: the charge link's source attach or the connector plan
  bool awake = true;         // the system is awake: no sleep handover, no shutdown in view (S3: the wake mask does it)
  bool attachedBeforeSleep = false;  // this source was already attached at the sleep handover: a wake resync is not a plug
  int display = -1;          // -1 unknown (no dark-idle block), 0 lit, 1 dark (the dark word of pianodark::Block)
  int lid = -1;              // -1 unknown (no PianoKeyboard service), 0 closed, 1 open (piano-keyboard-hall)
  uint64_t nowMs = 0;
};

struct WopState {
  uint64_t lastMs = 0;       // when the last request went out (0: none yet this boot)
};

inline const char *wopEdgeName(int e)
{
  return e == kWopEdgeSource ? "charge-link source attach" : e == kWopEdgePlan ? "connector plan consumer attach" : "none";
}

// The connector plan's own attach edge from its bytes: a fresh committed sample (valid), connected, and the power direction
// known with us the consumer (power 2): external power attached. A provider edge (power 1, our own sourced VBUS) and an
// unknown direction (power 0) are not plugs of external power. A source already attached at the sleep handover is remembered by
// the caller: its attach edge after a wake resync is not a new plug; a real detach clears that memory.
inline bool wopPlanConsumer(uint32_t valid, uint32_t connected, uint32_t power)
{
  return valid != 0 && connected != 0 && power == 2u;
}

// Whether a display wake is requested now, and what to say: the reason, or null for no. A request starts the rate-limit
// window (lastMs); a no leaves the state untouched. A clock that went backwards counts as elapsed: a re-sync is not a flap.
inline const char *wopDecide(const WopInput &in, WopState *st)
{
  if (!in.gate || in.edge == kWopEdgeNone || !in.awake) return nullptr;   // asleep or no edge: nothing to do
  if (in.display != 1) return nullptr;                                    // lit or unknown: nothing to light
  if (in.lid == 0) return nullptr;                                        // the cover is closed: must not wake
  if (in.attachedBeforeSleep) return nullptr;                             // a wake resync, not a detach -> attach
  if (st->lastMs && in.nowMs >= st->lastMs && in.nowMs - st->lastMs < kWopMinMs) return nullptr;
  st->lastMs = in.nowMs;
  return in.edge == kWopEdgeSource ? "a source attached on the charge link, the display dark"
                                   : "the connector plan connected as a power consumer, the display dark";
}

// A plug seen on the way into sleep (after this driver's own power-off call, before the freeze).
struct WopEntryInput {
  bool gate = false;                 // machdep.piano_power_wake_on_plug
  uint32_t request = 0;              // SleepHandover::snapshot(): bit 0 off, one word per transition
  bool shutdown = false;             // a shutdown or a restart is in view: never stopped by a cable
  bool attachedBeforeSleep = false;  // the source was there when the handover began: a relink's replay is not a plug
  int lid = -1;                      // as in WopInput
};

// Whether this sleep is cancelled now: at most once per sleep (asked: the request word of the last cancel). It cannot keep the
// tablet awake: at the next sleep the source is attached at the handover's start, and that sleep goes on.
inline bool wopCancelsSleep(const WopEntryInput &in, uint32_t *asked)
{
  if (!in.gate || !(in.request & 1u) || in.shutdown || in.attachedBeforeSleep || in.lid == 0) return false;
  if (*asked == in.request) return false;
  *asked = in.request;
  return true;
}

}  // namespace pianopower

#endif
