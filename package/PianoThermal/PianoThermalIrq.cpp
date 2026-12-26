// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal in the kernel: the TSENS upper/lower threshold ("uplow") interrupts, on unless piano-thermal-irq=0 (2026-12-01, K11
// rank 8; and PianoThermal runs: piano-thermal >= 1). The state machine is TsensIrq.h's, the windows are Trips.h's (both host-tested
// by tests/uplow_host.cpp); this file is the kernel's side: the four GIC SPIs 771-774 through ArmCpu (package/common/PianoIrq.h's
// SpiLine: level, the storm guard), the handler (masks what is up and wakes the poll thread), the mask lock shared with it, the
// thread's wait, the wake-up line, the IORegistry property UplowIrq. docs/drivers/thermal.md section 13.
//   piano-thermal-irq=0            off for the boot: nothing attached or written, a guard sweep every 100 ms
//   (default, no argument)         prove each controller at the first poll, then a window per sensor from its consumers' own limits.
//                                  Proof or attach failure, repeated misses, a stray-line storm or too many late or spurious events
//                                  end the path for the boot; the guard sweeps then run on.
//   piano-thermal-irq-poll-ms      the sweep at rest (1000; 250..1000: shorter only; 0 is 1000: it cannot be switched off)
//   piano-thermal-irq-test=N       the synthetic test: per controller one sensor's upper threshold N tenths of a degree above its
//                                  reading (1..200), for piano-thermal-irq-test-s (120; 10..600), then the window back
// Writes (TM ranges only): TM_Sn_UPPER_LOWER_THRESHOLD of the armed sensors, TM_UPPER_LOWER_INT_MASK and _CLEAR, TM_INT_EN (to 7,
// only when found otherwise); when the path ends all of them back as found except the mask (every up/low interrupt masked); and
// armcpu_spi_mask (SpiLine: a storm, or the end). Never: the critical thresholds and interrupts, SROT.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "PianoThermalIrq.h"
#include "TsensIrq.h"
#include "Cadence.h"
#include "StallWatch.h"
#include "ThermalLog.h"

using namespace pianothermal;

namespace {

uint64_t nowMsBoot()
{
  uint64_t ns;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ull;
}
uint64_t gStartMs;
uint64_t rel(uint64_t bootMs) { return bootMs > gStartMs ? bootMs - gStartMs : 0; }

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  thermalNoteV(fmt, ap, 600);
  va_end(ap);
}

uint32_t arg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampU(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(a) : "memory"); }

// ------------------------------------------------------------------------------------------------------------- state
struct Ctl {
  uintptr_t va;   // the controller's TM range (PianoThermal.cpp's mapping)
  unsigned c;
  pianoirq::SpiLine line;
  volatile uint32_t events;   // bits the handler masked, for the poll thread
  volatile uint64_t entries;
};
Ctl gCtl[kControllers];
IOSimpleLock *gLock;
pianoirq::Waiter gWake;
uplow::Machine gMachine;
IOService *gSvc;
uint32_t gLevel;
bool gStarted;
uplow::Phase gPublished = uplow::Phase::off;
pianoirq::WakeStats gWakes;
uint64_t gRestMs;
volatile uint64_t gHandled;   // handler entries that masked something (tells an interrupt's wake-up from a kick)

uint32_t regRead(void *, unsigned c, uint32_t off)
{
  return c < kControllers && gCtl[c].va && off + 4 <= kTmBytes ? rd32(gCtl[c].va + off) : 0xffffffffu;
}
void regWrite(void *, unsigned c, uint32_t off, uint32_t v)
{
  if (c >= kControllers || !gCtl[c].va || off + 4 > kTmBytes) return;
  wr32(gCtl[c].va + off, v);
  __builtin_arm_dsb(0xf);
}
const uplow::Regs kRegs = {nullptr, regRead, regWrite};

// The uplow line of one controller (primary interrupt context, the boot CPU): mask what is up, wake the thread; a stray counts for
// the storm guard, which disables the line at the GIC (the thread then falls back).
void uplowHandler(void *context)
{
  Ctl &k = *static_cast<Ctl *>(context);
  pianoirq::bump(k.entries);
  IOSimpleLockLock(gLock);
  const uplow::Serviced sv = uplow::service(kRegs, k.c, kMap[k.c].count);
  IOSimpleLockUnlock(gLock);
  if (sv.bits) {
    __atomic_or_fetch(&k.events, sv.bits, __ATOMIC_RELEASE);
    pianoirq::bump(gHandled);
    if (sv.bits >> 16) gStall.pull(mach_absolute_time(), stall::Pace::hot);   // an upper threshold: the die heats
    gWake.kick();
    return;
  }
  if (k.line.stray()) gWake.kick();
}

