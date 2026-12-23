// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal's side of the TSENS threshold interrupts (PianoThermalIrq.cpp, on unless piano-thermal-irq=0): the calls
// PianoThermal.cpp makes. With piano-thermal-irq=0 only the wait works and nothing is ever trusted, so the guard sweeps run.
// docs/drivers/thermal.md section 13.
#ifndef PIANO_THERMAL_IRQ_HOOK_H
#define PIANO_THERMAL_IRQ_HOOK_H
#include <stdint.h>
#include "Trips.h"

class IOService;

namespace pianothermal::irq {
// piano-thermal-irq (0 off; otherwise — the default, no argument — the TSENS upper/lower threshold interrupts).
uint32_t hookLevel();
// piano-thermal-irq-poll-ms: the sweep period at rest. logS: the report period (piano-thermal-log-s).
uint32_t hookRestMs(uint32_t logS);
// From the poll thread once the TM windows are mapped (tm[c]: controller c's TM range, 0 when not mapped): the boot arguments, the
// lock; the proof and the arming follow on the first poll. restMs: hookRestMs; startNs: the kext's start, for the [Ns] of the lines.
void hookStart(IOService *svc, const uintptr_t tm[kControllers], uint32_t restMs, uint64_t startNs);
// After every sweep (nowMs: since boot): the proof and the arming (first call), then the handler's records, the windows, the
// readback, the heartbeat, the test, the wake-up line.
void hookPolled(const Monitor &m, const trips::Table &table, uint64_t nowMs);
// After a change of the limits: the windows of the new lists, from the last readings.
void hookTrips(const Monitor &m, const trips::Table &table);
// After a system wake or a clock reset: every controller answers a heartbeat in the next hookPolled.
void hookWoke();
// What the thread's timing needs from the path. All false while it is not live.
struct View {
  bool trusted;       // every sensor armed, every controller answers: no guard sweep needed while nothing heats the die
  bool crossed;       // a window holds a reached trip
  bool polled;        // ... of a consumer that steps on every reading
  bool unexplained;   // a reading rose past its window and its interrupt has not come
};
View hookView();
// An interrupt waits to be processed, or a line has died.
bool hookPending();
// The thread's one wait: up to ms, ended by an uplow interrupt, hookKick or *stop (the system-sleep park request, with hookKick).
// epoch: hookEpoch() from the top of the pass, so that everything that came during the pass ends the wait at once. coalesce: the
// kernel may end it up to 1/8 late (Cadence.h Wake: false when that would pass an exact deadline).
uint32_t hookEpoch();
void hookSleep(uint32_t ms, bool coalesce, const volatile bool *stop, uint32_t epoch);
// Ends a hookSleep in progress, or the next one (any context, a scheduler callout included).
void hookKick();
// The suspend hooks while the interrupt is live: every lower interrupt masked, the upper ones kept armed; the number of controllers,
// -1 when not live (the caller masks as before). Finish: true when the prepare was this path's (its masks are back).
int hookSuspendPrepare();
bool hookSuspendFinish();
}  // namespace pianothermal::irq
#endif