// ------------------------------------------------------------------------------------------------------------- the machine's Env
bool envMapped(void *, unsigned c) { return c < kControllers && gCtl[c].va; }
uintptr_t envLock(void *)
{
  const boolean_t was = ml_set_interrupts_enabled(FALSE);
  IOSimpleLockLock(gLock);
  return uintptr_t(was);
}
void envUnlock(void *, uintptr_t token)
{
  __builtin_arm_dsb(0xf);
  IOSimpleLockUnlock(gLock);
  ml_set_interrupts_enabled(boolean_t(token));
}
uint32_t envTake(void *, unsigned c) { return __atomic_exchange_n(&gCtl[c].events, 0u, __ATOMIC_ACQ_REL); }
uint32_t envPeek(void *, unsigned c) { return __atomic_load_n(&gCtl[c].events, __ATOMIC_ACQUIRE); }
bool envWait(void *, unsigned c, uint32_t bits, uint32_t ms)
{
  const uint64_t deadline = nowMsBoot() + ms;
  for (;;) {
    const uint32_t seen = gWake.now();
    if (__atomic_fetch_and(&gCtl[c].events, ~bits, __ATOMIC_ACQ_REL) & bits) return true;   // the other bits stay for the step
    const uint64_t now = nowMsBoot();
    if (now >= deadline) return false;
    gWake.wait(seen, uint32_t(deadline - now));
  }
}
bool envAttach(void *, unsigned c)
{
  Ctl &k = gCtl[c];
  const uint32_t id = pianoirq::intid(uplow::kSpiUplow[c]);
  const IOReturn r = k.line.attach(id, false, uplowHandler, &k);
  const uint32_t rb = k.line.readback;
  note("uplow: tsens%u %s: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx",
       c, kMap[c].name, uplow::kSpiUplow[c], id, r == kIOReturnSuccess ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1,
       (rb >> 2) & 1, (rb >> 8) & 0xff, (unsigned long long)k.line.router);
  return r == kIOReturnSuccess;
}
bool envLineLive(void *, unsigned c) { return gCtl[c].line.live(); }
void envDisable(void *, unsigned c)
{
  if (gCtl[c].line.up && !gCtl[c].line.tripped) gCtl[c].line.disable();
}
uint64_t envCount(void *, unsigned c) { return gCtl[c].line.count(); }
uint64_t envNow(void *) { return rel(nowMsBoot()); }
void envNote(void *, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void envNote(void *, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  thermalNoteV(fmt, ap, 600);
  va_end(ap);
}
const uplow::Env kEnv = {nullptr, kRegs, envMapped, envLock, envUnlock, envTake, envPeek, envWait, envAttach, envLineLive, envDisable,
                         envCount, envNow, envNote};

[[clang::noinline]] void publish()
{
  const uplow::Phase p = gMachine.phase();
  if (!gSvc || p == gPublished) return;
  gPublished = p;
  char text[200];
  if (p == uplow::Phase::failed) snprintf(text, sizeof text, "off: %s", gMachine.why());
  else snprintf(text, sizeof text, "%s", uplow::phaseName(p));
  gSvc->setProperty("UplowIrq", text);
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------- the hook
uint32_t pianothermal::irq::hookLevel() { return arg("piano-thermal-irq", 1) ? 1u : 0u; }

uint32_t pianothermal::irq::hookRestMs()
{
  const uint32_t ms = arg("piano-thermal-irq-poll-ms", SweepClock::kRestMs);   // 0 (off before 2026-12-23) is the default now
  return ms ? clampU(ms, SweepClock::kRestMinMs, SweepClock::kRestMs) : SweepClock::kRestMs;
}

void pianothermal::irq::hookStart(IOService *svc, const uintptr_t tm[kControllers], uint32_t restMs, uint64_t startNs)
{
  gLevel = hookLevel();
  if (!gLevel) return;
  gSvc = svc;
  gStartMs = startNs / 1000000ull;
  for (unsigned c = 0; c < kControllers; ++c) {
    gCtl[c].va = tm[c];
    gCtl[c].c = c;
  }
  gLock = IOSimpleLockAlloc();
  if (!gLock) {
    note("uplow: no lock: piano-thermal-irq off");
    gLevel = 0;
    return;
  }
  uplow::Config cfg;
  cfg.testDeci = clampU(arg("piano-thermal-irq-test", 0), 0, 200);
  cfg.testMs = clampU(arg("piano-thermal-irq-test-s", 120), 10, 600) * 1000;
  gMachine.configure(cfg);
  gWakes = pianoirq::wakeStats(pianoirq::wakeLogMs());
  note("uplow: the TSENS upper/lower threshold interrupts (piano-thermal-irq; SPI 771-774, level): each sensor's window from its own "
       "consumers' trips; at rest one sweep every %u ms, a proof on each controller first%s", restMs,
       cfg.testDeci ? ", then the synthetic test (piano-thermal-irq-test)" : "");
  publish();
}

void pianothermal::irq::hookPolled(const Monitor &m, const trips::Table &table, uint64_t nowMs)
{
  if (!gLevel) return;
  const uint64_t now = rel(nowMs);
  if (!gStarted) {
    gStarted = true;
    gMachine.start(kEnv, m, table, now);
  } else {
    gMachine.step(kEnv, m, table, now);
  }
  publish();
  pianoirq::WakeStats::Window w;
  if (gWakes.due(now, &w)) {
    note("idle: %u wakeups in %u s, irq %u (timer %u, kick %u; uplow %s%s, at rest %llu s; SPI 771-774 counts %llu %llu %llu %llu; %llu "
         "interrupts, %u misses, %llu spurious, %llu heartbeats, %llu window writes, %u resets)", w.wakeups, w.seconds, w.irqs, w.timeouts,
         w.kicks, uplow::phaseName(gMachine.phase()), gMachine.rest() ? " at rest" : "", (unsigned long long)(gRestMs / 1000),
         (unsigned long long)gCtl[0].line.count(), (unsigned long long)gCtl[1].line.count(),
         (unsigned long long)gCtl[2].line.count(), (unsigned long long)gCtl[3].line.count(), (unsigned long long)gMachine.events(),
         gMachine.misses(), (unsigned long long)gMachine.spurious(), (unsigned long long)gMachine.beats(),
         (unsigned long long)gMachine.windowWrites(), gMachine.resets());
    gRestMs = 0;
  }
}

void pianothermal::irq::hookTrips(const Monitor &m, const trips::Table &table)
{
  if (gLevel) gMachine.retrip(kEnv, m, table);
}
void pianothermal::irq::hookWoke() { gMachine.woke(); }

pianothermal::irq::View pianothermal::irq::hookView()
{
  return {gMachine.trusted(), gMachine.crossed(), gMachine.polled(), gMachine.unexplained()};
}

uint32_t pianothermal::irq::hookEpoch() { return gWake.now(); }

bool pianothermal::irq::hookPending() { return gMachine.pending(kEnv); }

void pianothermal::irq::hookSleep(uint32_t ms, bool coalesce, const volatile bool *stop, uint32_t epoch)
{
  if (stop && *stop) return;
  const bool rest = gMachine.rest();
  const uint64_t t0 = nowMsBoot(), handled = __atomic_load_n(&gHandled, __ATOMIC_ACQUIRE);
  const bool woke = gWake.wait(epoch, ms, coalesce);
  if (rest) gRestMs += nowMsBoot() - t0;
  if (gLevel) {
    const bool byIrq = __atomic_load_n(&gHandled, __ATOMIC_ACQUIRE) != handled;
    gWakes.count(byIrq ? pianoirq::Woke::irq : woke ? pianoirq::Woke::kick : pianoirq::Woke::timeout);
  }
}
void pianothermal::irq::hookKick() { gWake.kick(); }

int pianothermal::irq::hookSuspendPrepare()
{
  if (!gLevel || !gLock) return -1;
  return gMachine.suspendPrepare(kEnv);
}
bool pianothermal::irq::hookSuspendFinish()
{
  if (!gLevel || !gLock) return false;
  return gMachine.suspendFinish(kEnv);
}
