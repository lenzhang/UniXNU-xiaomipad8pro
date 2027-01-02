// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: SoC temperatures, thermal protection and CPU frequency for piano (SM8750) under native macOS 27 at EL1. Design,
// facts, boot arguments and the test procedure: docs/drivers/thermal.md. Inert unless piano-thermal or piano-cpufreq is set
// (piano-thermal-adc absent is 1 since the c17.2 governance, so the level 1 board readout runs unless piano-thermal-adc=0).
//   piano-thermal=1  read only: every TSENS sensor of the four controllers (Tsens.h) when a threshold interrupt says that a limit was
//                    crossed, every piano-thermal-fast-ms, 5 (c17.2), while a limit is reached that acts on every reading or a cluster
//                    is thermally limited, and on the stall guard (Cadence.h: 100 ms while a core or the GPU works, 1 s at rest), the
//                    hottest per controller on the console every piano-thermal-log-s (30) and as IORegistry properties; at start the
//                    controllers' version/enable/thresholds (TM and SROT loads) and the SCMI channel's status word (a load).
//                    The clock sweep binds to each core to time dependent adds. Use machdep.piano_cpufreq_measure on demand.
//                    Explicit piano-thermal-clock=1 adds it to lit reports; =2 includes dark reports.
//                    Written at this level: the threshold interrupts' registers only (piano-thermal-irq below).
//   piano-thermal=2  level 1 + the protection policy (Policy.h): warm (85 C) logged; at a sensor's stock passive trip the GPU is
//                    capped (PianoA830's "piano-gpu-ceiling", reversible) or, while PianoA830 has none, parked at its lowest level
//                    for the rest of the boot (its exported adreno830_dcvs_park; at critical always); at the stock
//                    critical trip (125 C; margin 0 since 2026-12-16 - piano-thermal-margin drives only the CPU ladder's cut)
//                    held for 1 s: logged loudly (every 5 s), and with
//                    piano-thermal-shutdown=1 the kernel's halt (reboot_kernel(RB_HALT): processes signalled, disks synced and
//                    unmounted, IOKit's shutdown notifications, PSCI SYSTEM_OFF). Default 1, the halt (c17.2); =0 keeps the log-only rule.
//   piano-cpufreq=1  the CPU clusters over SCMI (Scmi.h): protocol, domains, levels, the level each cluster is at (LEVEL_GET), then
//                    every 30 s again. Messages only, no level is set. Writes: the SCMI channel's shared memory and the doorbell.
//   piano-cpufreq=2  fixed level per cluster: the fastest <= piano-cpufreq-cap0/cap1 (MHz, default Ubuntu's Power Saver profile:
//                    1785 / 1958), thermal limit on top (Cluster.h: Linux step_wise on the stock trips).
//   piano-cpufreq=3  schedutil when both CPU FastChannels are ready, polled Governor.h otherwise.
//                    This thread owns caps and overrides in both modes. Caps on battery (Power Saver)
//                    / on power (3532 / 4320: Balanced's cluster 0, cluster 1 the table's top (c17.2)) from the IOPMPowerSource's ExternalConnected (unknown = battery), thermal
//                    limit on top. Its busy figure leaves out this thread's own time on each core (2026-11-12, P9), and the window
//                    holding the per-core clock measurement makes no decision.
//   piano-cpufreq-boost=S  (2026-11-14) the boot boost: every cluster at its sustained level until S s of uptime, the thermal limit
//                    on top, then the mode's own level (implies piano-cpufreq=1: then back to the boot stages' level); -cap=<MHz>.
//                    Its own thermal back-off (2026-11-15, ufs5r3): the hottest CPU sensor at -step C (88) steps the boost one
//                    level down every piano-thermal-fast-ms — never up again in this boot — and at -end C (90) the boost is over
//                    at once (Governor.h BoostBackoff; the ufs5 rerun peaked at 97.3 C against the 92 C line without it).
// The thermal limit of modes 2 and 3: by default (piano-cpufreq-prop-junction=0 since 2026-12-14: the loop lost GB7.1 CPU to the
// ladder on three pad2 images, Step 3.6.30-32; live as root's machdep.piano_cpufreq_prop_junction) the step-wise ladder below; with 1
// the 4-stage proportional closed loop of ProportionalJunction.h on the hottest cpu-* zone (full speed under 95 C, a linear
// per-mille ceiling through Fair / Serious / Critical to 104.5 C, the hard-clamp OPP from there; the thresholds move with
// piano-cpufreq-hot, the Critical ceiling is shared by both clusters). The step-wise ladder (Governor.h) takes at most one step
// per poll: down on crossing the trip, rising above it, or reaching the +5 C backstop, and up when falling within the tripped band.
// A falling sample below release clears the limit. The trip is 95 C in every power state. A boot value of 0 keeps the compiled row. The
// critical cut applies immediately in both controllers.
// piano-cpufreq >= 1 implies the level 1 readout (its thermal input). The clusters' DRAM vote follows their
// clocks and goes through the shared APPS RPMh voter (PianoCpuIcc.cpp).
// Suspend hooks (piano_thermal_suspend_prepare/finish, below): the threshold interrupt masks across system suspend, the only TSENS
// writes, and only when a caller asks: this service's setPowerState (in the power tree, docs/power.md 4) with
// piano-thermal-sleep-mask=1, or another driver through the platform functions. Across a system sleep the thread is parked (no
// SCMI request, no TSENS read in flight; Governor.h SleepPlan); the first zone update after the wake follows at once.
// The power profile (docs/policy.md 5.2): callPlatformFunction("piano-thermal-profile", mode) from PianoPolicy: 0 the caps by the
// power source, 1 Power Saver, 2 Balanced, 3 High Power (macOS Energy Mode, docs/policy.md 12), whatever the source (Governor.h
// Profile); the governor reads it every tick, the fixed level ignores it; the property piano-thermal-profile and one line per change;
// piano-thermal-profiles = 3 says that mode 3 is taken (PianoPolicy sends it only then). High Power acts with the perf policy >= 1:
// the clusters' top levels piano-cpufreq-hpm0/1 (3532 / 4320 MHz) as the perf cap, over sustained unless the firmware refused that
// this boot, no skin table, no onset burst; the hard caps, the power caps (-ac0/1) and the thermal limit stay on top.
// piano-thermal-adc=1|2 (B6, PianoThermalAdc.cpp; implies piano-thermal=1): the eleven board thermistors on the PMIC ADC, on a thread
// of their own, and piano_thermal_board_temps() for charging safety. Its only writes: the ADC SDAM's conversion bytes.
// piano-thermal-irq (PianoThermalIrq.cpp, TsensIrq.h; on unless piano-thermal-irq=0, with piano-thermal >= 1): the TSENS upper/lower
// threshold interrupts, each sensor's window at the next limit of its own consumers (Trips.h). While the path is not proven (or with
// 0) the stall guard reads the sensors every 100 ms (docs/drivers/thermal.md 13).
// The stock-level policy of piano-cpufreq=3 (2026-11-22, Perf.h; docs/drivers/thermal.md section 14), machdep.piano_cpufreq_perf
// (root, 0/1; boot default piano-cpufreq-perf, 1 (c17.2)): 1 = the caps by PianoPolicy's profile whatever the power source (Low Power
// Mode = Power Saver, else Balanced), no hard cap but piano-cpufreq-cap0/1 when given, the stock skin step table on the virtual skin
// temperature (piano-cpufreq-skin, 1; the board thermistors of piano-thermal-adc), the onset burst (piano-cpufreq-burst0/1 MHz,
// 2745 / 4089, -burst-ms 400 (c17.2), -burst-gap-ms 500; none from 48 C skin, -skin-boost-limit). The scheduler's callbacks set the
// clock and wake this thread when a core's load reaches the next level that matters to it (Schedutil.h LoadArm); without them
// (schedutil=0) a load decision every machdep.piano_cpufreq_perf_tick_ms (piano-cpufreq-perf-tick-ms, 5) while a core works, with
// downs held piano-cpufreq-perf-down-ms (100). 0 = the policy before it: the caps by the measured power source, the hard
// caps piano-cpufreq-legacy-cap0/1 (2400 / 2438: the v13.1x daily line's piano-cpufreq-cap0/1), the 100 ms tick, 3 ticks down.
// 2 = beyond stock: as 1 without the skin table (the sustained levels 3532.8 / 4089.6 as ceilings) and the onset burst up to
// piano-cpufreq-burst-max0/1 (3532 / 4320 MHz; above the firmware's sustained level only while a burst is open; a refused level
// above sustained turns that off for the boot without counting toward the 20 refusals).
// Both keep the thermal limit (piano-cpufreq-hot, 95 C) on top. machdep.piano_cpufreq_state (read only): the mode, tick, skin and
// per cluster the level, the ceiling and the residency per level since boot (ms), for before/after windows from user space.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/mach_types.h>
#include <mach/processor_info.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "Cadence.h"
#include "Cluster.h"
#include "Governor.h"
#include <PianoPowerContract.h>
#include <PianoDisplayFollow.h>
#include "PianoThermalAdc.h"
#include "ThermalLog.h"
#include "ThermalPressure.h"
#include "PowerMode.h"
#include "PianoThermalIrq.h"
#include "DramHoldLease.h"
#include "PianoCpuIcc.h"
#include "../PianoPower/CpuIcc.h"
#include "../PianoA830/adreno830/platform/sm8750/Sm8750BandwidthVotes.h"
#include "Perf.h"
#include "GpuActiveFloor.h"
#include "../include/PianoGpuLoad.h"
#include "CpuKnobs.h"
#include <PianoKnobSysctl.h>
#include "Envelope.h"
#include "../include/PianoGpuBattery.h"
#include "Policy.h"
#include "Scmi.h"
#include "Schedutil.h"
#include "StallWatch.h"
#include "Trips.h"
#include "Tsens.h"
#include "PianoThermalHid.h"

using namespace pianothermal;
SYSCTL_DECL(_machdep);

extern "C" {
// PianoA830 (listed before this kext; tooling/k27/kext/PianoThermal.json names it as a library). Both are lock-free no-ops while
// the GPU driver is inert (piano-gpu unset: no DCVS).
void adreno830_dcvs_park(void);
int32_t adreno830_thermal_state(uint32_t *flags);
// The kernel (resolved from its symbol table by the KC builder).
int piano_thermal_halt(char *message);
kern_return_t processor_info(processor_t processor, processor_flavor_t flavor, host_t *host, processor_info_t info,
                             mach_msg_type_number_t *count);
processor_t thread_bind(processor_t processor);
processor_t cpu_to_processor(int cpu);
extern int hz;
uint64_t thread_get_runtime_self(void);   // the calling thread's CPU time (mach_absolute_time units)
// osfmk/arm/cpu_common.c, for the stall watch: a signal that asks for nothing. It leaves no work pending on the target, so the sender
// never waits for the one before, as it does with a cross-call. The count is ArmCpu's, written by the core that takes a signal.
void *cpu_datap(int cpu);
kern_return_t cpu_signal(void *cpu, uint32_t signal, void *p0, void *p1);
extern volatile uint32_t armcpu_core_sgi[8], armcpu_core_timer[8];
uint64_t armcpu_spi_count(uint32_t intid);
// Post-mortem breadcrumbs: the protection state (Policy State) and the last hottest reading in deci-C.
volatile int32_t piano_thermal_state = 0;
volatile int32_t piano_thermal_hottest_deci = 0;
}

stall::Watch pianothermal::gStall;

namespace {

stall::Stages gStallStages;
thread_t gStallThread;   // the thermal thread, once its loop runs

// The place the thermal thread is at for a while, then the one before again (StallWatch.h Stage). Nothing on any other thread: some of
// the functions that say it are shared.
class Step {
  const bool mine_ = isThread(__atomic_load_n(&gStallThread, __ATOMIC_ACQUIRE));
  static bool isThread(thread_t t) { return t && current_thread() == t; }
  uint16_t was_ = 0;

 public:
  explicit Step(stall::Stage s, int part = -1)
  {
    if (!mine_) return;
    was_ = gStallStages.now();
    gStallStages.mark(stall::place(s, part), mach_absolute_time());
  }
  ~Step() { if (mine_) gStallStages.mark(was_, mach_absolute_time()); }
  Step(const Step &) = delete;
};

constexpr uint32_t kA830Valid = 1u << 0, kA830Limiting = 1u << 1, kA830Emergency = 1u << 2;   // A830Dcvs.h A830Thermal*

struct Args {
  uint32_t level, cpufreq, shutdown, logS, clock, srot, warmC, marginC, delay, sleepMask, boostS, boostCap, boostStepC,
      boostEndC;
  uint32_t cap[2], bat[2], saverKhz[2], ac[2], minMhz[2], hispeed[2], tickMs, fastMs, gpuMhz, hotC,
      releaseC, cutC;
  bool capGiven[2], hispeed0Given, hispeed1Given;
  bool android, androidArmed, scmiSleep, adaptive, cpuIcc;
  // the stock-level policy (Perf.h)
  uint32_t perf, perfDownMs, legacyCap[2], burst[2], burstMax[2], burstMs, burstGapMs, skin, skinLimitC, hpmTop[2];
  // the launch and input boosts (Perf.h; 2026-11-22 01:02) and the silicon gate of bursts and boosts
  uint32_t boosts, launchAppex, launchMhz[2], launchMs, inputMhz[2], inputMs, gpuLaunchMhz, gpuLaunchCapMhz, gpuInputMhz, launchWatch, gateOpenC, gateEndC, gateQuietMs;
  // Full-table release point and rate, temperature gate, WALT demand and the test-only sweep.
  uint32_t walt, riseMs, fullRiseMs, fullReleaseC, fullGate, sweep, fwCheckMs;
  // Power states (Perf.h): the performance floor (machdep.piano_cpufreq_ac_floor: cpu6-7 MHz, 0 off; cpu0-5's), the floor
  // in Automatic on a strong source too, the Low Power cap (machdep.piano_cpufreq_lpm_cap: cpu6-7 MHz, 0 off; cpu0-5's), the input
  // gate (on / off mW, hold ms)
  uint32_t acFloor, acFloor0, acFloorAuto, lpmCap, lpmCap0, guardP, guardE, batteryStrictPct;
  // the battery-balance latch (Perf.h BalanceGate, owner 13:1x): the source's sanity minimum, the deadband, the grace band, the
  // hold / drop percentages (boot defaults of their sysctls), the averaging window and the return hold
  uint32_t acMinMw, acDeadbandMa, acGraceMa, acHoldPct, acDropPct, acWindowMs, acReturnMs;
  // the junction controller (ProportionalJunction.h): boot default of machdep.piano_cpufreq_prop_junction
  uint32_t propJunction;
};
// The panel's display power, followed through NativeGopDisplay's messages (package/include/PianoDisplayFollow.h): the clock line's rule.
pianodisplay::Follow gDisplay;
// piano-dark-idle bit 2 (2026-11-29, include/PianoDarkIdle.h): the slot, and the dark branch in force (the poll thread's; read anywhere):
// the external-power floors released (Perf.h perfFloorKhz / darkGpuPowerState), the ordinary governor tick 250 ms, and the
// firmware level check every 10 s. High Power and PerfMax retain short load ticks.
pianopower::DarkIdle gDarkIdle;
volatile uint32_t gCpuDark;
static inline bool cpuDark() { return __atomic_load_n(&gCpuDark, __ATOMIC_ACQUIRE) != 0; }
Args gArgs;
uint32_t gCpuHotC;
uint32_t gPropJunction;   // machdep.piano_cpufreq_prop_junction: 1 the proportional junction loop, 0 the step-wise ladder
// The proportional loop's hard-clamp OPP per cluster: the stock daily scene's last caps, 748.8 / 1017.6 MHz (Envelope.h's ceiling rung).
constexpr uint32_t kJunctionClampKhz[2] = {748800, 1017600};
using knobs::kPerfTickMinMs;
using knobs::kPerfTickMaxMs;
knobs::Table gCpuKnobs(knobs::kCpuKnobs);
IOLock *gCpuKnobLock;
uint32_t gPerfTickMs, gFullopp, gLaunchClamp;
bool gBootFullopp;

uint32_t clampU(uint32_t v, uint32_t lo, uint32_t hi);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void readCpuKnobs()
{
  uint32_t value;
  // piano-cpufreq-hot=0 keeps the compiled row
  if (PE_parse_boot_argn("piano-cpufreq-hot", &value, sizeof value) && value)
    gCpuKnobs.fillRow(knobs::hot, clampU(value, 40, perf::kMaxJunctionC));
  if (PE_parse_boot_argn("piano-cpufreq-launch-clamp", &value, sizeof value))
    gCpuKnobs.fillRow(knobs::launchClamp, value != 0);
  if (PE_parse_boot_argn("piano-cpufreq-perf-tick-ms", &value, sizeof value))
    gCpuKnobs.fillRow(knobs::perfTickMs, clampU(value, kPerfTickMinMs, kPerfTickMaxMs));
  if (PE_parse_boot_argn("piano-cpufreq-schedutil", &value, sizeof value))
    gCpuKnobs.fillRow(knobs::schedutil, value != 0);
  if (PE_parse_boot_argn("piano-cpufreq-fullopp", &value, sizeof value))
    gCpuKnobs.fillRow(knobs::fullopp, value != 0);

  const char *const args[] = {"piano-knob-hot", "piano-knob-launch_clamp", "piano-knob-perf_tick_ms",
                              "piano-knob-schedutil", "piano-knob-fullopp", "piano-knob-perf_max"};
  static_assert(sizeof args / sizeof args[0] == knobs::cpuKnobCount);
  for (unsigned i = 0; i < knobs::cpuKnobCount; ++i)
    if (!pianoknobctl::readBootRow(gCpuKnobs, i, args[i])) note("knob table: malformed %s", args[i]);
}
bool adaptiveGovernor() { return gArgs.adaptive && gArgs.cpufreq == 3 && !gArgs.androidArmed; }
bool releaseCpuFloor() { return cpuDark() || adaptiveGovernor(); }
bool cpuIccEnabled() { return gArgs.cpuIcc && gArgs.level >= 1 && gArgs.cpufreq == 3 && !gArgs.androidArmed; }
// the hardware safety envelope (Envelope.h, owner 2026-11-29 13:3x): the boot defaults of machdep.piano_cpufreq_skin_policy and
// machdep.piano_cpufreq_battery_guard (piano-cpufreq-skin-policy, piano-cpufreq-battery-guard: 1 each)
struct EnvArgs {
  uint32_t skinPolicy, batteryGuard;
} gEnvArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampU(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

void buildTrips();

void readArgs()
{
  gArgs.level = bootArg("piano-thermal", pianoboot::kDefaultThermalLevel);
  gArgs.cpufreq = bootArg("piano-cpufreq", pianoboot::kDefaultCpuFreqLevel);
  gArgs.scmiSleep = bootArg("piano-cpufreq-scmi-sleep", 1) != 0;
  gArgs.adaptive = bootArg("piano-cpufreq-adaptive", 1) != 0;
  gArgs.cpuIcc = bootArg("piano-cpufreq-mem-bcm", 1) != 0;
  if (gArgs.cpufreq > 3) gArgs.cpufreq = 3;
  // piano-cpufreq-boost=S (2026-11-14, boot time): every cluster that allows LEVEL_SET at its sustained level (3532.8 / 4089.6 MHz)
  // until S s of uptime, the thermal limit on top, then the mode's own level; it implies piano-cpufreq=1, whose clusters go back to
  // the level the boot stages left (the clock line of 2026-11-14's boots: cluster 0 about 2.0 GHz, cluster 1, the ADT's P cores,
  // about 1.0 GHz). piano-cpufreq-boost-cap=<MHz>: no faster than that. 0 (the default): nothing changes.
  gArgs.boostS = clampU(bootArg("piano-cpufreq-boost", 30), 0, 3600);
  gArgs.boostCap = bootArg("piano-cpufreq-boost-cap", 0);
  // the boost's own thermal back-off (2026-11-15, ufs5r3): the hottest CPU sensor at boostStepC steps the boost one level down
  // (never up again in this boot), at boostEndC the boost is over at once; the ufs5 rerun's boost peaked at 97.3 C (92 C line)
  gArgs.boostStepC = clampU(bootArg("piano-cpufreq-boost-step", 88), 0, 110);
  gArgs.boostEndC = clampU(bootArg("piano-cpufreq-boost-end", 90), 0, 110);
  if (gArgs.boostS && !gArgs.cpufreq) gArgs.cpufreq = 1;
  if (gArgs.level > 2) gArgs.level = 2;
  if (gArgs.cpufreq && !gArgs.level) gArgs.level = 1;
  if (adc::hookLevel() && !gArgs.level) gArgs.level = 1;   // B6: the board thermistors come with the level 1 readout
  gArgs.shutdown = bootArg("piano-thermal-shutdown", 1);   // c17.2 governance: absent = the halt; an explicit =0 keeps log-only
  gArgs.logS = clampU(bootArg("piano-thermal-log-s", 30), 5, 3600);
  gArgs.clock = bootArg("piano-thermal-clock", 0);
  gArgs.srot = bootArg("piano-thermal-srot", 1);
  gArgs.warmC = clampU(bootArg("piano-thermal-warm", 85), 50, 104);
  gArgs.marginC = clampU(bootArg("piano-thermal-margin", 10), 5, 30);
  gArgs.delay = clampU(bootArg("piano-thermal-delay", 0), 0, 600);
  gArgs.sleepMask = bootArg("piano-thermal-sleep-mask", 0);   // a system sleep also masks the threshold interrupts (the hooks)
  // Ubuntu's GNOME profiles on piano (docs/ubuntu-history/device.md 2.6): Power Saver caps cpu0-5 at 1785.6 MHz and cpu6-7 at
  // 1958.4 MHz, Balanced at 3532.8 / 4089.6 MHz (boost off). piano-cpufreq-cap (both clusters) or -cap0/-cap1: the fixed level of
  // mode 2 (default Power Saver's); in mode 3 a hard ceiling, only when given. A cap in MHz admits the levels of that whole MHz.
  static const uint32_t kSaver[2] = {1785, 1958}, kBalanced[2] = {3532, 4089};
  uint32_t capBoth = 0;
  const bool bothGiven = PE_parse_boot_argn("piano-cpufreq-cap", &capBoth, sizeof capBoth);
  for (unsigned d = 0; d < 2; ++d) {
    uint32_t v = bothGiven ? capBoth : kSaver[d];
    const bool given = PE_parse_boot_argn(d ? "piano-cpufreq-cap1" : "piano-cpufreq-cap0", &v, sizeof v);
    gArgs.cap[d] = clampU(v, 300, 5000);
    gArgs.capGiven[d] = given || bothGiven;
  }
  gArgs.android = bootArg("piano-cpufreq-android", 0) == 1;
  gArgs.androidArmed = gArgs.android && gArgs.capGiven[0] && gArgs.capGiven[1] &&
      androidCpuArmed(CpuMode(gArgs.cpufreq), gArgs.cap[0], gArgs.cap[1]);
  // The legacy source caps and the battery guards retain their Piano defaults.
  // Only an explicit user mode selects the 2.4 GHz envelope.
  for (unsigned d = 0; d < 2; ++d) {
    uint32_t value = 0;
    const bool given = PE_parse_boot_argn(d ? "piano-cpufreq-bat1" : "piano-cpufreq-bat0", &value, sizeof value);
    gArgs.bat[d] = given ? value : kSaver[d];
    gArgs.saverKhz[d] = mode::effectiveCapKhz(given ? capKhz(value) : 0, true);
  }
  gArgs.ac[0] = bootArg("piano-cpufreq-ac0", kBalanced[0]);
  gArgs.ac[1] = bootArg("piano-cpufreq-ac1", 4320);   // c17.2 governance: the full table's top, not Balanced's kBalanced[1] (4089)
  gArgs.minMhz[0] = bootArg("piano-cpufreq-min0", 0);
  gArgs.minMhz[1] = bootArg("piano-cpufreq-min1", 0);
  gArgs.hispeed[0] = 1500;
  gArgs.hispeed0Given = PE_parse_boot_argn("piano-cpufreq-hispeed0", &gArgs.hispeed[0], sizeof gArgs.hispeed[0]);
  // One saturated Prime core requests the top OPP on the first usable load sample.
  // Governor::ceiling still applies the power, profile and junction-temperature limits.
  gArgs.hispeed[1] = bootArg("piano-cpufreq-hispeed1", 4320);
  gArgs.hispeed1Given = gArgs.hispeed[1] != 4320;
  gArgs.tickMs = clampU(bootArg("piano-cpufreq-tick-ms", 100), 20, 1000);
  gArgs.perf = clampU(bootArg("piano-cpufreq-perf", 1), 0, 2);   // c17.2 governance: absent = profile-based caps; =0 keeps the legacy source-based policy
  gArgs.perfDownMs = clampU(bootArg("piano-cpufreq-perf-down-ms", 100), 0, 5000);
  gArgs.legacyCap[0] = clampU(bootArg("piano-cpufreq-legacy-cap0", 2400), 300, 5000);
  gArgs.legacyCap[1] = clampU(bootArg("piano-cpufreq-legacy-cap1", 2438), 300, 5000);
  gArgs.burst[0] = clampU(bootArg("piano-cpufreq-burst0", 2745), 0, 5000);
  gArgs.burst[1] = clampU(bootArg("piano-cpufreq-burst1", 4089), 0, 5000);
  gArgs.burstMax[0] = clampU(bootArg("piano-cpufreq-burst-max0", 3532), 0, 5000);
  gArgs.burstMax[1] = clampU(bootArg("piano-cpufreq-burst-max1", 4320), 0, 5000);
  // High Power (Profile::performance, docs/policy.md 12): the perf cap per cluster (the tables' tops)
  gArgs.hpmTop[0] = clampU(bootArg("piano-cpufreq-hpm0", 3532), 300, 5000);
  gArgs.hpmTop[1] = clampU(bootArg("piano-cpufreq-hpm1", 4320), 300, 5000);
  gArgs.burstMs = clampU(bootArg("piano-cpufreq-burst-ms", 400), 0, 10000);   // c17.2 governance
  gArgs.burstGapMs = clampU(bootArg("piano-cpufreq-burst-gap-ms", 500), 0, 60000);
  gArgs.skin = bootArg("piano-cpufreq-skin", 1) ? 1 : 0;
  gArgs.skinLimitC = clampU(bootArg("piano-cpufreq-skin-boost-limit", 48), 30, 60);
  gArgs.boosts = bootArg("piano-cpufreq-boosts", 1) ? 1 : 0;
  // 2026-11-29 (w7-settings-latency): an app extension's exec (a System Settings pane, ".appex/Contents/MacOS/") is a launch too;
  // piano-cpufreq-launch-appex=0 keeps the ".app"-only rule of 2026-11-22 for an A/B.
  gArgs.launchAppex = bootArg("piano-cpufreq-launch-appex", 1) ? 1 : 0;
  gArgs.launchMhz[0] = clampU(bootArg("piano-cpufreq-launch0", 2745), 0, 5000);
  gArgs.launchMhz[1] = clampU(bootArg("piano-cpufreq-launch1", 4089), 0, 5000);
  gArgs.launchMs = clampU(bootArg("piano-cpufreq-launch-ms", 1500), 0, 5000);
  gArgs.inputMhz[0] = clampU(bootArg("piano-cpufreq-input0", 3072), 0, 5000);
  gArgs.inputMhz[1] = clampU(bootArg("piano-cpufreq-input1", 3801), 0, 5000);
  gArgs.inputMs = clampU(bootArg("piano-cpufreq-input-ms", 200), 0, 5000);
  gArgs.gpuLaunchMhz = clampU(bootArg("piano-cpufreq-gpu-launch-mhz", 443), 0, 1100);
  // gpu/fullopp1: Android's launch hint also caps the GPU (max_pwrlevel 2 = 967 MHz for the launch); 0 = no cap (as before): an
  // explicit =0 stays no cap, only the absent fallback is 967 now (c17.2 governance)
  gArgs.gpuLaunchCapMhz = clampU(bootArg("piano-cpufreq-gpu-launch-cap-mhz", 967), 0, 1100);
  gArgs.gpuInputMhz = clampU(bootArg("piano-cpufreq-gpu-input-mhz", 0), 0, 1100);
  gArgs.launchWatch = bootArg("piano-cpufreq-launch-watch", 1) ? 1 : 0;
  gArgs.gateOpenC = clampU(bootArg("piano-cpufreq-gate-open", 0), 0, 110);
  gArgs.gateEndC = clampU(bootArg("piano-cpufreq-gate-end", 0), 0, 110);
  gArgs.gateQuietMs = clampU(bootArg("piano-cpufreq-gate-quiet-ms", 300), 0, 5000);
  // the full table (Perf.h): Android's table and scenes behind machdep.piano_cpufreq_fullopp (boot default piano-cpufreq-fullopp, 1 since gpu/throttle1),
  // the WALT-like demand behind machdep.piano_cpufreq_walt (piano-cpufreq-walt, 0); with the full table the thermal limit releases
  // under piano-cpufreq-fullopp-release (87 C: the stock 95 C trip's 8 C hysteresis) one level per piano-cpufreq-fullopp-rise-ms
  // (100; the stock rule polls every 4 ms) and no temperature gate holds bursts or boosts (piano-cpufreq-fullopp-gate=1 keeps it);
  // piano-cpufreq-sweep=1 (test only) arms only machdep.piano_cpufreq_sweep0/1 (cluster pins).
  // Mode 3 exposes machdep.piano_cpufreq_measure independently. piano-cpufreq-fw-check-ms: LEVEL_GET per cluster
  // (1000; with the full table or the sweep only), the firmware's level against ours
  // gpu/throttle1 (owner 2026-11-24 05:45): the full table is the default (it acts only with piano-cpufreq=3 and perf policy >= 1);
  // piano-cpufreq-fullopp=0 keeps the stock-level table of section 14
  gArgs.walt = bootArg("piano-cpufreq-walt", 0) ? 1 : 0;
  gArgs.riseMs = clampU(bootArg("piano-cpufreq-rise-ms", 1000), 10, 10000);
  gArgs.fullRiseMs = clampU(bootArg("piano-cpufreq-fullopp-rise-ms", 100), 10, 10000);
  gArgs.fullReleaseC = bootArg("piano-cpufreq-fullopp-release", 0);
  if (gArgs.fullReleaseC) gArgs.fullReleaseC = clampU(gArgs.fullReleaseC, 40, 118);
  gArgs.fullGate = bootArg("piano-cpufreq-fullopp-gate", 0) ? 1 : 0;
  // owner 2026-11-29 (Perf.h PowerState): the performance floor (the hispeed levels 1958.4 / 1555.2 MHz) in ac-strong (Automatic
  // and High Power; -ac-floor-auto=0: High Power only) and in battery-high; Low Power selects the fastest OPP at or below 2.4 GHz;
  // ac-strong = a charger that can deliver >= -floor-on-mw (10 W; Perf.h chargerCapabilityMw) for -floor-hold-ms (5 s), until it
  // reads under -floor-off-mw (8 W). The thermal
  // limit, skin steps and caps stay on top; piano-cpufreq-ac-floor=0 / -lpm-cap=0 keep the rules before.
  gArgs.acFloor = clampU(bootArg("piano-cpufreq-ac-floor", 1958), 0, perf::kAcFloorMaxMhz);
  gArgs.acFloor0 = clampU(bootArg("piano-cpufreq-ac-floor0", 1555), 0, 2745);
  gArgs.acFloorAuto = bootArg("piano-cpufreq-ac-floor-auto", 1) ? 1 : 0;
  // Low charge and hot-pack protection used the old mode defaults. Keep
  // those separate, including any board overrides, when changing user mode.
  gArgs.guardP = bootArg("piano-cpufreq-lpm-cap", 1958);
  if (gArgs.guardP) gArgs.guardP = clampU(gArgs.guardP, 1017, 4320);
  gArgs.guardE = clampU(bootArg("piano-cpufreq-lpm-cap0", 1555), 384, 3532);
  gArgs.lpmCap = bootArg("piano-cpufreq-lpm-cap", mode::kLowPowerCapKhz / 1000);
  if (gArgs.lpmCap) gArgs.lpmCap = clampU(gArgs.lpmCap, 1017, 4320);
  gArgs.lpmCap0 = clampU(bootArg("piano-cpufreq-lpm-cap0", mode::kLowPowerCapKhz / 1000), 384, 3532);
  // owner 13:1x (Perf.h BalanceGate): on external power released while the battery is not draining; at or above -ac-hold-pct (80)
  // always, the drop under it after -ac-window-ms (60 s) of a mean under -ac-grace-ma (300; from -ac-drop-pct, 70) or
  // -ac-deadband-ma (100, under it), back after -ac-return-ms (30 s) of charging / holding; never from a source under -ac-min-mw
  gArgs.acMinMw = clampU(bootArg("piano-cpufreq-ac-min-mw", 5000), 0, 100000);
  gArgs.acDeadbandMa = clampU(bootArg("piano-cpufreq-ac-deadband-ma", 100), 0, 2000);
  gArgs.acGraceMa = clampU(bootArg("piano-cpufreq-ac-grace-ma", 300), gArgs.acDeadbandMa, 5000);
  gArgs.acHoldPct = clampU(bootArg("piano-cpufreq-ac-hold-pct", 80), 0, 101);
  gArgs.acDropPct = clampU(bootArg("piano-cpufreq-ac-drop-pct", 70), 0, 101);
  gArgs.acWindowMs = clampU(bootArg("piano-cpufreq-ac-window-ms", 60000), 10000, 600000);
  gArgs.acReturnMs = clampU(bootArg("piano-cpufreq-ac-return-ms", 30000), 5000, 300000);
  // owner 12:4x (Perf.h BatteryStrict): on battery under this state of charge (left at +3 %) the Low Power cap whatever the mode
  gArgs.batteryStrictPct = clampU(bootArg("piano-cpufreq-battery-strict-pct", 30), 0, 100);
  gArgs.sweep = bootArg("piano-cpufreq-sweep", 0) ? 1 : 0;
  gArgs.fwCheckMs = clampU(bootArg("piano-cpufreq-fw-check-ms", 1000), 100, 60000);
  // The sweep period while a polled trip is reached (Cadence.h; Linux: 10 ms while passive). The other periods are not arguments.
  gArgs.fastMs = clampU(bootArg("piano-thermal-fast-ms", 5), 5, 1000);   // c17.2 governance
  gArgs.gpuMhz = clampU(bootArg("piano-thermal-gpu-mhz", 160), 100, 1100);   // the GPU ceiling at passive (160: the A830's floor)
  // The cluster thermal limit's thresholds (Cluster.h): the ceiling piano-cpufreq-hot, absolute degrees C for every cpu-* zone,
  // from the power-state knob row (at most 95 C), with each zone's DT passive trip (105 C or 118 C) as its upper bound.
  // The release point is piano-cpufreq-release (default: 8 C under a configured ceiling). The critical point is 125 C - margin
  // unless piano-cpufreq-cut is given.
  readCpuKnobs();
  gBootFullopp = gCpuKnobs.effective(knobs::fullopp) != 0;
  gArgs.hotC = gCpuKnobs.effective(knobs::hot);
  // The junction controller (ProportionalJunction.h): 1 the proportional closed loop, 0 the step-wise ladder (A/B on one boot)
  gArgs.propJunction = bootArg("piano-cpufreq-prop-junction", 0) ? 1 : 0;   // default the ladder: Step 3.6.30-32 same-boot GB7.1 A/B, loop -4..-6 % SC, -9 % MC
  __atomic_store_n(&gPropJunction, gArgs.propJunction, __ATOMIC_RELEASE);
  gArgs.releaseC = clampU(bootArg("piano-cpufreq-release", 0), 0, 118);
  gArgs.cutC = clampU(bootArg("piano-cpufreq-cut", 0), 0, 125);
  // The silicon gate of bursts and boosts follows the ceiling unless given (perf-cpu2): open below ceiling - 15 C, end at ceiling - 5 C
  // (90 C: 75 / 85; a 95 C trip: 80 / 90).
  if (!gArgs.gateOpenC) gArgs.gateOpenC = gArgs.hotC - 15;
  if (!gArgs.gateEndC) gArgs.gateEndC = gArgs.hotC - 5;
  gEnvArgs.skinPolicy = bootArg("piano-cpufreq-skin-policy", 1) ? 1 : 0;
  gEnvArgs.batteryGuard = bootArg("piano-cpufreq-battery-guard", 1) ? 1 : 0;
  buildTrips();
}

ClusterTrips gTrips;
char gTripsText[160];

void buildTrips()
{
  gTrips.hotDeci = int32_t(gArgs.hotC) * 10;
  gTrips.releaseDeci = int32_t(gArgs.releaseC) * 10;
  gTrips.cutDeci = int32_t(gArgs.cutC) * 10;
  gTrips.marginDeci = int32_t(gArgs.marginC) * 10;
  if (gArgs.propJunction) {
    // the 4-stage loop's thresholds on these trips (both clusters' cpu-* zones pass at 105 C at the lowest: the same table)
    const junction::Stages st = clusterJunctionStages(1, gTrips);
    snprintf(gTripsText, sizeof gTripsText, "proportional: full under %d.%d C, 1000 -> 450 permille to %d.%d C, then the clamp OPP "
             "(prop_junction=0: the ladder at %u C), slowest at %u C", st.fairEnter / 10, st.fairEnter % 10, st.clampEnter / 10,
             st.clampEnter % 10, gArgs.hotC,
             gArgs.cutC ? gArgs.cutC : 125 - gArgs.marginC);
  } else
    snprintf(gTripsText, sizeof gTripsText, "step_wise per poll at %u C (stock 105/118 C if lower): down rising/+5 C, up falling, "
             "clear under %u C, slowest at %u C", gArgs.hotC, gArgs.releaseC ? gArgs.releaseC : gArgs.hotC - 5,
             gArgs.cutC ? gArgs.cutC : 125 - gArgs.marginC);
}

ClusterTrips liveJunctionTrips(bool fullOpp, uint32_t hotC)
{
  return cpuJunctionTrips(gTrips, hotC, fullOpp, int32_t(gArgs.fullReleaseC) * 10);
}
const char *tripsText() { return gTripsText; }

uint64_t nowNs()
{
  uint64_t ns;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns;
}
uint64_t gStartNs;
uint32_t upS() { return uint32_t((nowNs() - gStartNs) / 1000000000ull); }

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  thermalNoteV(fmt, ap, 480);
  va_end(ap);
}

// Append to line[at]: the new end, clamped to the buffer (snprintf returns what the text wanted, not what fitted).
int catf(char *line, size_t size, int at, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
int catf(char *line, size_t size, int at, const char *fmt, ...)
{
  if (at < 0 || size_t(at) + 1 >= size) return at;
  va_list ap;
  va_start(ap, fmt);
  const int wanted = vsnprintf(line + at, size - size_t(at), fmt, ap);
  va_end(ap);
  if (wanted < 0) return at;
  return size_t(at) + size_t(wanted) >= size ? int(size - 1) : at + wanted;
}

struct Deci {
  char s[16];
  explicit Deci(int32_t d) { deciText(d, s, sizeof s); }
};

// Explicit ldr/str, as the other piano kexts do.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline uint64_t rd64(uintptr_t a)
{
  uint64_t v;
  __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(a) : "memory"); }

// ------------------------------------------------------------------------------------------------------------- MMIO
struct Window {
  IOMemoryMap *map;
  uintptr_t va;
  uint32_t bytes;
};
Window gTm[kControllers], gSrot[kControllers], gShmem, gMbox, gMboxRx;   // gMboxRx: read only
unsigned gMapFailures;

bool mapWindow(Window &w, uint64_t pa, uint32_t bytes, IOOptionBits access = 0)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache | access) : nullptr;
  if (m) m->release();
  if (!map) {
    ++gMapFailures;
    return false;
  }
  w = {map, uintptr_t(map->getVirtualAddress()), bytes};
  return true;
}

// Maps the 4 KiB page around a fast-channel register (the caller has checked the address against the SoC's SCMI windows,
// scmi::mapFastChannel); the map handle is kept in `map` for the owner to release.
uintptr_t mapFastRegister(uint64_t pa, uint32_t bytes, IOMemoryMap *&map)
{
  constexpr uint64_t kWindowBytes = 0x1000;
  const uint64_t offset = pa & (kWindowBytes - 1);
  if (offset + bytes > kWindowBytes || pa - offset > UINT64_MAX - kWindowBytes) return 0;
  auto *descriptor = IOMemoryDescriptor::withPhysicalAddress(pa - offset, kWindowBytes, kIODirectionInOut);
  if (!descriptor) return 0;
  map = descriptor->map(kIOMapAnywhere | kIOMapInhibitCache);
  descriptor->release();
  const uintptr_t base = map ? map->getVirtualAddress() : 0;
  if (base && base <= UINTPTR_MAX - offset) return base + offset;
  OSSafeReleaseNULL(map);
  return 0;
}

uint32_t tsensRead(void *, unsigned c, uint32_t off)
{
  if (c >= kControllers || !gTm[c].va || off + 4 > gTm[c].bytes) return 0xffffffffu;
  return rd32(gTm[c].va + off);
}
bool tsensMapped(void *, unsigned c) { return c < kControllers && gTm[c].va; }
const TsensIo kTsensIo = {nullptr, tsensRead, tsensMapped};
// The thermal thread's own: says which controller it is at.
bool tsensNext(void *, unsigned c)
{
  gStallStages.mark(stall::place(stall::Stage::sweep, int(c)), mach_absolute_time());
  return tsensMapped(nullptr, c);
}
const TsensIo kTsensPass = {nullptr, tsensRead, tsensNext};

uint32_t srotRead(unsigned c, uint32_t off)
{
  if (c >= kControllers || !gSrot[c].va || off + 4 > gSrot[c].bytes) return 0xffffffffu;
  return rd32(gSrot[c].va + off);
}

// SCMI channel (level 1 only reads it; the transport writes only with piano-cpufreq >= 1)
uint32_t shmRead(void *, uint32_t off) { return gShmem.va && off + 4 <= gShmem.bytes ? rd32(gShmem.va + off) : 0; }
void shmWrite(void *, uint32_t off, uint32_t v)
{
  if (gShmem.va && off + 4 <= gShmem.bytes) wr32(gShmem.va + off, v);
}
void ring(void *)
{
  __builtin_arm_dsb(0xf);
  if (gMbox.va) wr32(gMbox.va + scmi::kDoorbell, 1);
  __builtin_arm_dsb(0xf);
}
uint64_t scmiNowUs(void *) { return nowNs() / 1000; }
void scmiPause(void *, uint32_t us) { IODelay(us); }
void scmiSleep(void *, uint32_t ms) { IOSleep(ms); }

// ------------------------------------------------------------------------------------------------------------- CPU topology
// kDomains counts DT-mapped CPU clusters, independently of PROTOCOL_ATTRIBUTES.
constexpr unsigned kMaxCpus = 16, kDomains = 2;
// The GPU-active CPU floor (GpuActiveFloor.h, 2026-12-16): the pad2 knob session's sweep levels - the fastest level at or below
// 3532 MHz on cpu0-5 (its table top, 3532.8) and at or below 3513 MHz on cpu6-7 (3513.6, the level the session's sweep1 pinned;
// GB6's GPU score +2.9 % with both clusters there). Only a Governor floor request: Governor::enforce keeps it under the ceiling,
// so the thermal limit, the skin steps and the hard caps always win.
constexpr uint32_t kGpuFloorMhz[kDomains] = {3532, 3513};
struct Cpu {
  unsigned id, domain;
  uint32_t phys;
  processor_t processor;
  uint64_t selfNs;           // this thread's own time on the core (noteSelf), cumulative
  CoreLoad load;             // trailing load windows (Governor.h): active and own time at the last reading
  int32_t busy;              // the last window's busy per mille (-1 none): the WALT-like demand's input (Perf.h WaltCore)
  perf::WaltCore walt;
};
Cpu gCpus[kMaxCpus];
unsigned gCpuCount;
uint64_t gSelfNsTotal;       // this thread's own time on all cores, for the report
bool gRebase;                // the next load reading only starts a window (system wake or a clock measurement)

// This thread's own CPU time of a pass on the core it ran on: taken out of that core's busy figure. Not the wall time around it: a
// pass that stood still for seconds is not work.
void noteSelf(uint64_t ns)
{
  gSelfNsTotal += ns;
  const unsigned me = unsigned(cpu_number());
  for (unsigned i = 0; i < gCpuCount; ++i)
    if (gCpus[i].id == me) {
      gCpus[i].selfNs += ns;
      return;
    }
}

[[clang::noinline]] void readTopology()
{
  const ml_topology_info_t *t = ml_get_topology_info();
  gCpuCount = 0;
  for (unsigned i = 0; t && i < t->num_cpus && gCpuCount < kMaxCpus; ++i) {
    Cpu &c = gCpus[gCpuCount++];
    c.id = t->cpus[i].cpu_id;
    c.phys = t->cpus[i].phys_id;
    c.domain = (c.phys >> 16) & 0xff;   // MPIDR Aff2: cluster 0 = cpu0-5 (domain 0), cluster 1 = cpu6-7 (domain 1)
    c.processor = cpu_to_processor(int(c.id));
    c.selfNs = 0;
    c.load.fail();
    c.busy = -1;
    c.walt.reset();
  }
}

bool processorRunning(processor_t p)
{
  processor_basic_info_data_t info;
  mach_msg_type_number_t count = PROCESSOR_BASIC_INFO_COUNT;
  host_t host;
  return p && processor_info(p, PROCESSOR_BASIC_INFO, &host, processor_info_t(&info), &count) == KERN_SUCCESS && info.running;
}

// The active (USER + SYSTEM + NICE) time of one core in ns (XNU's per-processor recount, in scheduler ticks of 1/hz s:
// processor_info's PROCESSOR_CPU_LOAD_INFO, the same numbers host_processor_info gives top(1)). The idle ticks are not used: the
// display-on desktop undercounts them and "wall - idle" read ~96-100 % busy there.
bool activeNs(processor_t p, uint64_t &ns)
{
  processor_cpu_load_info_data_t info;
  mach_msg_type_number_t count = PROCESSOR_CPU_LOAD_INFO_COUNT;
  host_t host;
  if (!p || processor_info(p, PROCESSOR_CPU_LOAD_INFO, &host, processor_info_t(&info), &count) != KERN_SUCCESS) return false;
  const uint64_t ticks = uint64_t(info.cpu_ticks[CPU_STATE_USER]) + info.cpu_ticks[CPU_STATE_SYSTEM] + info.cpu_ticks[CPU_STATE_NICE];
  ns = ticks * (1000000000ull / uint64_t(hz > 0 ? hz : 100));
  return true;
}

// Busiest core of each domain over CoreLoad's trailing window, per mille, this thread's own time on each core left out; -1 until a
// window is ready (apart from the sustained-burst path), where no core could be read, and when rebasing after wake or a clock measurement.
void domainBusy(int32_t busy[kDomains])
{
  for (unsigned d = 0; d < kDomains; ++d) busy[d] = -1;
  const uint64_t now = nowNs();
  for (unsigned i = 0; i < gCpuCount; ++i) {
    Cpu &c = gCpus[i];
    uint64_t active = 0;
    if (c.domain >= kDomains || !activeNs(c.processor, active)) {
      c.load.fail();
      c.walt.reset();
      c.busy = -1;
      continue;
    }
    const int32_t b = c.load.read(now, active, c.selfNs, gRebase);
    if (b < 0) c.walt.reset();
    c.busy = b;
    if (b > busy[c.domain]) busy[c.domain] = b;
  }
  gRebase = false;
}

// About the core's clock in MHz: 200000 dependent adds (one cycle each on an in-order chain), the fastest of three runs; no device
// access. Interrupts stay enabled (an interrupt only makes a run slower, and the fastest run wins).
uint32_t chainMhz()
{
  uint64_t best = ~0ull;
  for (unsigned run = 0; run < 3; ++run) {
    uint64_t x = 0;
    const uint64_t t0 = mach_absolute_time();
    for (unsigned i = 0; i < 200; ++i) __asm__ volatile(".rept 1000\n\tadd %0, %0, #1\n\t.endr" : "+r"(x));
    const uint64_t dt = mach_absolute_time() - t0;
    if (dt < best) best = dt;
  }
  uint64_t ns;
  absolutetime_to_nanoseconds(best, &ns);
  return ns ? uint32_t(200000ull * 1000ull / ns) : 0;
}

// Each running core's clock, measured on that core (thread_bind + thread_block, as the kernel's own per-CPU loops do). It runs on
// every core, so the governor's next load window would count it as load there: that window is dropped (gRebase).
[[clang::noinline]] void measureClocks(uint32_t mhz[kMaxCpus], bool on[kMaxCpus], bool reverse = false)
{
  const Step at(stall::Stage::clocks);
  gRebase = true;
  for (unsigned step = 0; step < gCpuCount; ++step) {
    const unsigned i = reverse ? gCpuCount - 1 - step : step;
    mhz[i] = 0;
    on[i] = false;
    if (!processorRunning(gCpus[i].processor)) continue;
    thread_bind(gCpus[i].processor);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
      thread_block(THREAD_CONTINUE_NULL);
      if (unsigned(cpu_number()) != gCpus[i].id) continue;
      const uint32_t sample = chainMhz();
      if (sample && unsigned(cpu_number()) == gCpus[i].id) {
        mhz[i] = sample;
        on[i] = true;
        break;
      }
    }
  }
  thread_bind(PROCESSOR_NULL);
  thread_block(THREAD_CONTINUE_NULL);
}

// ------------------------------------------------------------------------------------------------------------- power source
IOService *copyService(const char *name)
{
  OSDictionary *match = IOService::serviceMatching(name);
  IOService *service = match ? IOService::copyMatchingService(match) : nullptr;
  OSSafeReleaseNULL(match);
  return service;
}

PowerSource powerSource(IOService *service)
{
  OSObject *external = service ? service->copyProperty("ExternalConnected") : nullptr;
  const auto *connected = OSDynamicCast(OSBoolean, external);
  const PowerSource source = !connected ? PowerSource::unknown : connected->isTrue() ? PowerSource::external : PowerSource::battery;
  OSSafeReleaseNULL(external);
  return source;
}

// PianoPower's AppleSmartBattery: CurrentCapacity in %, MaxCapacity 100.
int32_t batterySoc(IOService *service)
{
  OSObject *capacity = service ? service->copyProperty("CurrentCapacity") : nullptr;
  const auto *number = OSDynamicCast(OSNumber, capacity);
  const uint64_t value = number ? number->unsigned64BitValue() : 101;
  OSSafeReleaseNULL(capacity);
  return value <= 100 ? int32_t(value) : -1;
}

uint32_t gAndroidRequested;
struct sysctl_oid gAndroidOid;

int sysctlAndroidCpu(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = int(__atomic_load_n(&gAndroidRequested, __ATOMIC_ACQUIRE));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (!androidCpuRequestValid(value)) return EINVAL;
  __atomic_store_n(&gAndroidRequested, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}

void registerAndroidCpu()
{
  gAndroidOid.oid_parent = &sysctl__machdep_children;
  gAndroidOid.oid_number = OID_AUTO;
  gAndroidOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gAndroidOid.oid_name = "piano_cpufreq_android";
  gAndroidOid.oid_handler = sysctlAndroidCpu;
  gAndroidOid.oid_fmt = "I";
  gAndroidOid.oid_descr = "Root-only opt-in CPU ceiling step on external power";
  gAndroidOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gAndroidOid);
}

// ------------------------------------------------------------------------------------------------------------- perf (Perf.h)
// machdep.piano_cpufreq_perf (0 the policy before 2026-11-22, 1 the stock-level one), machdep.piano_cpufreq_perf_tick_ms (the load
// decision period in mode 1), machdep.piano_cpufreq_state (read only). The writes are root-only; the thread reads them each poll.
uint32_t gPerf;
uint32_t gHispeedMhz[kDomains];
PerfMaxLease gPerfMax;
uint32_t gPerfMaxOptions;
struct sysctl_oid gPerfMaxOid, gPerfMaxOptionsOid, gHispeedOid[kDomains];
volatile uint32_t gProfileNow;   // PianoPolicy's profile mode as last taken (machdep.piano_cpufreq_state profile=)
struct PerfDomain {
  uint32_t count;
  uint32_t khz[scmi::kMaxLevels];
  uint32_t set, ceilKhz, perfKhz, bursts;   // written by the thread only; the sysctl's reads may be one update old
  int32_t step;
  uint32_t limitKhz;   // the thermal limit's level (energy-e23: a ceiling under a mode's cap is told apart from the cap)
  int32_t hotDeci;     // the cluster's hottest cpu zone at the last tick (0.1 C; -9999 no valid reading)
  uint32_t ladDn, ladUp, ladClr, ladTrip;   // step_wise ladder counters and tripped flag
  // the full table (Perf.h fullopp): the scene's step and cap, the sweep pin, the firmware's level (LEVEL_GET) and the times it
  // differed from ours, the WALT-like demand of the last decision (kHz-equivalent)
  int32_t sceneStep;
  uint32_t sceneKhz, sweepKhz, fwKhz, demandKhz;
  ScmiReadback::Counts fw;
  uint32_t fcChecks, fcSame, fcDiffers;   // checks by the firmware's level word alone; it against the message's answer
  uint32_t requestedKhz, reasserts;
  uint64_t fwAtMs, maxMs, maxTopMs, maxLimitedMs, maxLightMs;
  uint64_t sinceNs, burstMs;
  // the launch clamp's telemetry (Perf.h PinStats): ms clamped under the thermal limit, launch windows the silicon gate refused
  uint64_t pinLimitedMs;
  uint32_t pinCancels;
  uint64_t totalNs[scmi::kMaxLevels];
  // the junction controller at the last tick (ProportionalJunction.h): 1 proportional; its stage, coupled ceiling (per mille),
  // hard clamp, control temperature (0.1 C)
  uint32_t jnProp, jnStage, jnPermille, jnClamp;
  int32_t jnControlDeci;
};
PerfDomain gPd[kDomains];
DramHoldLease gDramHold;
uint64_t gDramHoldDeadlineTicks;
IOLock *gDramHoldLock;
thread_call_t gDramHoldCall;
struct sysctl_oid gDramHoldOid;
IOLock *gCpuHoldLock;              // the lease's writers (gCpuHold, SchedulerCallbacks.inc)
thread_call_t gCpuHoldCall;        // its end, and the second try
uint64_t gCpuHoldRetry;            // when, 0: none
uint32_t gCpuHoldMhz = CpuHoldLease::kDefaultMhz;
struct sysctl_oid gCpuHoldOid, gCpuHoldMhzOid;
// What a cluster needs of the memory at its clock (cpuBus::Peak), or the top peak while a hold lease is live.
// Lock-free: called under Sm8750ClusterVotes' spin lock, including from scheduler callbacks.
uint32_t cpuMemoryKbps(unsigned d)
{
  const uint64_t deadline = __atomic_load_n(&gDramHoldDeadlineTicks, __ATOMIC_ACQUIRE);
  if (deadline && mach_absolute_time() < deadline) return Sm8750BandwidthHighestPeak;
  const auto &pd = gPd[d];
  const uint32_t level = __atomic_load_n(&pd.set, __ATOMIC_RELAXED);
  return Sm8750ClusterMemoryKbps(d, level < pd.count ? pd.khz[level] : 0);
}
uint32_t gCoolRecovery;
int32_t gJunctionTripDeci;
// the boosts' shared state (written by the launch listener, the input platform function and the thread; section below)
uint32_t gBoost = 1;
volatile uint32_t gInputFastAllowed;   // cpuTick keeps it in step with boostsAllowed; perfInputEvent's fast ramp honours it
uint64_t gLaunchNs, gInputNs;
uint32_t gLaunches, gInputs, gInputBy[5], gLaunchIgnored;
char gLastApp[40];
uint64_t gBoostMs[3];               // ms the CPU spent boosted, by perf::BoostKind
uint32_t gBoostStarts[3];
uint32_t gGpuCalls, gGpuTaken, gGpuState;   // gGpuState: 0 not asked yet, 1 taken, 2 unsupported (no more calls), 3 no PianoA830
bool gAboveRefused[kDomains];   // a level above sustained was refused: mode 2's burst stays at sustained for the boot
int32_t gSkinMilli;
uint32_t gSkinValid, gSkinUsed, gPerfReady;
struct sysctl_oid gPerfOid, gPerfTickOid, gPerfStateOid;
uint64_t gScmiSetSpinUs, gScmiSetSleeps;
uint32_t gScmiMessages, gScmiFailed, gScmiUnanswered, gScmiLastFailed, gFcLowered;   // gFcLowered: cpuLower
int32_t gScmiLastStatus;
uint32_t gLoadPeriodMs, gLoadSamples, gActivityKicks;   // the load period: 0 while load is an event
uint32_t gSensorPeriodMs, gSensorPolls, gIrqTrusted;
uint32_t gSweeps[kSweeps];                              // by Sweep: why the sensors were read
// the full table (Perf.h fullopp): machdep.piano_cpufreq_fullopp / _walt (0/1, root writes), the test-only sweep pins in MHz per
// cluster (machdep.piano_cpufreq_sweep0/1, 0 = off) and the clock request (machdep.piano_cpufreq_measure: 1 = measure each core's
// clock at the next poll; reads the number of measurements so far); the battery percentage the thread read last (-1 none), the
// limit's level; the last measurement (MHz per cpu, 0 off) and its uptime in ms
uint32_t gWalt, gSweepMhz[kDomains], gMeasureReq, gMeasures;
// machdep.piano_cpufreq_launch_clamp (root, 0/1; Perf.h, 2026-11-29) and the boost_limit latch's state as the thread last saw it
uint32_t gBoostLatch;
// the hardware safety envelope (Envelope.h): machdep.piano_cpufreq_skin_policy / _battery_guard (root 0/1) and, as the thread saw
// them last, per cluster the skin curve's rung (-1 none) and cap (kHz, 0 none), the battery temperature (milli-C; its sources: bit 0
// the ADC thermistor, bit 1 PianoPower's reading) and the guard's level (Envelope.h BatteryHeat)
uint32_t gSkinPolicy = 1, gBatteryGuardOn = 1, gEnvKhz[kDomains], gBattSrc, gBattHeat, gBattValid;
int32_t gEnvSkinMilli;
uint32_t gEnvSkinValid;
int32_t gEnvStep[kDomains] = {-1, -1}, gBattMilli;
struct sysctl_oid gSkinPolicyOid, gBatteryGuardOid, gGpuBatteryStateOid, gGpuFloorOid;
uint64_t gGpuBatterySample;
int sysctlGpuBatteryState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  const uint64_t sample = __atomic_load_n(&gGpuBatterySample, __ATOMIC_ACQUIRE);
  const unsigned source = (sample >> 8) & 3, rung = sample & 7;
  static const char *const names[] = {"missing", "adc", "PianoPower", "adc+PianoPower"};
  char temp[16], line[112];
  if (source) snprintf(temp, sizeof temp, "%d", int32_t(sample >> 32));
  else strlcpy(temp, "unknown", sizeof temp);
  snprintf(line, sizeof line, "pack_mC=%s source=%s enabled=%u rung=%u level=%u", temp, names[source],
           unsigned((sample >> 3) & 1), rung, unsigned(pianogpu::packLevel(rung)));
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}
// The GPU-active CPU floor (GpuActiveFloor.h, 2026-12-16): machdep.piano_cpufreq_gpu_floor (read-only) - the state as the CPU
// thread last decided it, for the pad check (engage/release counters, the reason, the 100 ms means of the load and of the busy).
uint32_t gGpuFloorOn, gGpuFloorReason, gGpuFloorEngages, gGpuFloorReleases, gGpuFloorAvg, gGpuFloorBusy;
// the heat gate per cluster (GpuFloorHeatGate): 1 while closed, and its closes so far
uint32_t gGpuFloorHot[2], gGpuFloorHeatCloses[2];
// machdep.piano_cpufreq_gpu_floor_mhz (root writes): 0 off (the default), -1 the levels of 2026-12-16, N MHz
// (GpuActiveFloor.h gpuFloorTargetMhz)
uint32_t gGpuFloorMhz = perf::kGpuFloorShippedMhz;
struct sysctl_oid gGpuFloorMhzOid;
int sysctlGpuFloorMhz(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  const uint32_t now = __atomic_load_n(&gGpuFloorMhz, __ATOMIC_ACQUIRE);
  int value = now == perf::kGpuFloorLegacy ? -1 : int(now);
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value < -1 || value > 5000) return EINVAL;
  __atomic_store_n(&gGpuFloorMhz, value < 0 ? perf::kGpuFloorLegacy : uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int sysctlGpuFloorState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  const uint32_t on = __atomic_load_n(&gGpuFloorOn, __ATOMIC_ACQUIRE), reason = __atomic_load_n(&gGpuFloorReason, __ATOMIC_ACQUIRE),
                avg = __atomic_load_n(&gGpuFloorAvg, __ATOMIC_ACQUIRE), busy = __atomic_load_n(&gGpuFloorBusy, __ATOMIC_ACQUIRE);
  char line[192];
  // avg is the load (busy x GPU clock / top clock), the quantity against the 85 % threshold; busy the unscaled mean, appended
  // so that readers of the line up to releases= keep their fields.
  snprintf(line, sizeof line, "state=%s reason=%s avg=%u.%u%% engages=%u releases=%u busy=%u.%u%%", on ? "on" : "off",
           perf::gpuFloorReasonName(reason <= 3 ? perf::GpuFloorReason(reason) : perf::GpuFloorReason::idle), avg / 10, avg % 10,
           __atomic_load_n(&gGpuFloorEngages, __ATOMIC_ACQUIRE), __atomic_load_n(&gGpuFloorReleases, __ATOMIC_ACQUIRE), busy / 10,
           busy % 10);
  const size_t used = strlen(line);
  snprintf(line + used, sizeof line - used, " heat=%u,%u heat_closes=%u,%u", __atomic_load_n(&gGpuFloorHot[0], __ATOMIC_ACQUIRE),
           __atomic_load_n(&gGpuFloorHot[1], __ATOMIC_ACQUIRE), __atomic_load_n(&gGpuFloorHeatCloses[0], __ATOMIC_ACQUIRE),
           __atomic_load_n(&gGpuFloorHeatCloses[1], __ATOMIC_ACQUIRE));
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}
int sysctlEnvelopeInt(struct sysctl_oid *oid, void *, int which, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  uint32_t *slot = which == 1 ? &gBatteryGuardOn : &gSkinPolicy;
  int value = int(__atomic_load_n(slot, __ATOMIC_ACQUIRE));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value < 0 || value > 1) return EINVAL;
  __atomic_store_n(slot, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
// The skin policy PianoA830 reads (piano_skin_temps version 2, "piano-thermal-skin-temps"): machdep.piano_cpufreq_skin_policy once the
// CPU governor runs, its boot default (piano-cpufreq-skin-policy) before or without it. One switch for the CPU and the GPU skin curves.
uint32_t skinPolicyNow()
{
  return __atomic_load_n(&gPerfReady, __ATOMIC_ACQUIRE) ? __atomic_load_n(&gSkinPolicy, __ATOMIC_ACQUIRE) : gEnvArgs.skinPolicy;
}
// the power states (Perf.h PowerState): machdep.piano_cpufreq_ac_floor and _lpm_cap (root; 0 off, else cpu6-7's MHz), and as the
// thread saw them last: the state, the charger's capability (mW, 0 none; Perf.h chargerCapabilityMw) and its gate, whether the
// floor / the cap applied
// the battery-balance latch (Perf.h BalanceGate): machdep.piano_cpufreq_ac_hold_pct / _ac_drop_pct (root 0..101; 101 = never),
// and as the thread saw them last: the net current (mA, + charging), its window mean, the return hold in force
uint32_t gAcHoldPct = 80, gAcDropPct = 70, gBatteryMeanValid, gAcReturnMs;
int32_t gBatteryMa, gBatteryMeanMa;
uint32_t gBatteryStrictPct, gBatteryStrict;   // machdep.piano_cpufreq_battery_strict_pct (root, 0 off) and the verdict last seen
int32_t gSocPct = -1;                          // the state of charge the power states last read (any perf policy)
uint32_t gAcFloorMhz, gAcFloorOn, gLpmCapMhz, gLpmCapOn, gPowerState = uint32_t(perf::PowerState::batteryAuto), gInputMw, gInputStrong;
int32_t gSoc = -1;
uint32_t gSocLevel, gClkMhz[kMaxCpus];
bool gClkOn[kMaxCpus];
uint64_t gClkAtMs;
struct sysctl_oid gCpuHotOid, gPropJunctionOid, gFulloppOid, gWaltOid, gSweepOid[kDomains], gMeasureOid, gLaunchClampOid, gAcFloorOid, gLpmCapOid, gBatteryStrictOid, gAcHoldOid, gAcDropOid;
void (*gKick)(void);                // the thread's wake-up (set in start)

#include "SchedulerCallbacks.inc"
#include "StallWatch.inc"
#include "StorageVote.inc"

struct sysctl_oid gSchedOid, gSchedutilOid;

struct sysctl_oid gKnobTableOid, gKnobAutoOid;
bool gPerfMaxTablePending;
uint32_t gCpuKnobRevision;

uint32_t *const gCpuKnobSlots[] = {&gCpuHotC, &gLaunchClamp, &gPerfTickMs, &gSchedutil, &gFullopp};
static_assert(sizeof gCpuKnobSlots / sizeof gCpuKnobSlots[0] == knobs::perfMax);

// The table lock also orders sysctl writes against the poll. FastChannel
// callbacks use their original atomic and never acquire this lock.
void applyCpuKnobs()
{
  ++gCpuKnobRevision;
  const bool disable = __atomic_load_n(&gSchedutil, __ATOMIC_ACQUIRE) && !gCpuKnobs.effective(knobs::schedutil);
  for (unsigned i = 0; i < knobs::perfMax; ++i)
    __atomic_store_n(gCpuKnobSlots[i], gCpuKnobs.effective(i), __ATOMIC_RELEASE);
  if (disable) {
    CallbackScope scope(gGate);
    if (scope.admitted) synchronizeWriters();
  }
}

void applyPerfMaxDefault()
{
  gPerfMax.set(0, 0);
  gPerfMaxTablePending = gCpuKnobs.effective(knobs::perfMax) != 0;
}

struct CpuKnobSnapshot {
  uint32_t hot, tickMs, revision;
  bool fullopp, launchClamp, schedutil;
};

[[clang::noinline]] CpuKnobSnapshot selectCpuKnobs(perf::PowerState state)
{
  const Step at(stall::Stage::knobs);
  char changes[144] = {};
  const char *previous = nullptr;
  CpuKnobSnapshot result;
  {
    pianoknobctl::Lock lock(gCpuKnobLock);
    if (gCpuKnobs.state() != state) {
      uint32_t before[knobs::cpuKnobCount];
      for (unsigned i = 0; i < knobs::cpuKnobCount; ++i) before[i] = gCpuKnobs.effective(i);
      previous = perf::powerStateName(gCpuKnobs.state());
      gCpuKnobs.select(state);
      applyCpuKnobs();
      if (before[knobs::perfMax] != gCpuKnobs.effective(knobs::perfMax)) applyPerfMaxDefault();
      int end = 0;
      for (unsigned i = 0; i < knobs::cpuKnobCount; ++i)
        if (before[i] != gCpuKnobs.effective(i))
          end = catf(changes, sizeof changes, end, " %s=%u", knobs::kCpuKnobs[i].name, gCpuKnobs.effective(i));
    }
    result = {gCpuKnobs.effective(knobs::hot), gCpuKnobs.effective(knobs::perfTickMs), gCpuKnobRevision,
              gCpuKnobs.effective(knobs::fullopp) != 0, gCpuKnobs.effective(knobs::launchClamp) != 0,
              gCpuKnobs.effective(knobs::schedutil) != 0};
  }
  if (previous) note("knob state %s -> %s:%s", previous, perf::powerStateName(state), changes[0] ? changes : " no value changes");
  return result;
}

int sysctlCpuKnob(struct sysctl_oid *oid, void *, int which, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = int(__atomic_load_n(gCpuKnobSlots[which], __ATOMIC_ACQUIRE));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (knobs::kCpuKnobs[which].clamp(value) != uint32_t(value)) return EINVAL;
  {
    pianoknobctl::Lock lock(gCpuKnobLock);
    gCpuKnobs.setOverride(unsigned(which), uint32_t(value));
    applyCpuKnobs();
  }
  if (gKick) gKick();
  return 0;
}

int sysctlKnobAuto(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value;
  {
    pianoknobctl::Lock lock(gCpuKnobLock);
    value = int(gCpuKnobs.overrideCount());
  }
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value != 1) return EINVAL;
  {
    pianoknobctl::Lock lock(gCpuKnobLock);
    const bool resetLease = gCpuKnobs.overridden(knobs::perfMax);
    gCpuKnobs.clearOverrides();
    applyCpuKnobs();
    if (resetLease) applyPerfMaxDefault();
  }
  if (gKick) gKick();
  return 0;
}

int sysctlKnobTable(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  char text[256];
  {
    pianoknobctl::Lock lock(gCpuKnobLock);
    gCpuKnobs.format(text, sizeof text, true);
  }
  const int status = SYSCTL_OUT(req, text, strlen(text) + 1);
  if (status || !req->newptr) return status;
  const int error = pianoknobctl::readTableWrite(req, text, sizeof text);
  if (error && error != EINVAL) return error;
  bool replaced = false;
  if (!error) {
    pianoknobctl::Lock lock(gCpuKnobLock);
    const uint32_t previous = gCpuKnobs.effective(knobs::perfMax);
    replaced = gCpuKnobs.replace(text);
    if (replaced) {
      applyCpuKnobs();
      if (previous != gCpuKnobs.effective(knobs::perfMax)) applyPerfMaxDefault();
    }
  }
  if (!replaced) {
    note("knob table: malformed machdep.piano_knob_table write");
    return EINVAL;
  }
  if (gKick) gKick();
  return 0;
}

int sysctlSched(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char line[256];
  // saturated_snaps: poll decisions at the top step; then the share of a core a request aims at, and the one that asks for the top.
  snprintf(line, sizeof line, "fc_ready=%u schedutil=%u csw_updates=%llu quantum_updates=%llu fc_level_changes=%llu "
           "saturated_snaps=%llu target_permille=%u boost_permille=%u",
           __atomic_load_n(&gFcReady, __ATOMIC_ACQUIRE), __atomic_load_n(&gSchedutil, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gCswUpdates, __ATOMIC_RELAXED), __atomic_load_n(&gQuantumUpdates, __ATOMIC_RELAXED),
           __atomic_load_n(&gFcChanges, __ATOMIC_RELAXED), __atomic_load_n(&gSaturatedSnaps, __ATOMIC_RELAXED),
           schedutil::kTargetPermille, schedutil::kBoostPermille);
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}

// machdep.piano_thermal_gap: one line of totals, then the last gaps over their limit, the newest first.
struct sysctl_oid gStallOid;
int sysctlStall(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  constexpr size_t size = 2560;
  if (!req->oldptr) return SYSCTL_OUT(req, nullptr, size);
  constexpr size_t room = size + sizeof(stall::Record::Copy);
  auto *copy = static_cast<stall::Record::Copy *>(IOMallocData(room));
  if (!copy) return ENOMEM;
  char *text = reinterpret_cast<char *>(copy + 1);
  if (!gStallRecord.copy(*copy)) {
    IOFreeData(copy, room);
    return EAGAIN;
  }
  // the pass in progress, when it is late already
  const auto due = gStall.due();
  const uint64_t now = mach_absolute_time(), from = gStall.passEnd();
  const bool late = due.at && now > due.at;
  uint64_t lateNs = 0;
  if (late && now > from) absolutetime_to_nanoseconds(now - from, &lateNs);
  int at = snprintf(text, size, "limit_ms=%u hot_limit_ms=%u rest_limit_ms=%u longest_ms=%u longest_rest_ms=%u over=%u acted=%u late_now_ms=%llu "
                    "stage_now=%s core_now=%d signal_now=%s",
                    stall::kLimitMs[2], stall::kLimitMs[3], stall::kLimitMs[1], copy->longestLoadMs, copy->longestRestMs, copy->over,
                    __atomic_load_n(&gStallActs, __ATOMIC_RELAXED), (unsigned long long)(lateNs / 1000000ull),
                    stall::PlaceText(gStallStages.now()).s, late && due.seen ? gStallProbe.core() : -2,
                    late && due.seen ? stall::answerName(gStallProbe.answer()) : "-");
  for (unsigned i = 0; i < copy->kept; ++i) {
    const auto &g = copy->gaps[i];
    at = catf(text, size, at, "\nup_ms=%llu len_ms=%u late_ms=%u limit_ms=%u pace=%s stage=%s own_us=%u cpu=%u>%u watch=%u core=%d signal=%s "
              "irq=%u:%u irq_others=%u irq_timer=%u irq_signals=%u irq_ms=%u",
              (unsigned long long)g.upMs, g.ms, g.lateMs, stall::kLimitMs[unsigned(g.pace)], stall::paceName(g.pace),
              stall::PlaceText(g.stage).s, g.ownUs, g.from, g.to, unsigned(g.acted), g.core, stall::answerName(g.answer),
              g.irqs.top, g.irqs.count, g.irqs.others, g.irqs.timer, g.irqs.signals, g.irqs.ms);
  }
  const int status = SYSCTL_OUT(req, text, strlen(text) + 1);
  IOFreeData(copy, room);
  return status;
}

int sysctlPropJunction(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = int(__atomic_load_n(&gPropJunction, __ATOMIC_ACQUIRE));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(&gPropJunction, uint32_t(value), __ATOMIC_RELEASE);
  if (gKick) gKick();
  return 0;
}

uint32_t effectiveHispeedKhz(unsigned d, bool highPowerFullOpp)
{
  const auto &pd = gPd[d];
  const uint32_t bootMhz = (d == 1 && !gArgs.hispeed1Given && !highPowerFullOpp)
                               ? (perf::kCluster1[0].khz / 1000)
                               : gArgs.hispeed[d];
  return hispeedKhz(__atomic_load_n(&gHispeedMhz[d], __ATOMIC_ACQUIRE), bootMhz,
                    d == 0 && !gArgs.hispeed0Given && highPowerFullOpp && pd.count, pd.count ? pd.khz[pd.count - 1] : 0);
}

int sysctlHispeed(struct sysctl_oid *oid, void *, int d, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  const auto &pd = gPd[d];
  if (!pd.count) return ENXIO;
  const bool highPowerFullOpp = __atomic_load_n(&gProfileNow, __ATOMIC_ACQUIRE) == unsigned(Profile::performance) &&
      __atomic_load_n(&gPerf, __ATOMIC_ACQUIRE) && __atomic_load_n(&gFullopp, __ATOMIC_ACQUIRE);
  int value = int(effectiveHispeedKhz(unsigned(d), highPowerFullOpp) / 1000);
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (!validHispeedMhz(value, pd.khz[0], pd.khz[pd.count - 1])) return EINVAL;
  __atomic_store_n(&gHispeedMhz[d], uint32_t(value), __ATOMIC_RELEASE);
  if (gKick) gKick();
  return 0;
}

int sysctlPerfMax(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = gPerfMax.active(nowNs() / 1000000ull);
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value < 0) return EINVAL;
  {
    pianoknobctl::Lock lock(gCpuKnobLock);
    const uint32_t seconds = knobs::kCpuKnobs[knobs::perfMax].clamp(value);
    if (!gPerfMax.set(seconds, nowNs() / 1000000ull)) return EBUSY;
    gCpuKnobs.setOverride(knobs::perfMax, seconds);
    gPerfMaxTablePending = false;
  }
  if (value) {
    CallbackScope scope(gGate);
    if (scope.admitted) synchronizeWriters();
  }
  if (gKick) gKick();
  return 0;
}

void dramHoldExpireCall(thread_call_param_t, thread_call_param_t)
{
  const uint64_t now = mach_absolute_time();
  uint64_t d = __atomic_load_n(&gDramHoldDeadlineTicks, __ATOMIC_ACQUIRE);
  while (d && now >= d &&
         !__atomic_compare_exchange_n(&gDramHoldDeadlineTicks, &d, 0ull, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
  }
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(now, &ns);
  (void)gDramHold.remainingMs(ns / 1000000ull);
  cpuBus::need();
}

void clearDramHold()
{
  if (gDramHoldLock) IOLockLock(gDramHoldLock);
  __atomic_store_n(&gDramHoldDeadlineTicks, 0ull, __ATOMIC_RELEASE);
  gDramHold.clear(nowNs() / 1000000ull);
  if (gDramHoldCall) thread_call_cancel(gDramHoldCall);
  if (gDramHoldLock) IOLockUnlock(gDramHoldLock);
}

int sysctlDramHoldMs(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = int(gDramHold.remainingMs(nowNs() / 1000000ull));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value < 0 || value > int(DramHoldLease::kMaxHoldMs))
    return gDramHold.set(value, nowNs() / 1000000ull);
  if (gDramHoldLock) IOLockLock(gDramHoldLock);
  const uint64_t nowTicks = mach_absolute_time();
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(nowTicks, &ns);
  const int err = gDramHold.set(value, ns / 1000000ull);
  if (!err) {
    if (value > 0) {
      uint64_t deltaTicks = 0;
      nanoseconds_to_absolutetime(uint64_t(uint32_t(value)) * 1000000ull, &deltaTicks);
      const uint64_t deadlineTicks = nowTicks + deltaTicks;
      __atomic_store_n(&gDramHoldDeadlineTicks, deadlineTicks, __ATOMIC_RELEASE);
      if (gDramHoldCall) thread_call_enter_delayed(gDramHoldCall, deadlineTicks);
    } else {
      __atomic_store_n(&gDramHoldDeadlineTicks, 0ull, __ATOMIC_RELEASE);
      if (gDramHoldCall) thread_call_cancel(gDramHoldCall);
    }
  }
  if (gDramHoldLock) IOLockUnlock(gDramHoldLock);
  if (err) return err;
  cpuBus::need();
  return 0;
}

// Under gCpuHoldLock, at every change of the lease. What cannot be set at once is tried again after the longest limit between two
// writes (schedutil::kDownRateLimitUs), and then left to a pass: a program that writes all the time cannot call for one each time.
void cpuHoldChanged(uint64_t now, bool again)
{
  const bool there = cpuHoldApply();
  if (there || again) gCpuHoldRetry = 0;
  if (!there && again && gKick) gKick();
  if (!there && !again && !gCpuHoldRetry) {
    uint64_t wait = 0;
    nanoseconds_to_absolutetime((schedutil::kDownRateLimitUs + 1000) * 1000ull, &wait);
    gCpuHoldRetry = now + wait;
  }
  uint64_t at = gCpuHold.live(now) ? gCpuHold.until() : 0;
  if (gCpuHoldRetry && (!at || gCpuHoldRetry < at)) at = gCpuHoldRetry;
  if (!gCpuHoldCall) return;
  if (at) thread_call_enter_delayed(gCpuHoldCall, at);
  else thread_call_cancel(gCpuHoldCall);
}

void cpuHoldCall(thread_call_param_t, thread_call_param_t)
{
  IOLockLock(gCpuHoldLock);
  const uint64_t now = mach_absolute_time();
  cpuHoldChanged(now, gCpuHoldRetry && now >= gCpuHoldRetry);
  IOLockUnlock(gCpuHoldLock);
}

// Before the thermal thread parks: a parked cluster stays at the level it has. on: until the tablet is awake again.
void cpuHoldBar(bool on)
{
  if (!gCpuHoldLock) return;
  IOLockLock(gCpuHoldLock);
  const uint64_t now = mach_absolute_time();
  const bool was = gCpuHold.live(now);
  gCpuHold.bar(on, now);
  gCpuHoldRetry = 0;
  if (on && gCpuHoldCall) thread_call_cancel(gCpuHoldCall);
  if (was && on && !cpuHoldApply()) {
    IOSleep(schedutil::kDownRateLimitUs / 1000 + 1);
    cpuHoldApply();
  }
  IOLockUnlock(gCpuHoldLock);
}

uint32_t ticksToMs(uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(ticks, &ns);
  return uint32_t((ns + 999999ull) / 1000000ull);
}
uint32_t cpuHoldLeftMs()
{
  const uint64_t now = mach_absolute_time(), until = gCpuHold.until();
  return until > now ? ticksToMs(until - now) : 0;
}

int sysctlCpuHoldMs(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = int(cpuHoldLeftMs());
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (!CpuHoldLease::valid(value)) return EINVAL;
  uint64_t span = 0;
  nanoseconds_to_absolutetime(uint64_t(value) * 1000000ull, &span);
  IOLockLock(gCpuHoldLock);
  const uint64_t now = mach_absolute_time();
  const int error = gCpuHold.set(value, now, span);
  if (!error) cpuHoldChanged(now, false);
  IOLockUnlock(gCpuHoldLock);
  return error;
}

int sysctlCpuHoldMhz(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = int(__atomic_load_n(&gCpuHoldMhz, __ATOMIC_ACQUIRE));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value < 0 || value > int(CpuHoldLease::kMaxMhz)) return EINVAL;
  IOLockLock(gCpuHoldLock);
  const uint64_t now = mach_absolute_time();
  __atomic_store_n(&gCpuHoldMhz, uint32_t(value), __ATOMIC_RELEASE);
  gCpuHold.setKhz(capKhz(uint32_t(value)));
  if (gCpuHold.live(now)) cpuHoldChanged(now, false);
  IOLockUnlock(gCpuHoldLock);
  return 0;
}

int sysctlPerfInt(struct sysctl_oid *oid, void *, int which, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  uint32_t *slot = which == 3 ? &gWalt : which == 4 ? &gSweepMhz[0]
                 : which == 5 ? &gSweepMhz[1] : which == 6 ? &gMeasures : which == 8 ? &gAcFloorMhz
                 : which == 9 ? &gLpmCapMhz : which == 10 ? &gBatteryStrictPct : which == 11 ? &gAcHoldPct
                 : which == 12 ? &gAcDropPct : which == 13 ? &gPerfMaxOptions : &gPerf;
  int value = int(__atomic_load_n(slot, __ATOMIC_ACQUIRE));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  const bool bad = which == 3 ? (value < 0 || value > 1)
                 : which == 4 || which == 5 ? (value < 0 || value > 5000)
                 : which == 6 ? value != 1
                 : which == 8 ? (value < 0 || value > int(perf::kAcFloorMaxMhz))
                 : which == 9 ? (value != 0 && (value < 1017 || value > 4320))
                 : which == 10 ? (value < 0 || value > 100)
                 : which == 11 || which == 12 ? (value < 0 || value > 101)
                 : which == 13 ? value < 0
                 : (value < 0 || value > 2);
  if (bad) return EINVAL;
  if (which == 6) {   // a request, not a value: the thread measures at its next poll and counts gMeasures
    __atomic_store_n(&gMeasureReq, 1u, __ATOMIC_RELEASE);
    if (gKick) gKick();
    return 0;
  }
  __atomic_store_n(slot, uint32_t(value), __ATOMIC_RELEASE);
  if (which == 13 && gKick) gKick();
  return 0;
}

// gpu-votes-follow (2026-11-29): the busiest cluster's frequency now (MHz, the level the thread set last), for PianoA830's followed host
// DDR vote ("piano-thermal-cpu-mhz"); 0 before the perf domains are ready. Lock-free: whole words the thread writes, one update old at
// most, as the sysctl's reads.
uint32_t cpuMhzNow()
{
  if (!__atomic_load_n(&gPerfReady, __ATOMIC_ACQUIRE)) return 0;
  uint32_t mhz = 0;
  for (unsigned d = 0; d < kDomains; ++d) {
    const PerfDomain &pd = gPd[d];
    const uint32_t count = __atomic_load_n(&pd.count, __ATOMIC_RELAXED);
    const uint32_t set = __atomic_load_n(&pd.set, __ATOMIC_RELAXED);
    if (!count || count > scmi::kMaxLevels || set >= count) continue;
    const uint32_t m = __atomic_load_n(&pd.khz[set], __ATOMIC_RELAXED) / 1000;
    if (m > mhz) mhz = m;
  }
  return mhz;
}

// The GPU going from idle to busy starts the work guard at once (review P1-4 b). The one call the GPU kext makes into this one on
// its own carries it: gpu-votes-follow's CPU input ("piano-thermal-cpu-mhz", from the DCVS thread at most every 200 ms while it
// runs; mode 1's default). When the thread last saw the GPU idle (gGpuIdleSeen, from passLoad while load is an event) and the
// DCVS load word now says work, the thread is kicked once. Without the follow there is no such call: the rest sweep's second.
// Any context, lock-free.
volatile uint32_t gGpuIdleSeen;
void gpuWorkNotice(uint64_t nowMs)
{
  if (!__atomic_load_n(&gGpuIdleSeen, __ATOMIC_ACQUIRE)) return;
  if (PianoGpuLoad::recent(adreno830_dcvs_load(), nowMs).loadPermille < AtWork::kOnPermille) return;
  if (!__atomic_exchange_n(&gGpuIdleSeen, 0u, __ATOMIC_ACQ_REL)) return;
  gStall.pull(mach_absolute_time(), stall::Pace::load);
  irq::hookKick();
}

IOLock *gThermalLogLock;
char gBoardLine[480], gTransitionLine[192];
uint32_t gScmiDomains;
char gLimitLine[kDomains][192], gOtherDomains[256];  // extra domains are logged in full at discovery

// Own frames: the head's variadic outgoing area and the bus snapshot are not live in sysctlPerfState's
// (384-byte -Wframe-larger-than).
__attribute__((noinline)) int perfStateHead(char *buf, size_t size, uint64_t now)
{
  return snprintf(buf, size, "perf=%u profile=%u above_refused=%u/%u tick_ms=%u skin_mC=%d skin_valid=%u skin_inputs=%#x "
                    "uptime_ms=%llu boost=%u "
                    "launches=%u inputs=%u launch_boosts=%u input_boosts=%u launch_boost_ms=%llu input_boost_ms=%llu gpu_boost=%u/%u/%u",
                    __atomic_load_n(&gPerf, __ATOMIC_ACQUIRE), __atomic_load_n(&gProfileNow, __ATOMIC_ACQUIRE), gAboveRefused[0] ? 1u : 0u,
                    gAboveRefused[1] ? 1u : 0u, __atomic_load_n(&gPerfTickMs, __ATOMIC_ACQUIRE), gSkinMilli,
                    gSkinValid, gSkinUsed, (unsigned long long)(now / 1000000ull), __atomic_load_n(&gBoost, __ATOMIC_ACQUIRE),
                    __atomic_load_n(&gLaunches, __ATOMIC_RELAXED), __atomic_load_n(&gInputs, __ATOMIC_RELAXED), gBoostStarts[2],
                    gBoostStarts[1], (unsigned long long)gBoostMs[2], (unsigned long long)gBoostMs[1], gGpuCalls, gGpuTaken, gGpuState);
}
__attribute__((noinline)) int perfStateCpuBus(char *buf, size_t size, int at)
{
  const auto bus = cpuBus::status();
  at = catf(buf, size, at, " | cpu_bcm=%u ready=%u want_kBps=%u applied_kBps=%u changes=%u failures=%u park_failures=%u error=%d",
            unsigned(cpuIccEnabled()), bus.ready, bus.requestedKBps, bus.appliedKBps, bus.changes, bus.failures, bus.parkFailures, bus.error);
  if (bus.ready)
    at = catf(buf, size, at, " mc0_width_unit_y=%u/%u/%u sh0_width_unit_y=%u/%u/%u",
              bus.mc0.width, bus.mc0.unit, bus.mc0.peak, bus.sh0.width, bus.sh0.unit, bus.sh0.peak);
  at = catf(buf, size, at, " ddr_skip_mhz=%u ddr_max_mhz=%u", bus.ddrSkipMhz, bus.ddrMaxMhz);
  at = catf(buf, size, at, " dram_hold_ms=%u", gDramHold.remainingMs(nowNs() / 1000000ull));
  return at;
}
[[clang::noinline]] int perfStateCpuHold(char *buf, size_t size, int at)
{
  if (!gCpuHoldLock) return at;
  IOLockLock(gCpuHoldLock);
  const uint64_t held = gCpuHold.held(mach_absolute_time());
  IOLockUnlock(gCpuHoldLock);
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(held, &ns);
  return catf(buf, size, at, " cpufreq_hold_ms=%u cpufreq_hold_mhz=%u cpufreq_holds=%u cpufreq_held_ms=%llu", cpuHoldLeftMs(),
              __atomic_load_n(&gCpuHoldMhz, __ATOMIC_ACQUIRE), gCpuHold.taken(), (unsigned long long)(ns / 1000000ull));
}
int sysctlPerfState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  constexpr size_t size = 3840 + 640 + sizeof gBoardLine + sizeof gTransitionLine;   // allow for the later fields
  if (!req->oldptr) return SYSCTL_OUT(req, nullptr, size);
  constexpr size_t room = size + scmi::kMaxLevels * sizeof(uint64_t);
  static_assert(size % alignof(uint64_t) == 0);
  auto *buf = static_cast<char *>(IOMallocData(room));
  if (!buf) return ENOMEM;
  auto *const levelNs = reinterpret_cast<uint64_t *>(buf + size);
  const uint64_t now = nowNs();
  int at = perfStateHead(buf, size, now);
  const unsigned domains = __atomic_load_n(&gScmiDomains, __ATOMIC_ACQUIRE);
  at = catf(buf, size, at, " scmi_domains=%u", domains);
  const bool fullFields = gBootFullopp || gArgs.sweep || __atomic_load_n(&gFullopp, __ATOMIC_ACQUIRE);
  const bool ready = __atomic_load_n(&gPerfReady, __ATOMIC_ACQUIRE);
  for (unsigned d = 0; d < kDomains && d < domains; ++d) {
    const PerfDomain &pd = gPd[d];
    if (!ready || !pd.count) {
      if (gThermalLogLock) IOLockLock(gThermalLogLock);
      at = catf(buf, size, at, " | d%u%s", d, gLimitLine[d]);
      if (gThermalLogLock) IOLockUnlock(gThermalLogLock);
      continue;
    }
    const bool live = schedResidency(d, levelNs);
    const uint32_t level = __atomic_load_n(&pd.set, __ATOMIC_RELAXED), set = level < pd.count ? level : 0;
    at = catf(buf, size, at, " | c%u now_mhz=%u ceil_mhz=%u perfcap_mhz=%u step=%d bursts=%u burst_ms=%llu res_ms=", d,
              pd.khz[set] / 1000, pd.ceilKhz / 1000, pd.perfKhz / 1000, pd.step, pd.bursts, (unsigned long long)pd.burstMs);
    for (unsigned i = 0; i < pd.count; ++i) {
      uint64_t ns = live ? levelNs[i] : pd.totalNs[i];
      if (!live && i == set && now > pd.sinceNs) ns += now - pd.sinceNs;
      at = catf(buf, size, at, "%s%u:%llu", i ? "," : "", pd.khz[i] / 1000, (unsigned long long)(ns / 1000000ull));
    }
    // appended after the residency list, so the parsers of the fields before it keep working
    at = catf(buf, size, at, " limit_mhz=%u hot_dC=%d lad_dn=%u lad_up=%u lad_clr=%u lad_trip=%u",
              pd.limitKhz / 1000, pd.hotDeci,
              __atomic_load_n(&pd.ladDn, __ATOMIC_RELAXED), __atomic_load_n(&pd.ladUp, __ATOMIC_RELAXED),
              __atomic_load_n(&pd.ladClr, __ATOMIC_RELAXED), __atomic_load_n(&pd.ladTrip, __ATOMIC_RELAXED));
    if (fullFields)   // the full table's fields after the older ones (their parsers keep working)
      at = catf(buf, size, at, " scene_step=%d scene_mhz=%u sweep_mhz=%u fw_mhz=%u fw_checks=%u fw_mismatch=%u demand_mhz=%u"
                " pin_limited_ms=%llu pin_cancels=%u fw_under=%u fw_over=%u",
                pd.sceneStep, pd.sceneKhz / 1000, pd.sweepKhz / 1000, pd.fwKhz / 1000, pd.fw.checks, pd.fw.mismatches, pd.demandKhz / 1000,
                (unsigned long long)pd.pinLimitedMs, pd.pinCancels, pd.fw.under, pd.fw.over);
    at = catf(buf, size, at, " req_mhz=%u fw_at_ms=%llu fw_reasserts=%u max_ms=%llu max_top_ms=%llu max_limited_ms=%llu max_light_ms=%llu",
              __atomic_load_n(&pd.requestedKhz, __ATOMIC_RELAXED) / 1000, __atomic_load_n(&pd.fwAtMs, __ATOMIC_RELAXED),
              __atomic_load_n(&pd.reasserts, __ATOMIC_RELAXED), __atomic_load_n(&pd.maxMs, __ATOMIC_RELAXED),
              __atomic_load_n(&pd.maxTopMs, __ATOMIC_RELAXED), __atomic_load_n(&pd.maxLimitedMs, __ATOMIC_RELAXED),
              __atomic_load_n(&pd.maxLightMs, __ATOMIC_RELAXED));
    at = catf(buf, size, at, " fw_post_checks=%u fw_post_matches=%u",
              __atomic_load_n(&pd.fw.postChecks, __ATOMIC_RELAXED), __atomic_load_n(&pd.fw.postMatches, __ATOMIC_RELAXED));
    // The firmware's words as they stand now, read here and not by the thermal thread; nothing in the driver decides by fw_limit.
    if (gMboxRx.va)
      at = catf(buf, size, at, " fc_level=%#llx fw_limit=%#llx", rd64(gMboxRx.va + scmi::rxSlot(scmi::kRxLevel + d)),
                rd64(gMboxRx.va + scmi::rxSlot(scmi::kRxLimit + d)));
    at = catf(buf, size, at, " fc_checks=%u fc_same=%u fc_differs=%u", __atomic_load_n(&pd.fcChecks, __ATOMIC_RELAXED),
              __atomic_load_n(&pd.fcSame, __ATOMIC_RELAXED), __atomic_load_n(&pd.fcDiffers, __ATOMIC_RELAXED));
    if (gThermalLogLock) IOLockLock(gThermalLogLock);
    at = catf(buf, size, at, "%s", gLimitLine[d]);
    if (gThermalLogLock) IOLockUnlock(gThermalLogLock);
  }
  if (ready) {
    if (gThermalLogLock) IOLockLock(gThermalLogLock);
    at = catf(buf, size, at, " | fo fullopp=%u walt=%u soc=%d soc_level=%u measures=%u clk_ms=%llu clk=",
              __atomic_load_n(&gFullopp, __ATOMIC_ACQUIRE), __atomic_load_n(&gWalt, __ATOMIC_ACQUIRE), gSoc, gSocLevel,
              __atomic_load_n(&gMeasures, __ATOMIC_ACQUIRE), (unsigned long long)gClkAtMs);
    for (unsigned i = 0; i < gCpuCount; ++i) at = catf(buf, size, at, "%s%u:%u", i ? "," : "", gCpus[i].id, gClkOn[i] ? gClkMhz[i] : 0u);
    if (gThermalLogLock) IOLockUnlock(gThermalLogLock);
    // appended after the clock list (its parsers keep working): the launch clamp (Perf.h, 2026-11-29)
    at = catf(buf, size, at, " launch_clamp=%u boost_latch=%u", __atomic_load_n(&gLaunchClamp, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gBoostLatch, __ATOMIC_ACQUIRE));
  }
  if (__atomic_load_n(&gPerfReady, __ATOMIC_ACQUIRE)) {   // the power states (Perf.h PowerState), last
    const uint32_t ac = __atomic_load_n(&gAcFloorMhz, __ATOMIC_ACQUIRE), lpm = __atomic_load_n(&gLpmCapMhz, __ATOMIC_ACQUIRE);
    at = catf(buf, size, at, " | power_state=%s charger_mw=%u ac_released=%u ac_floor=%u ac_floor0=%u ac_floor_on=%u lpm_cap=%u "
              "lpm_cap0=%u lpm_cap_on=%u soc_pct=%d battery_strict_pct=%u battery_strict=%u",
              perf::powerStateName(perf::PowerState(__atomic_load_n(&gPowerState, __ATOMIC_ACQUIRE))),
              __atomic_load_n(&gInputMw, __ATOMIC_ACQUIRE), __atomic_load_n(&gInputStrong, __ATOMIC_ACQUIRE), ac, ac ? gArgs.acFloor0 : 0u,
              __atomic_load_n(&gAcFloorOn, __ATOMIC_ACQUIRE), lpm, lpm ? gArgs.lpmCap0 : 0u, __atomic_load_n(&gLpmCapOn, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gSocPct, __ATOMIC_ACQUIRE), __atomic_load_n(&gBatteryStrictPct, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gBatteryStrict, __ATOMIC_ACQUIRE));
    at = catf(buf, size, at, " battery_ma=%d battery_mean_ma=%d battery_mean_valid=%u ac_return_ms=%u ac_hold_pct=%u ac_drop_pct=%u",
              __atomic_load_n(&gBatteryMa, __ATOMIC_ACQUIRE), __atomic_load_n(&gBatteryMeanMa, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gBatteryMeanValid, __ATOMIC_ACQUIRE), __atomic_load_n(&gAcReturnMs, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gAcHoldPct, __ATOMIC_ACQUIRE), __atomic_load_n(&gAcDropPct, __ATOMIC_ACQUIRE));
    // the hardware safety envelope (Envelope.h), last
    at = catf(buf, size, at, " | env skin_policy=%u battery_guard=%u env_step0=%d env_cap0=%u env_step1=%d env_cap1=%u batt_mC=%d "
              "batt_valid=%u batt_src=%u batt_heat=%s env_skin_mC=%d env_skin_valid=%u", __atomic_load_n(&gSkinPolicy, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gBatteryGuardOn, __ATOMIC_ACQUIRE), __atomic_load_n(&gEnvStep[0], __ATOMIC_ACQUIRE),
              __atomic_load_n(&gEnvKhz[0], __ATOMIC_ACQUIRE) / 1000, __atomic_load_n(&gEnvStep[1], __ATOMIC_ACQUIRE),
              __atomic_load_n(&gEnvKhz[1], __ATOMIC_ACQUIRE) / 1000, __atomic_load_n(&gBattMilli, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gBattValid, __ATOMIC_ACQUIRE), __atomic_load_n(&gBattSrc, __ATOMIC_ACQUIRE),
              perf::batteryHeatName(perf::BatteryHeat(__atomic_load_n(&gBattHeat, __ATOMIC_ACQUIRE))),
              __atomic_load_n(&gEnvSkinMilli, __ATOMIC_RELAXED), __atomic_load_n(&gEnvSkinValid, __ATOMIC_RELAXED));
  }
  at = catf(buf, size, at, " | adaptive=%u load_period_ms=%u load_samples=%u activity_kicks=%u",
            unsigned(adaptiveGovernor()), __atomic_load_n(&gLoadPeriodMs, __ATOMIC_RELAXED),
            __atomic_load_n(&gLoadSamples, __ATOMIC_RELAXED), __atomic_load_n(&gActivityKicks, __ATOMIC_RELAXED));
  at = catf(buf, size, at, " | irq_trusted=%u sensor_period_ms=%u sensor_polls=%u", __atomic_load_n(&gIrqTrusted, __ATOMIC_RELAXED),
            __atomic_load_n(&gSensorPeriodMs, __ATOMIC_RELAXED), __atomic_load_n(&gSensorPolls, __ATOMIC_RELAXED));
  for (unsigned i = 1; i < kSweeps; ++i)
    at = catf(buf, size, at, " sweep_%s=%u", sweepName(Sweep(i)), __atomic_load_n(&gSweeps[i], __ATOMIC_RELAXED));
  at = catf(buf, size, at, " load_kicks=%u", __atomic_load_n(&gLoadKicks, __ATOMIC_RELAXED));
  at = catf(buf, size, at, " | scmi_sleep=%u scmi_set_spin_us=%llu scmi_set_sleeps=%llu",
            unsigned(gArgs.scmiSleep), (unsigned long long)__atomic_load_n(&gScmiSetSpinUs, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&gScmiSetSleeps, __ATOMIC_RELAXED));
  at = catf(buf, size, at, " scmi_msgs=%u scmi_failed=%u scmi_unanswered=%u scmi_last_failed=%#x:%d fc_lowered=%u",
            __atomic_load_n(&gScmiMessages, __ATOMIC_RELAXED), __atomic_load_n(&gScmiFailed, __ATOMIC_RELAXED),
            __atomic_load_n(&gScmiUnanswered, __ATOMIC_RELAXED), __atomic_load_n(&gScmiLastFailed, __ATOMIC_RELAXED),
            __atomic_load_n(&gScmiLastStatus, __ATOMIC_RELAXED), __atomic_load_n(&gFcLowered, __ATOMIC_RELAXED));
  at = perfStateCpuBus(buf, size, at);
  at = perfStateCpuHold(buf, size, at);
  at = catf(buf, size, at, " | cool_recovery=%u junction_trip_dC=%d", __atomic_load_n(&gCoolRecovery, __ATOMIC_RELAXED),
            __atomic_load_n(&gJunctionTripDeci, __ATOMIC_RELAXED));
  // appended after the junction trip (its parsers keep working): the controller and, per cluster, the loop's state
  at = catf(buf, size, at, " prop_junction=%u", __atomic_load_n(&gPropJunction, __ATOMIC_ACQUIRE));
  for (unsigned d = 0; d < kDomains && d < domains && ready; ++d)
    at = catf(buf, size, at, " c%u_jn_prop=%u c%u_jn_stage=%s c%u_jn_permille=%u c%u_jn_clamp=%u c%u_jn_ctl_dC=%d", d,
              __atomic_load_n(&gPd[d].jnProp, __ATOMIC_RELAXED), d,
              junction::stageName(junction::Stage(__atomic_load_n(&gPd[d].jnStage, __ATOMIC_RELAXED) & 3u)), d,
              __atomic_load_n(&gPd[d].jnPermille, __ATOMIC_RELAXED), d, __atomic_load_n(&gPd[d].jnClamp, __ATOMIC_RELAXED), d,
              __atomic_load_n(&gPd[d].jnControlDeci, __ATOMIC_RELAXED));
  if (gThermalLogLock) {
    IOLockLock(gThermalLogLock);
    if (gBoardLine[0]) at = catf(buf, size, at, " | %s", gBoardLine);
    if (gTransitionLine[0]) at = catf(buf, size, at, " | %s", gTransitionLine);
    IOLockUnlock(gThermalLogLock);
  }
  if (domains > kDomains) at = catf(buf, size, at, "%s", gOtherDomains);
  at = catf(buf, size, at, " | perf_max_options=%u", __atomic_load_n(&gPerfMaxOptions, __ATOMIC_ACQUIRE));
  at = catf(buf, size, at, " | perf_max=%u", unsigned(gPerfMax.active(now / 1000000ull)));
  if (gCpuKnobLock) {
    pianoknobctl::Lock lock(gCpuKnobLock);
    at = catf(buf, size, at, " | knob_state=%s", perf::powerStateName(gCpuKnobs.state()));
    for (unsigned i = 0; i < knobs::cpuKnobCount; ++i)
      at = catf(buf, size, at, " %s=%u(%c)", knobs::kCpuKnobs[i].name, gCpuKnobs.effective(i),
                gCpuKnobs.overridden(i) ? 'o' : 't');
  }
  const int status = SYSCTL_OUT(req, buf, strlen(buf) + 1);
  IOFreeData(buf, room);
  return status;
}

void fill(struct sysctl_oid &oid, const char *name, unsigned kind, int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                 int arg2, const char *fmt, const char *descr)
{
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(kind);
  oid.oid_name = name;
  oid.oid_handler = handler;
  oid.oid_arg2 = arg2;
  oid.oid_fmt = fmt;
  oid.oid_descr = descr;
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

void registerPerf()
{
  constexpr unsigned rw = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
  fill(gSchedutilOid, "piano_cpufreq_schedutil", rw, sysctlCpuKnob, knobs::schedutil, "I",
       "Scheduler FastChannel control (1) or polled governor (0)");
  fill(gSchedOid, "piano_cpufreq_sched", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2,
       sysctlSched, 0, "A", "FastChannel availability and scheduler callback counters");
  fill(gPerfMaxOptionsOid, "piano_cpufreq_perf_max_options", rw, sysctlPerfInt, 13, "I",
       "PerfMax: bit 0 adaptive base, bit 1 check at 250 ms, bit 2 confirm Prime at 125 ms, bit 3 retry top with backoff. Default 0");
  fill(gPerfMaxOid, "piano_cpufreq_perf_max", rw, sysctlPerfMax, 0, "I",
       "Guarded CPU ceiling requests: 0 adaptive; 1 active for 1800 s; 2+ lease seconds, capped at 1800; reads active 0/1; root writes");
  if (!gDramHoldCall)
    gDramHoldCall = thread_call_allocate_with_options(dramHoldExpireCall, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  fill(gDramHoldOid, "piano_dram_hold_ms", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2,
       sysctlDramHoldMs, 0, "I",
       "Unprivileged DRAM and LLCC peak hold lease in ms (0 releases, 1..10000 holds, reads remaining ms)");
  if (gCpuHoldLock) {
    if (!gCpuHoldCall)
      gCpuHoldCall = thread_call_allocate_with_options(cpuHoldCall, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
    fill(gCpuHoldOid, "piano_cpufreq_hold_ms", rw | CTLFLAG_ANYBODY, sysctlCpuHoldMs, 0, "I",
         "Unprivileged lease in ms: neither cluster below piano_cpufreq_hold_mhz, idle or not, every ceiling above it (0 releases, "
         "1..10000 holds, reads remaining ms)");
    fill(gCpuHoldMhzOid, "piano_cpufreq_hold_mhz", rw, sysctlCpuHoldMhz, 0, "I",
         "The floor of piano_cpufreq_hold_ms in MHz, both clusters: the fastest level <= it; root writes 0..5000, default 3072");
  }
  for (unsigned d = 0; d < kDomains; ++d)
    fill(gHispeedOid[d], d ? "piano_cpufreq_hispeed1" : "piano_cpufreq_hispeed0", rw, sysctlHispeed, int(d), "I",
         "CPU hispeed threshold in MHz; 0 restores boot/profile default; reads effective MHz; root writes");
  fill(gPerfOid, "piano_cpufreq_perf", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 0, "I",
       "CPU policy: 0 before 2026-11-22 (v13.1x caps), 1 stock-level (profile caps, skin steps, burst, fast tick), 2 beyond stock "
       "(no skin table, burst to 4320); root writes");
  fill(gPerfTickOid, "piano_cpufreq_perf_tick_ms", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlCpuKnob, knobs::perfTickMs, "I",
       "load decision period of piano_cpufreq_perf=1 (4..1000 ms); root writes");
  fill(gFulloppOid, "piano_cpufreq_fullopp", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlCpuKnob, knobs::fullopp, "I",
       "CPU full table (Android's 16 + 16 levels, its scenes by Energy Mode, battery limit, 95/87 C rule) under perf policy >= 1; "
       "root writes 0/1");
  fill(gWaltOid, "piano_cpufreq_walt", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 3, "I",
       "CPU WALT-like demand (max of the latest window and the mean of 5, frequency-invariant) under perf policy >= 1; root writes 0/1");
  fill(gLaunchClampOid, "piano_cpufreq_launch_clamp", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlCpuKnob, knobs::launchClamp, "I",
       "CPU full table: 1 the launch pin held under the thermal limit and the boost_limit latch (48/45 C, 51/49 C), 0 the pin "
       "cancelled at the limit's first step (before 2026-11-29); root writes 0/1");
  fill(gAcFloorOid, "piano_cpufreq_ac_floor", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 8, "I",
       "CPU performance floor on a >= 10 W charger (and with High Power on battery): 0 off, else cpu6-7's floor in MHz (cpu0-5: "
       "piano-cpufreq-ac-floor0); the thermal limit, skin steps and caps on top; root writes 0..3072");
  fill(gLpmCapOid, "piano_cpufreq_lpm_cap", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 9, "I",
       "CPU cap in Low Power: 0 = the Power Saver caps alone, else cpu6-7's cap in MHz (cpu0-5: piano-cpufreq-lpm-cap0); root "
       "writes 0 or 1017..4320");
  fill(gBatteryStrictOid, "piano_cpufreq_battery_strict_pct", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 10,
       "I", "CPU on battery under this state of charge (left at +3 %): the Low Power cap whatever the Energy Mode, no floor; 0 off; "
       "root writes 0..100");
  fill(gAcHoldOid, "piano_cpufreq_ac_hold_pct", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 11, "I",
       "CPU/GPU on external power: performance always released at or above this state of charge (a draining battery tops back "
       "up); root writes 0..101 (101 never)");
  fill(gAcDropOid, "piano_cpufreq_ac_drop_pct", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 12, "I",
       "CPU/GPU on external power: under this state of charge a 60 s drain past the small deadband drops the release (from here "
       "to ac_hold_pct the wider grace band); root writes 0..101");
  fill(gSkinPolicyOid, "piano_cpufreq_skin_policy", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlEnvelopeInt, 0,
       "I", "CPU skin policy: 1 the hardware safety envelope (no skin cap under 42 C, the approach to the 45 C ceiling, 47 C "
       "emergency; boosts end at 45 C), 0 the stock comfort scenes (normal / nolimits); root writes 0/1");
  fill(gGpuBatteryStateOid, "piano_gpu_battery_state", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2,
       sysctlGpuBatteryState, 0, "A", "Pack temperature and warmest source, GPU battery guard enable, active rung and level");
  fill(gGpuFloorMhzOid, "piano_cpufreq_gpu_floor_mhz", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlGpuFloorMhz,
       0, "I", "GPU-active CPU floor target: 0 off, demand only (default), -1 the levels of 2026-12-16 (3532 / 3513 MHz), N MHz "
       "on both clusters (at most those levels); root writes");
  fill(gGpuFloorOid, "piano_cpufreq_gpu_floor", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlGpuFloorState, 0,
       "A", "GPU-active CPU floor: state on/off, reason (idle, gpu - no AC hold), 100 ms load mean (busy x GPU clock / top clock), "
       "engage and release counters, 100 ms busy mean");
  fill(gBatteryGuardOid, "piano_cpufreq_battery_guard", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlEnvelopeInt, 1,
       "I", "CPU battery guard: battery 45 C no performance release (under 43), 48 C the Low Power cap (under 45), 55 C the "
       "slowest levels (under 50); root writes 0/1");
  if (gArgs.sweep) {   // test only
    fill(gSweepOid[0], "piano_cpufreq_sweep0", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 4, "I",
         "TEST: cluster 0 pinned at the fastest level <= MHz (0 off), the thermal limit on top; root writes");
    fill(gSweepOid[1], "piano_cpufreq_sweep1", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfInt, 5, "I",
         "TEST: cluster 1 pinned at the fastest level <= MHz (0 off), the thermal limit on top; root writes");
  }
  if (gThermalLogLock)
    fill(gMeasureOid, "piano_cpufreq_measure", rw, sysctlPerfInt, 6, "I",
         "Root writes 1 for bound add chains at the next poll (piano_cpufreq_state clk=); reads completed count");
}

bool keepFastCpuLoad(uint64_t now)
{
  return responsiveCpuLoad(Profile(__atomic_load_n(&gProfileNow, __ATOMIC_ACQUIRE)), gPerfMax.active(now / 1000000ull));
}

uint32_t configuredTickMs()
{
  return __atomic_load_n(&gPerf, __ATOMIC_ACQUIRE) ? __atomic_load_n(&gPerfTickMs, __ATOMIC_ACQUIRE) : gArgs.tickMs;
}

uint32_t curTickMs(bool responsive) { return pianodark::cpuTickMs(configuredTickMs(), cpuDark(), !responsive); }
uint32_t curTickMs() { return curTickMs(keepFastCpuLoad(nowNs())); }

// ------------------------------------------------------------------------------------------------------------- boosts (Perf.h)
// The launch boost's event: an exec of an app bundle's executable (a KAUTH_SCOPE_FILEOP listener); the input boost's: a HID report
// of PianoTouch, PianoKeyboard, PianoDwc3 or PianoInput (PianoPerfInput.h: callPlatformFunction("piano-perf-input", source) on this
// service). Both only stamp a time and wake the thread when no boost of that kind holds; the thread applies them.
// machdep.piano_cpufreq_boost (root, 0/1; boot default piano-cpufreq-boosts) switches them for a same-boot A/B.
kauth_listener_t gLaunchListener;
struct sysctl_oid gBoostOid;

int sysctlBoost(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value = int(__atomic_load_n(&gBoost, __ATOMIC_ACQUIRE));
  const int status = sysctl_handle_int(oid, &value, 0, req);
  if (status || !req->newptr) return status;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(&gBoost, uint32_t(value), __ATOMIC_RELEASE);
  if (value == 0) clearInputBoost();
  return 0;
}

uint64_t stampBoostEvent(uint64_t &event, uint64_t now)
{
  uint64_t previous = __atomic_load_n(&event, __ATOMIC_RELAXED);
  while (now > previous && !__atomic_compare_exchange_n(&event, &previous, now, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
  }
  return previous;
}

void perfInputEvent(uint32_t source)
{
  const uint64_t now = nowNs();
  const uint64_t before = stampBoostEvent(gInputNs, now);
  __atomic_fetch_add(&gInputs, 1u, __ATOMIC_RELAXED);
  __atomic_fetch_add(&gInputBy[source < 5 ? source : 0], 1u, __ATOMIC_RELAXED);
  if (__atomic_load_n(&gBoost, __ATOMIC_ACQUIRE) && __atomic_load_n(&gInputFastAllowed, __ATOMIC_ACQUIRE)) boostInputNow();
  if ((!before || (now > before && now - before > uint64_t(gArgs.inputMs) * 1000000ull)) && gKick) gKick();
}

int launchListener(kauth_cred_t, void *, kauth_action_t action, uintptr_t, uintptr_t arg1, uintptr_t, uintptr_t)
{
  if (action != KAUTH_FILEOP_EXEC || !arg1) return KAUTH_RESULT_DEFER;
  const char *path = reinterpret_cast<const char *>(arg1);
  if (!perf::isAppLaunchPath(path, gArgs.launchAppex != 0)) return KAUTH_RESULT_DEFER;
  char name[sizeof gLastApp] = {};
  perf::appName(path, name, sizeof name);
  for (unsigned i = 0; i < sizeof gLastApp; ++i) __atomic_store_n(&gLastApp[i], name[i], __ATOMIC_RELAXED);
  stampBoostEvent(gLaunchNs, nowNs());
  __atomic_fetch_add(&gLaunches, 1u, __ATOMIC_RELAXED);
  if (gKick) gKick();
  return KAUTH_RESULT_DEFER;
}

// PianoA830's boost hook (gpu/boost342 PianoGpuBoost.h; CPU-PERF.md section 7): callPlatformFunction("piano-gpu-boost", param1 =
// a floor in MHz (> 16; 0 = PianoA830's own input boost, 1..16 a GMU level), param2 = the hold in ms, param3 = our reason (ignored
// there), param4 = a cap in MHz for the hold (gpu/fullopp1: Android's launch cap; 0 none)) on its service; requests combine (the highest floor until the latest end), every ceiling wins; kIOReturnUnsupported
// (PianoA830 without piano-gpu-boost=1, or a PianoA830 before boost342) ends the calls for this boot.
const OSSymbol *gGpuBoostSym;
void gpuBoost(uint32_t mhz, uint64_t eventNs, uint32_t windowMs, uint32_t reason, uint32_t capMhz = 0)
{
  if (gGpuState == 2) return;
  const Step at(stall::Stage::gpu);
  if (!gGpuBoostSym) gGpuBoostSym = OSSymbol::withCStringNoCopy("piano-gpu-boost");
  OSDictionary *match = IOService::serviceMatching("PianoA830");
  IOService *gpu = match ? IOService::copyMatchingService(match) : nullptr;
  OSSafeReleaseNULL(match);
  const uint32_t ms = perf::gpuBoostHoldMs(nowNs(), eventNs, windowMs);
  if (!ms) {
    OSSafeReleaseNULL(gpu);
    return;
  }
  ++gGpuCalls;
  if (!gpu || !gGpuBoostSym) {
    if (gGpuState != 3) note("boost: piano-gpu-boost %u MHz %u ms: no PianoA830 service (the GPU is not boosted)", mhz, ms);
    gGpuState = 3;
    OSSafeReleaseNULL(gpu);
    return;
  }
  const IOReturn r = gpu->callPlatformFunction(gGpuBoostSym, false, reinterpret_cast<void *>(uintptr_t(mhz)),
                                               reinterpret_cast<void *>(uintptr_t(ms)), reinterpret_cast<void *>(uintptr_t(reason)),
                                               reinterpret_cast<void *>(uintptr_t(capMhz)));
  gpu->release();
  if (r == kIOReturnSuccess) {
    if (gGpuState != 1 || gGpuTaken < 3) note("boost: piano-gpu-boost %u MHz for %u ms (reason %u): taken by PianoA830", mhz, ms, reason);
    gGpuState = 1;
    ++gGpuTaken;
  } else {
    note("boost: piano-gpu-boost %u MHz for %u ms (reason %u): PianoA830 answered %#x: %s", mhz, ms, reason, r,
         r == kIOReturnUnsupported ? "not implemented, no more GPU boost calls this boot" : "refused");
    if (r == kIOReturnUnsupported) gGpuState = 2;
  }
}

void registerBoost()
{
  gBoostOid.oid_parent = &sysctl__machdep_children;
  gBoostOid.oid_number = OID_AUTO;
  gBoostOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gBoostOid.oid_name = "piano_cpufreq_boost";
  gBoostOid.oid_handler = sysctlBoost;
  gBoostOid.oid_fmt = "I";
  gBoostOid.oid_descr = "the launch and input boosts of piano_cpufreq_perf >= 1: 0 off, 1 on; root writes";
  gBoostOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gBoostOid);
}

// Probe an absent publisher at most once per second and drop a detached service.
void refreshService(IOService *&service, const char *name, uint64_t now, uint64_t &next)
{
  if (service && service->isInactive()) OSSafeReleaseNULL(service);
  if (!service && now >= next) {
    service = copyService(name);
    next = now + 1000000000ull;
  }
}

// PianoA830's reversible GPU ceiling (kHz, 0 clears). A missing service may still publish later.
IOReturn gpuCeiling(uint32_t khz)
{
  const Step at(stall::Stage::gpu);
  OSDictionary *match = IOService::serviceMatching("PianoA830");
  if (!match) return kIOReturnNoMemory;
  IOService *gpu = IOService::copyMatchingService(match);
  match->release();
  if (!gpu) return kIOReturnNotReady;
  const IOReturn r = gpu->callPlatformFunction("piano-gpu-ceiling", false, reinterpret_cast<void *>(uintptr_t(khz)), nullptr, nullptr,
                                               nullptr);
  gpu->release();
  return r;
}

// PianoA830's power policy state (Perf.h gpuPowerState of the power state the CPU computes in cpuTick: one computation, one
// PianoPower read, one battery-balance latch (Perf.h BalanceGate, acReleased) for both), on a change and every 10 s (PianoA830 may start later, or restart its governor), with
// the state of charge (gSocPct, the CPU's own reading; -1 none) and whether the measured source is the battery, for PianoA830's
// battery-strict rule (machdep.piano_gpu_battery_strict_pct). The levels and their switches are PianoA830's (machdep.piano_gpu_ac_floor,
// machdep.piano_gpu_lpm_cap). The battery guard (Envelope.h, machdep.piano_cpufreq_battery_guard; heat is normal with it off) goes on top
// (Envelope.h gpuPowerStateGuarded): warm and up no floor. Param4 also carries the independent pack GPU rung.
[[clang::noinline]] void gpuPowerStateReport(perf::PowerState modeState, perf::PowerState knobState, perf::BatteryHeat heat,
                                            unsigned packRung, PowerSource measured, Profile profile, uint32_t inputMw,
                                            bool released, uint64_t now)
{
  static int sentKey = -1;
  static uint64_t next;
  const int soc = __atomic_load_n(&gSocPct, __ATOMIC_ACQUIRE);
  const auto guarded = perf::gpuPowerStateGuarded(modeState, heat, profile == Profile::performance);
  const int state = int(perf::darkGpuPowerState(guarded, cpuDark()));   // piano-dark-idle bit 2
  const int battery = measured == PowerSource::battery;
  const int socCode = soc >= 0 && soc <= 100 ? soc + 1 : 0;
  const unsigned pack = pianogpu::packReport(unsigned(heat), packRung);
  const unsigned report = pianogpu::powerReport(pack, unsigned(knobState));
  const int key = state | battery << 4 | int(report) << 5 | socCode << 16;
  if (key == sentKey && now < next) return;
  next = now + 10000000000ull;
  const Step at(stall::Stage::gpu);
  OSDictionary *match = IOService::serviceMatching("PianoA830");
  IOService *gpu = match ? IOService::copyMatchingService(match) : nullptr;
  OSSafeReleaseNULL(match);
  if (!gpu) return;
  const auto send = [&](unsigned payload) {
    return gpu->callPlatformFunction("piano-gpu-power-state", false, reinterpret_cast<void *>(uintptr_t(state)),
                                     reinterpret_cast<void *>(uintptr_t(socCode)), reinterpret_cast<void *>(uintptr_t(battery)),
                                     reinterpret_cast<void *>(uintptr_t(payload)));
  };
  IOReturn r = send(report);
  if (r == kIOReturnBadArgument) r = send(pack);   // old GPU kexts accept the original payload
  gpu->release();
  if (r != kIOReturnSuccess) return;   // asked again in 10 s
  if ((key & 0x6f) != (sentKey & 0x6f))   // the state or the battery guard's level changed (sentKey -1: the first report)
    note("gpu power state %d told to PianoA830 (0 governor, 1 floor, 2 Low Power ceiling): power state %s, source %s, profile %s, "
         "charger capability %u mW, battery balance released %u, battery guard %s", state, perf::powerStateName(modeState),
         powerName(measured), profileName(profile), inputMw, unsigned(released), perf::batteryHeatName(heat));
  sentKey = key;
}

}  // namespace

void pianothermal::thermalNoteV(const char *fmt, va_list ap, size_t limit)
{
  const Step at(stall::Stage::console);
  char local[224];
  va_list copy;
  va_copy(copy, ap);
  const int length = vsnprintf(local, sizeof local, fmt, copy);
  va_end(copy);
  if (length >= int(sizeof local)) {
    const size_t size = limit;
    if (auto *line = static_cast<char *>(IOMallocData(size))) {
      vsnprintf(line, size, fmt, ap);
      IOLog("PianoThermal: %s\n", line);
      IOFreeData(line, size);
      return;
    }
  }
  IOLog("PianoThermal: %s\n", local);
}

void pianothermal::thermalStatus(bool board, const char *line, bool show)
{
  const Step at(stall::Stage::status);
  if (gThermalLogLock) {
    IOLockLock(gThermalLogLock);
    if (board) strlcpy(gBoardLine, line, sizeof gBoardLine);
    else strlcpy(gTransitionLine, line, sizeof gTransitionLine);
    IOLockUnlock(gThermalLogLock);
  }
  const Step out(stall::Stage::console);
  if (show || !gThermalLogLock) IOLog("PianoThermal: %s\n", line);
}

// ------------------------------------------------------------------------------------------------------------- suspend hooks
// For the system-suspend driver (docs/power.md's contract when it lands; until then these two C functions, or
// callPlatformFunction("piano-thermal-suspend-prepare" / "-finish") on the registered PianoThermal service):
//   prepare  masks every sensor's lower-threshold interrupt on the four controllers and pulses their clears (Linux 08e750858038 on
//            piano: a lower threshold crossed while the device cools in suspend refires, wake-armed, and aborts or ends every
//            sleep); the upper ones too while PianoThermal does not service the uplow interrupt itself (today: nothing would clear
//            it); the critical interrupts stay as they are. The masks found are kept.
//   finish   puts the masks found back.
// They work whatever piano-thermal says (the controllers are mapped by the hooks themselves), and are the only TSENS writes of
// this kext. prepare returns the number of controllers masked (0..4), -1 when already prepared.
namespace {
Window gSuspendTm[kControllers];
uint32_t gSavedUpLowMask[kControllers];
bool gSuspendSaved[kControllers];
uint32_t gSuspendState;            // 0 idle, 1 prepared
constexpr bool kServicesUplow = false;   // this path: the uplow interrupt not serviced (piano-thermal-irq live: irq::hookSuspend*)
}

extern "C" int piano_thermal_suspend_prepare(void)
{
  uint32_t idle = 0;
  if (!__atomic_compare_exchange_n(&gSuspendState, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return -1;
  const int uplow = irq::hookSuspendPrepare();   // piano-thermal-irq live: lower masked, upper kept armed (PianoThermalIrq.cpp)
  if (uplow >= 0) return uplow;
  int done = 0;
  char line[200];
  int at = 0;
  line[0] = 0;
  for (unsigned c = 0; c < kControllers; ++c) {
    gSuspendSaved[c] = false;
    if (!gSuspendTm[c].va && !mapWindow(gSuspendTm[c], kMap[c].tm, kTmBytes)) {
      gSuspendTm[c] = {};
      continue;
    }
    const uintptr_t va = gSuspendTm[c].va;
    const uint32_t found = rd32(va + kTmUpLowIntMask);
    const SuspendMask sm = suspendMask(found, kMap[c].count, !kServicesUplow);
    wr32(va + kTmUpLowIntMask, sm.mask);
    wr32(va + kTmUpLowIntClear, sm.clear);
    wr32(va + kTmUpLowIntClear, 0);
    gSavedUpLowMask[c] = found;
    gSuspendSaved[c] = true;
    ++done;
    at = catf(line, sizeof line, at, " tsens%u %#x->%#x", c, found, sm.mask);
  }
  __builtin_arm_dsb(0xf);
  note("suspend prepare: lower%s threshold interrupts masked on %d controllers:%s", kServicesUplow ? "" : " and upper", done, line);
  return done;
}

extern "C" void piano_thermal_suspend_finish(void)
{
  if (__atomic_load_n(&gSuspendState, __ATOMIC_ACQUIRE) != 1) return;
  if (irq::hookSuspendFinish()) {   // the masks are the uplow path's: nothing of this path's to restore
    __atomic_store_n(&gSuspendState, 0u, __ATOMIC_RELEASE);
    return;
  }
  int done = 0;
  for (unsigned c = 0; c < kControllers; ++c) {
    if (!gSuspendSaved[c] || !gSuspendTm[c].va) continue;
    wr32(gSuspendTm[c].va + kTmUpLowIntMask, gSavedUpLowMask[c]);
    gSuspendSaved[c] = false;
    ++done;
  }
  __builtin_arm_dsb(0xf);
  __atomic_store_n(&gSuspendState, 0u, __ATOMIC_RELEASE);
  note("suspend finish: the threshold interrupt masks found before suspend are back on %d controllers", done);
}

// A line of the thermal thread's that is formatted already.
static void consoleLine(const char *line)
{
  const Step at(stall::Stage::console);
  IOLog("PianoThermal: %s\n", line);
}

// ------------------------------------------------------------------------------------------------------------- the service
class PianoThermal : public IOService {
  OSDeclareDefaultStructors(PianoThermal)

  static void thread(void *self, wait_result_t);
  struct PollLoop {
    uint64_t lastLoad = 0, lastLog = 0, lastCpuLog = 0, lastPass = 0;
    uint32_t passes = 0, sweepsLogged[kSweeps] = {}, kicksLogged = 0;
    uint32_t armed = 0;   // the load level the callbacks were left with
    bool first = true, darkEntered = false, darkLeaving = false;
    uint32_t litTick = 0;
  };
  void preparePolling();
  void pollLoop();
  void passDark();
  bool passRebase(bool woke, uint64_t now);
  void passLoad();
  void passSweep(Sweep why, uint64_t at);
  bool passLoadDue(uint64_t now, bool anew);
  Wake::Nap passSettle(uint64_t now);
  void passDeadlines(Wake &wake, uint64_t now);
  void passReport(uint64_t now);
  uint32_t polledLoadMs(uint64_t now) const;
  bool guardHolds() const;
  bool clusterLimited() const;
  void refreshTrips();
  void reportDark(bool leaving, uint32_t litTick);
  void measureSweep();
  void updatePolicy(uint64_t now);
  void surveyControllers();
  void peekChannel();
  void report(const Monitor &m, bool clock);
  void publish(const Monitor &m, bool message);
  void publishChange(uint64_t now);
  void protect(const PolicyEvent &e);
  pressure::Publisher pressure_;
  void publishPressure();
  void haltIfCritical();
  void cpuStart();
  void cpuDiscoverDomains(CpuMode mode);
  void cpuDescribeDomain(unsigned d, const scmi::Domain &dom);
  void cpuDiscoverLimits(unsigned d, const scmi::Domain &dom);
  void cpuPublishLimits(unsigned d);
  void cpuMapFastChannel(unsigned d);
  int cpuBootLevel(unsigned d, const scmi::Domain &dom);
  void cpuStartScheduler();
  void cpuPauseScheduler(uint64_t now);
  void cpuResumeScheduler(bool unresolved, bool boost);
  struct CpuDomainPolicy {
    uint64_t now, launchNs;
    PowerSource power;
    Profile profile;
    perf::PowerState pstate;
    perf::Scene scene;
    perf::BoostKind bk;
    perf::BatteryHeat battHeat;
    uint32_t hotC, tickMs, acFloorMhz, lpmCapMhz;
    int32_t boostLimitMilli;
    bool perfMode, beyond, fullNow, highNow, envOn, clampNow, latchHolds, perfMax, loadTick, junctionTightened, schedutil;
    int32_t busy[kDomains];
    ThermalInput thermal[kDomains];
    unsigned limitBefore[kDomains];
    BoostStep bootStep[kDomains];
  };
  struct CpuControlInputs {
    uint64_t inputNs, loadWindowNs;
    uint32_t knobRevision;
    bool slow, sensorsDue, critical, walt;
  };
  struct CpuRequest {
    unsigned target = 0, ceiling = 0;
    bool apply = false, bootBoost = false;
  };
  void cpuWiden(unsigned d, const CpuRequest &req, const CpuDomainPolicy &config);
  void cpuThermalLimits(CpuDomainPolicy &config, const CpuControlInputs &inputs);
  CpuRequest cpuPlanDomain(unsigned d, const CpuDomainPolicy &config, const CpuControlInputs &inputs);
  void cpuControl(const Monitor &m, CpuDomainPolicy &config, const AndroidCpuInput &in,
                  const AndroidCpuSelection &selection, const CpuControlInputs &inputs);
  bool cpuSample(const Monitor &m, uint64_t now, bool fullBefore, bool loadTick, bool sensorsDue, int32_t (&busy)[kDomains]);
  void cpuSampleSoc(IOService *source, bool fullOpp);
  void cpuUpdateSocLimit();
  void cpuUpdateBalance(uint64_t now);
  void cpuUpdateBattery(uint64_t now);
  void cpuSampleSkin();
  void cpuUpdateSkin(bool perfMode, bool fullNow, bool envOn, bool clampNow, perf::Scene scene);
  void cpuConfigureDomain(unsigned d, const CpuDomainPolicy &config);
  void cpuJunctionInputs(const Monitor &m, CpuDomainPolicy &config, bool critical);
  void cpuUpdatePerfMax(CpuDomainPolicy &config, uint64_t nowMs, const CpuControlInputs &inputs);
  void cpuPowerReport(const CpuDomainPolicy &config, bool batteryStrict, unsigned packRung);
  void cpuUpdateGpuFloor(uint64_t nowMs, perf::PowerState pstate);
  struct CpuTickBattery {
    bool inputStrong, batteryStrict;
    perf::BatteryHeat battHeat;
    unsigned packRung;
  };
  CpuTickBattery cpuTickBattery(bool perfMode, uint64_t now);
  bool cpuTickAndroidValid(const Monitor &m, bool fullNow, uint32_t hotC, bool critical);
  void cpuTick(const Monitor &m, bool slow, bool loadTick, bool sensorsDue, uint64_t loadWindowNs);
  void cpuApply(unsigned d, unsigned want, uint64_t now, unsigned ceiling, bool reassert = false);
  bool cpuReadback(unsigned d, uint64_t now, PowerSource power, unsigned target);
  void cpuRefreshLimits(uint64_t now);
  void cpuRecordLevel(unsigned d, unsigned level, uint64_t now);
  void cpuAccount(unsigned d, uint64_t now);
  void cpuAdoptLevels(unsigned d);
  void cpuTakeLevels(unsigned d);
  void cpuAdoptHeld(unsigned d);
  bool cpuFastSet(unsigned d, unsigned &want);
  int32_t cpuMailboxSet(unsigned d, unsigned &want, bool allowFast, bool maySleep);
  void cpuLower(unsigned d, unsigned want);
  void passGap(uint64_t end, stall::Pace pace);
  void cpuReport(uint64_t spanNs);
  void cpuReportDomain(unsigned d, uint64_t spanNs, PowerSource power, Profile profile);
  void cpuAndroidInputs(uint64_t now);
  void cpuAndroidReport(const AndroidCpuInput &in, const AndroidCpuSelection &selection, bool slow);
  void cpuAndroidSuspend();

  // Scratch used only by the poll thread, including its startup and reporting calls.
  char logLine_[480], transitionLine_[192];
  uint32_t describeReply_[scmi::kPayloadWords - 1];
  PollLoop poll_;
  // The record of late passes (StallWatch.h): this pass's sensor sweep, and the state at the end of the last pass.
  uint64_t sweepAt_ = 0, passEndOwn_ = 0;
  stall::Pace passPace_ = stall::Pace::none;
  uint8_t passCpu_ = 0;
  SweepClock sweeps_;              // when the sensors are read (Cadence.h)
  AtWork atWork_, gpuAtWork_;   // the busiest core; the GPU's load (busy x clock / top)
  trips::Limits limitsUsed_;         // the limits the windows were built from
  trips::Table trips_;
  trips::State reached_;           // what the readings say
  // The callbacks set both clusters' clocks and report load as an event: no load timer. Else the polled governor.
  bool governing_ = false, loadEvents_ = false;
  uint32_t busiest_ = 0;           // per mille, at the top of the pass
  int32_t loadNow_[kDomains] = {-1, -1};
  // what TemperaturesDeciC says: per controller, when, and the reached sets it goes with
  int32_t shownDeci_[kControllers] = {};
  uint64_t shownNs_ = 0, publishAtNs_ = 0;   // the last publication; when a change that was too young for one goes out (0: none)
  uint32_t shownChanges_ = 0;
  CpuDomainPolicy cpuPolicy_{};
  ZoneReadings zoneReadings_[kDomains] = {};   // each cluster's cpu-* zones of the last sweep (beside cpuPolicy_.thermal[d])
  Monitor monitor_;
  Policy policy_;
  int32_t peakDeci_ = 0;
  unsigned peakC_ = 0, peakS_ = 0;
  bool peakValid_ = false, parked_ = false, gpuCapped_ = false, criticalPendingLogged_ = false;
  uint64_t criticalLogNs_ = 0;
  // cpufreq
  scmi::Channel channel_;
  scmi::Protocol protocol_{};
  scmi::Domain domain_[kDomains], otherDomain_;  // reuse one off-stack scratch table for every non-CPU domain
  scmi::CpuLimits limits_[kDomains];
  scmi::FastChannel fcSet_[kDomains]{}, fcGet_[kDomains]{};
  IOMemoryMap *fcGetMap_[kDomains]{};
  uint64_t fcDbAddr_[kDomains]{};
  Scheduler sched_{};
  bool eventControl_[kDomains]{};  // poll thread only
  bool eventPolicy_[kDomains]{};   // the callbacks set this domain's clock between passes (cpuResumeScheduler)
  IOMemoryMap *fcChanMap_[kDomains]{};
  IOMemoryMap *fcDbMap_[kDomains]{};
  Governor governor_[kDomains];
  bool domainOk_[kDomains] = {};
  int boot_[kDomains] = {-1, -1};
  unsigned set_[kDomains] = {};          // the level last set (or observed), for accounting
  PerfMaxStats maxStats_[kDomains];
  PerfMaxOptions maxOptions_;
  bool baseLight_ = false;
  uint32_t fwCheckMs() const
  {
    return maxOptions_.checkMs(cpuPolicy_.perfMax, pianodark::cpuFwCheckMs(gArgs.fwCheckMs, cpuDark()));
  }
  ScmiReadback readback_[kDomains];      // the accepted request, independent of the sampled clock
  uint64_t residencyNs_[kDomains][scmi::kMaxLevels] = {};
  uint64_t busySum_[kDomains] = {}, busyTicks_[kDomains] = {};
  uint32_t busyMax_[kDomains] = {}, changes_[kDomains] = {}, refusals_[kDomains] = {}, cuts_[kDomains] = {};
  ScmiRetry retry_[kDomains];
  uint64_t limitedPolls_[kDomains] = {};
  uint64_t levelSinceNs_[kDomains] = {};
  PowerSource power_ = PowerSource::unknown;
  uint64_t powerAtNs_ = 0;
  bool cpuOk_ = false;
  IOService *androidPolicy_ = nullptr, *androidPower_ = nullptr;
  uint64_t androidPolicyLookup_ = 0, androidPowerLookup_ = 0, androidInputsAt_ = 0;
  int androidLpm_ = -1;
  bool androidActive_ = false, androidDomains_ = false;
  int androidPhase_ = -1;
  uint32_t androidRequestKey_[kDomains] = {};
  int32_t androidRequestStatus_[kDomains] = {};
  bool androidRequestedLevel_[kDomains] = {};
  // piano-cpufreq-boost: its end (uptime ns, 0 off) and, per domain, whether it has ended / its level was reached (one line each)
  uint64_t boostEndNs_ = 0;
  // The boost's own thermal back-off and its sticky cap level per domain.
  BoostBackoff boostBackoff_{};
  unsigned boostCapLevel_[kDomains] = {};
  bool boostEnded_[kDomains] = {}, boostNoted_[kDomains] = {}, boostRestore_[kDomains] = {};
  bool boostClockReset_ = false;
  // PianoPolicy's profile (any thread writes it; the governor reads it each tick) and what the 30 s report last named
  volatile uint32_t profile_ = 0;
  // the stock-level policy (Perf.h): per cluster the skin step and the burst; the last skin reading; the mode last applied
  perf::SceneCaps skinCaps_[kDomains];
  perf::Burst burst_[kDomains];
  perf::Skin skin_{}, envelopeSkin_{};
  int32_t skinIn_[perf::kSkinInputs] = {};
  uint32_t skinInMask_ = 0, perfSeen_ = 9, perfChanges_ = 0;
  void cpuPerfReport();
  // The full table (Perf.h fullopp): the battery limit, firmware level checks and last reported settings.
  perf::SocLimit socLimit_;
  bool socSampled_ = false;
  int32_t sampledSoc_ = -1;
  uint64_t fwAtNs_[kDomains] = {};
  uint32_t fullSeen_ = 9, waltSeen_ = 9, sweepSeen_[kDomains] = {};
  // boosts: per cluster whether the last decision applied one (the silicon gate's hysteresis), the kind in force, the launch
  // event last considered for the GPU, and the time of the last poll (boosted ms)
  bool boostOn_[kDomains] = {};
  // the launch clamp (Perf.h, 2026-11-29 skin-bands): Android's boost_limit latch, per cluster the pin's telemetry, the switch as
  // last reported (one line per change)
  perf::BoostLatch boostLatch_;
  perf::PinStats pinStats_[kDomains];
  // The GPU-active CPU floor's hysteresis state.
  perf::GpuActiveFloor gpuFloor_;
  perf::GpuFloorHeatGate gpuFloorHeat_[kDomains];
  uint32_t clampSeen_ = 9, acFloorSeen_ = 9, lpmCapSeen_ = 9, powerStateSeen_ = 9;
  // the power states (Perf.h PowerState): PianoPower's service, the charger's capability as last read (mW; fresh) and the gate
  IOService *chargeSvc_ = nullptr;
  uint64_t chargeLookupNs_ = 0, inputAtNs_ = 0;
  uint32_t inputMw_ = 0;
  bool inputFresh_ = false;
  perf::BalanceGate balance_;   // owner 13:1x: released on external power while the battery is not draining
  bool acReleased_ = false, batteryMaValid_ = false;
  int32_t batteryMa_ = 0;
  perf::BatteryStrict batteryStrict_;   // owner 12:4x: battery under machdep.piano_cpufreq_battery_strict_pct
  // the hardware safety envelope (Envelope.h): per cluster the skin curve's rung, the battery guard and PianoPower's battery
  // reading (once a second whatever the source, fresh within 10 s), the policy and guard level last named (one line per change)
  perf::EnvelopeCap envCaps_[kDomains];
  ClusterTrips junctionTrips_;
  perf::BatteryGuard batteryGuard_;
  pianogpu::PackLadder packLadder_;
  uint64_t battAtNs_ = 0;
  int32_t battChargeMilli_ = 0;
  bool battChargeValid_ = false, battSweep_ = false;   // battSweep_: this pass swept (BatteryRead::withSweep)
  Charging charging_;                                   // PianoPower's pack current, once a second
  uint32_t envPolicySeen_ = 9, battHeatSeen_ = 9;
  // the readings of each cluster's cpu zones per report window: how many and how long at or above 90 / 95 / 105 C, the highest, and
  // when the last reading at the gate's opening temperature came (the gate opens only after piano-cpufreq-gate-quiet-ms without one)
  uint32_t hotN_[kDomains][3] = {};
  uint64_t hotNs_[kDomains][3] = {}, hotSeenNs_[kDomains] = {}, hotAccNs_ = 0;
  int32_t hotMax_[kDomains] = {-1000, -1000};
  void hotAccount(uint64_t now);
  ActivityCadence loadCadence_;
  perf::BoostKind boostKind_ = perf::BoostKind::none;
  uint64_t gpuLaunchSeen_ = 0, gpuInputAt_ = 0, boostTickNs_ = 0, boostNs_[3] = {};
 public:
  void kick();
 private:
  // system sleep: the thread parks between kOff and kOn (SleepPlan says what each does)
  IOLock *sleepLock_ = nullptr;
  SleepPlan sleep_;
  bool sleepWanted_ = false, threadParked_ = false, threadRunning_ = false, stopping_ = false;
  bool park(bool &stop);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void free() override;
};

OSDefineMetaClassAndStructors(PianoThermal, IOService)

namespace {
PianoThermal *gSelfThermal;
schedutil::CallbackGate gKickGate;
void kickThermal()
{
  CallbackScope scope(gKickGate);
  if (scope.admitted) gSelfThermal->kick();
}
}

// A policy write or activity event ends the thread's wait: a pass, never a sensor sweep by itself (Cadence.h).
void PianoThermal::kick()
{
  irq::hookKick();
  __atomic_fetch_add(&gActivityKicks, 1u, __ATOMIC_RELAXED);
}

// "piano-thermal-suspend-prepare" (param1: int *, the result, may be null) and "piano-thermal-suspend-finish": the suspend hooks
// above for a caller that does not link against this kext.
IOReturn PianoThermal::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                            void *param3, void *param4)
{
  // PianoPerfInput.h: an input kext's HID report (param1 = the source); lock-free, any thread context but interrupts
  if (functionName && functionName->isEqualTo("piano-perf-input")) {
    perfInputEvent(uint32_t(uintptr_t(param1)));
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-video-boost")) {
    if (gVideoFloor.request(param1 != nullptr) && param1) raiseToBoost(true);
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-storage-boost")) {   // NativeUfs (StorageVote.h): param1 1 / 0; thread context
    storageBoost(param1 != nullptr);
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-thermal-suspend-prepare")) {
    const int r = piano_thermal_suspend_prepare();
    if (param1) *static_cast<int *>(param1) = r;
    return r < 0 ? kIOReturnBusy : kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-thermal-suspend-finish")) {
    piano_thermal_suspend_finish();
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-thermal-board-temps"))   // B6: param1 = struct piano_board_temps *
    return adc::hookBoardTemps(param1) ? kIOReturnSuccess : kIOReturnBadArgument;
  if (functionName && functionName->isEqualTo("piano-thermal-gpu-temps"))
    return adc::hookGpuTemps(param1) ? kIOReturnSuccess : kIOReturnBadArgument;
  // GPU host DDR fallback uses the CPU clock only until the clusters vote for themselves (PianoCpuIcc.cpp).
  if (functionName && functionName->isEqualTo("piano-thermal-cpu-mhz")) {
    gpuWorkNotice(nowNs() / 1000000ull);
    if (!param1) return kIOReturnBadArgument;
    if (param2) *static_cast<bool *>(param2) = cpuBus::status().ready != 0;
    const uint32_t mhz = cpuMhzNow();
    if (!mhz) return kIOReturnNotReady;
    *static_cast<uint32_t *>(param1) = mhz;
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-thermal-skin-temps")) {
    if (!adc::hookSkinTemps(param1, skinPolicyNow())) return kIOReturnBadArgument;
    if (param2) {
      IOService *source = copyService("IOPMPowerSource");
      *static_cast<bool *>(param2) = powerSource(source) == PowerSource::external;
      OSSafeReleaseNULL(source);
    }
    return kIOReturnSuccess;
  }
  // docs/policy.md 5.2: param1 = the mode (0 by the power source, 1 Power Saver, 2 Balanced). Taken by the governor (mode 3) at its
  // next tick and by the fixed level (mode 2, which has no power caps: ignored there); without CPU frequency control unsupported.
  if (functionName && functionName->isEqualTo("piano-thermal-profile")) {
    const uintptr_t mode = uintptr_t(param1);
    if (!profileValid(mode)) return kIOReturnBadArgument;
    if (gArgs.cpufreq < 2) return kIOReturnUnsupported;
    const uint32_t before = __atomic_exchange_n(&profile_, uint32_t(mode), __ATOMIC_ACQ_REL);
    __atomic_store_n(&gProfileNow, uint32_t(mode), __ATOMIC_RELEASE);
    if (before != mode) {
      kick();
      setProperty("piano-thermal-profile", uint64_t(mode), 32);
      setProperty("low-power-mode", Profile(mode) == Profile::saver);
      note("[%us] cpufreq: profile %s (PianoPolicy)%s", upS(), profileName(Profile(mode)),
           gArgs.cpufreq == 2 ? ": the fixed level (piano-cpufreq=2) has no power caps, ignored"
           : Profile(mode) == Profile::performance && !__atomic_load_n(&gPerf, __ATOMIC_ACQUIRE)
               ? ": High Power's top levels need machdep.piano_cpufreq_perf >= 1 (policy 0 keeps the measured source's caps)"
           : Profile(mode) == Profile::performance
               ? ": the top levels as the cap, no skin table, the thermal limit on top" : "");
    }
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// At the top of each poll (no SCMI request or TSENS read in flight): parked here from kOff to kOn. True after a park.
bool PianoThermal::park(bool &stop)
{
  IOLockLock(sleepLock_);
  if (sleepWanted_ && androidActive_) {
    IOLockUnlock(sleepLock_);
    cpuAndroidSuspend();
    IOLockLock(sleepLock_);
  }
  const bool parking = sleepWanted_;
  if (parking) {
    gStall.settle(mach_absolute_time(), stall::Pace::none);   // nothing to watch until the first pass after it
    cpuPauseScheduler(nowNs());
    __atomic_store_n(&gLaunchNs, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gInputNs, 0, __ATOMIC_RELEASE);
    threadParked_ = true;
    IOLockWakeup(sleepLock_, &threadParked_, false);
    while (sleepWanted_ && !stopping_) IOLockSleep(sleepLock_, &sleepWanted_, THREAD_UNINT);
    threadParked_ = false;
  }
  stop = stopping_;
  IOLockUnlock(sleepLock_);
  return parking;
}

// docs/power.md 4: off = the thread parked (no SCMI request: the clusters stay at their level; no TSENS access) and, with
// piano-thermal-sleep-mask=1, the threshold interrupts masked (the suspend hooks; Ubuntu's 08e750858038); on = the masks back, the
// thread on (its first zone update at once). Synchronous: the park waits for the poll in progress (at most a few ms of SCMI).
IOReturn PianoThermal::setPowerState(unsigned long state, IOService *)
{
  if (!sleepLock_) return pianopower::kAckNow;
  if (state == pianopower::kOff) cpuHoldBar(true);
  IOLockLock(sleepLock_);
  if (stopping_) {
    IOLockUnlock(sleepLock_);
    return pianopower::kAckNow;
  }
  const SleepSteps s = state == pianopower::kOff ? sleep_.off() : sleep_.on();
  if (s.park) {
    gPerfMax.permit(PerfMaxLease::awake, false);
    gPerfMax.permit(PerfMaxLease::guarded, false);
  }
  if (s.park && threadRunning_) {
    sleepWanted_ = true;
    irq::hookKick();   // ends the wait between passes
    uint64_t deadline = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &deadline);
    while (!threadParked_ && IOLockSleepDeadline(sleepLock_, &threadParked_, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
    }
  }
  const bool parked = threadParked_;
  IOLockUnlock(sleepLock_);
  if (s.park) {
    clearDramHold();
    cpuBus::park();
    int masked = 0;
    if (s.mask) sleep_.maskResult(masked = piano_thermal_suspend_prepare());
    note("[%us] sleep: %s; %s", upS(), !threadRunning_ ? "no thread to park" : parked ? "the thread is parked (no SCMI, no TSENS)"
                                                                                       : "the thread did not park within 500 ms",
         !s.mask ? "threshold interrupts as they are (piano-thermal-sleep-mask=0)"
                 : masked < 0 ? "threshold interrupts already masked by another caller" : "threshold interrupts masked");
  }
  if (s.finish) piano_thermal_suspend_finish();
  if (s.unpark) {
    cpuBus::resume();
    IOLockLock(sleepLock_);
    gPerfMax.permit(PerfMaxLease::guarded, false);
    gPerfMax.permit(PerfMaxLease::awake, true);
    sleepWanted_ = false;
    IOLockWakeup(sleepLock_, &sleepWanted_, false);
    IOLockUnlock(sleepLock_);
  }
  if (state != pianopower::kOff) cpuHoldBar(false);
  return pianopower::kAckNow;
}

void PianoThermal::systemWillShutdown(IOOptionBits specifier)
{
  if (specifier == kIOMessageSystemWillPowerOff || specifier == kIOMessageSystemWillRestart) {
    gPerfMax.permit(PerfMaxLease::awake, false);
    clearDramHold();
    cpuHoldBar(true);
  }
  IOService::systemWillShutdown(specifier);
}

IOService *PianoThermal::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoThermal::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  gStartNs = nowNs();
  note("start: piano-thermal=%u piano-cpufreq=%u shutdown=%u log every %u s, warm %u C, ladder margin %u C, clock %u, "
       "srot %u, delay %u s",
       gArgs.level, gArgs.cpufreq, gArgs.shutdown, gArgs.logS, gArgs.warmC, gArgs.marginC, gArgs.clock, gArgs.srot,
       gArgs.delay);
  note("level %u: %s%s", gArgs.level,
       gArgs.level >= 2 ? "readout + protection (GPU park at the stock passive trip, halt at the stock critical - margin 0; the CPU "
                           "ladder keeps piano-thermal-margin)"
                        : "readout only: loads, nothing written",
       gArgs.cpufreq ? "; piano-cpufreq: SCMI messages to the CPUCP (shared memory + doorbell)" : "");
  PolicyConfig pc;
  pc.warmDeci = int32_t(gArgs.warmC) * 10;
  pc.criticalMarginDeci = 0;   // the halt is the stock critical (125.0 C); marginC drives only the CPU ladder's cut (gTrips)
  pc.criticalMaxGapMs = gArgs.fastMs > 50 ? 2 * gArgs.fastMs : 100;
  policy_ = Policy(pc);
  gStallPolicy = Policy(pc);   // the watch's own critical hold
  const Deci haltC0(policy_.criticalDeci(0, 0)), haltC1(policy_.criticalDeci(1, 0)), haltGpu(policy_.criticalDeci(2, 0)),
    haltNsp(policy_.criticalDeci(3, 0));
  note("halt thresholds: cpu0 %s C cpu1 %s C gpu %s C nsp %s C (stock critical, margin 0); shutdown=%u", haltC0.s, haltC1.s,
       haltGpu.s, haltNsp.s, gArgs.shutdown);
  setProperty("piano-thermal", gArgs.level, 32);
  setProperty("piano-cpufreq", gArgs.cpufreq, 32);
  if (gArgs.cpufreq >= 2) {
    setProperty("piano-thermal-profile", 0ull, 32);
    setProperty("low-power-mode", false);
    setProperty("piano-thermal-profiles", uint64_t(kProfileMax), 32);   // mode 3 (High Power) is taken
  }
  gThermalLogLock = IOLockAlloc();
  gDramHoldLock = IOLockAlloc();
  gCpuHoldLock = IOLockAlloc();
  sleepLock_ = IOLockAlloc();
  // The poll runs outside this lock. Knob writes release it before kicking
  // the poll or copying sysctl results to userspace.
  gCpuKnobLock = sleepLock_;
  applyCpuKnobs();
  applyPerfMaxDefault();
  if (gCpuKnobLock) {
    constexpr unsigned knobFlags = CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    fill(gKnobTableOid, "piano_knob_table", CTLTYPE_STRING | knobFlags, sysctlKnobTable, 0, "A",
         "CPU knob rows and current power state; root writes space-separated name=values rows");
    fill(gKnobAutoOid, "piano_knob_auto", CTLTYPE_INT | knobFlags, sysctlKnobAuto, 0, "I",
         "CPU knob override count; root writes 1 to clear all");
  }
  fill(gPerfStateOid, "piano_cpufreq_state", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPerfState, 0, "A",
       "CPU policy state: mode, tick, skin, per cluster level/ceiling and residency per level since boot (ms)");
  fill(gStallOid, "piano_thermal_gap", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlStall, 0, "A",
       "Thermal thread: limits, longest time between two passes under load and at rest, passes over the limit, times the watch took "
       "the clock, the last eight late passes");
  // piano-thermal-irq=1 uses the threshold interrupts, so a sleep masks them (the hooks: lower only while it is live, as Linux)
  sleep_ = SleepPlan(gArgs.sleepMask != 0 || irq::hookLevel() != 0);
  pressure_.start();
  registerService();
  gSelfThermal = this;
  gKickGate.open();
  gKick = &kickThermal;
  if (gArgs.cpufreq == 3 && gArgs.launchWatch) {
    gLaunchListener = kauth_listen_scope(KAUTH_SCOPE_FILEOP, launchListener, nullptr);
    note("boost: launch events: %s%s", gLaunchListener ? "a KAUTH_SCOPE_FILEOP listener (exec of an app bundle's executable" : "",
         !gLaunchListener ? "kauth_listen_scope FAILED: no launch boost" : gArgs.launchAppex ? " or an app extension's)" : ", .app only)");
  }
  if (gArgs.androidArmed) registerAndroidCpu();
  else if (gArgs.android)
    note("PianoCpuAndroidV1 refused arm: mode=%u configured_cap_mhz=%u,%u explicit=%u,%u",
         gArgs.cpufreq, gArgs.cap[0], gArgs.cap[1], gArgs.capGiven[0], gArgs.capGiven[1]);
  if (gArgs.cpufreq == 3) gPerfMax.permit(PerfMaxLease::awake, true);
  if (gArgs.clock == 1) {
    gDisplay.start(nullptr, nullptr);   // the clock line waits while the display is off
  }
  // piano-dark-idle bit 2: the slot; its callback ends the poll thread's wait
  gDarkIdle.start(pianodark::kSlotCpu, [](void *) { kickThermal(); }, nullptr);
  adc::hookStart(this, adc::hookLevel(), gArgs.delay);   // B6 (PianoThermalAdc.cpp): nothing without piano-thermal-adc=0
  thread_t t = nullptr;
  if (!sleepLock_) {
    note("FAILED: no thread");
    return true;
  }
  retain();   // The boot-lifetime polling thread owns the service and its mappings.
  if (kernel_thread_start(&PianoThermal::thread, this, &t) != KERN_SUCCESS) {
    release();
    note("FAILED: no thread");
    return true;
  }
  thread_deallocate(t);
  threadRunning_ = true;
  pianothermal::publishThermalHid(this);
  note("system sleep: in the power tree (%#x): the thread parks while suspended%s", pianopower::join(this),
       gArgs.sleepMask ? ", the threshold interrupts masked (piano-thermal-sleep-mask=1)"
       : irq::hookLevel() ? ", the threshold interrupts masked (piano-thermal-irq=1: the lower ones while it is live)" : "");
  return true;
}

void PianoThermal::stop(IOService *provider)
{
  gKickGate.close();
  while (!gKickGate.drained()) IOSleep(1);
  if (sleepLock_) {
    IOLockLock(sleepLock_);
    stopping_ = sleepWanted_ = true;
    IOLockWakeup(sleepLock_, &sleepWanted_, false);
    irq::hookKick();
    // The worker owns registration and all slow SCMI transactions.
    while (threadRunning_) IOLockSleep(sleepLock_, &threadRunning_, THREAD_UNINT);
    IOLockUnlock(sleepLock_);
  }
  clearDramHold();
  if (gDramHoldCall) thread_call_cancel_wait(gDramHoldCall);
  cpuHoldBar(true);
  if (gCpuHoldCall) thread_call_cancel_wait(gCpuHoldCall);
  unregisterPerfcontrol(sched_);
  pressure_.stop(*this);
  IOService::stop(provider);
}

void PianoThermal::free()
{
  for (unsigned d = 0; d < kDomains; ++d) {
    auto *lock = sched_.domains[d].lock.raw;
    if (lock && (!d || lock != sched_.domains[0].lock.raw)) IOSimpleLockFree(lock);
    OSSafeReleaseNULL(fcGetMap_[d]);
    OSSafeReleaseNULL(fcDbMap_[d]);
    OSSafeReleaseNULL(fcChanMap_[d]);
  }
  IOService::free();
}

void PianoThermal::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-thermal");
  auto *service = static_cast<PianoThermal *>(self);
  // Return the startup frame before entering the resident poll loop.
  service->preparePolling();
  service->pollLoop();
  IOLockLock(service->sleepLock_);
  service->threadRunning_ = false;
  IOLockWakeup(service->sleepLock_, &service->threadRunning_, false);
  IOLockUnlock(service->sleepLock_);
  service->release();
}

void PianoThermal::surveyControllers()
{
  for (unsigned c = 0; c < kControllers; ++c) {
    const Controller &k = kMap[c];
    if (!gTm[c].va) {
      note("tsens%u %s @%#llx: NOT MAPPED", c, k.name, (unsigned long long)k.tm);
      continue;
    }
    auto &srot = logLine_;
    strlcpy(srot, "SROT skipped (piano-thermal-srot=0)", sizeof srot);
    if (gSrot[c].va) {
      const uint32_t ver = srotRead(c, kSrotVersion), ctrl = srotRead(c, kSrotCtrl);
      const Version v = decodeVersion(ver);
      const Ctrl k2 = decodeCtrl(ctrl);
      snprintf(srot, sizeof srot, "version %u.%u.%u (%#x), ctrl %#x: %s, %u sensors enabled (DT %u%s), result %s", v.major, v.minor,
               v.step, ver, ctrl, k2.enabled ? "enabled" : "NOT ENABLED", popcount(k2.sensorMask), k.count,
               popcount(k2.sensorMask) == k.count ? ", matches" : ", DIFFERS", k2.temperatureFormat ? "temperature" : "ADC CODES");
    } else if (gArgs.srot) {
      snprintf(srot, sizeof srot, "SROT @%#llx not mapped", (unsigned long long)k.srot);
    }
    int32_t critLo = 0, critHi = 0, upLo = 0, upHi = 0;
    for (unsigned s = 0; s < k.count; ++s) {
      const Thresholds th = decodeThresholds(tsensRead(nullptr, c, kTmUpLowThreshold + 4 * s), tsensRead(nullptr, c, kTmCriticalThreshold + 4 * s));
      if (!s || th.criticalDeci < critLo) critLo = th.criticalDeci;
      if (!s || th.criticalDeci > critHi) critHi = th.criticalDeci;
      if (!s || th.upperDeci < upLo) upLo = th.upperDeci;
      if (!s || th.upperDeci > upHi) upHi = th.upperDeci;
    }
    note("tsens%u %s @%#llx: %s", c, k.name, (unsigned long long)k.tm, srot);
    note("tsens%u %s: TM int-en %#x, up/low status %#x, critical status %#x, trdy %#x; hardware thresholds: critical %s..%s C, upper "
         "%s..%s C over %u sensors",
         c, k.name, tsensRead(nullptr, c, kTmIntEn), tsensRead(nullptr, c, kTmUpLowIntStatus), tsensRead(nullptr, c, kTmCriticalIntStatus),
         tsensRead(nullptr, c, kTmTrdy), Deci(critLo).s, Deci(critHi).s, Deci(upLo).s, Deci(upHi).s, k.count);
  }
}

void PianoThermal::peekChannel()
{
  if (!gShmem.va) {
    note("scmi: tx channel @%#llx not mapped", (unsigned long long)scmi::kShmemTx);
    return;
  }
  const uint32_t st = shmRead(nullptr, scmi::kChanStatus), h = shmRead(nullptr, scmi::kHeader);
  const scmi::Header hd = scmi::decodeHeader(h);
  note("scmi: tx channel @%#llx (read only): status %#x (%s%s), flags %#x, length %u, last header %#x (protocol %#x message %#x token %u)",
       (unsigned long long)scmi::kShmemTx, st, (st & scmi::kStatusFree) ? "free" : "BUSY", (st & scmi::kStatusError) ? ", error" : "",
       shmRead(nullptr, scmi::kChanFlags), shmRead(nullptr, scmi::kLength), h, hd.protocol, hd.message, hd.token);
}

void PianoThermal::report(const Monitor &m, bool clock)
{
  auto &line = logLine_;
  int at = snprintf(line, sizeof line, "[%us]", upS());
  for (unsigned c = 0; c < kControllers && at < int(sizeof line); ++c) {
    int32_t d;
    unsigned s;
    if (m.hottest(c, d, s))
      at = catf(line, sizeof line, at, "%s %s %s C (s%u %s)", c ? "," : "", kMap[c].name, Deci(d).s, s, kMap[c].sensors[s].name);
    else
      at = catf(line, sizeof line, at, "%s %s no reading", c ? "," : "", kMap[c].name);
  }
  if (at < int(sizeof line)) {
    if (peakValid_)
      at = catf(line, sizeof line, at, "; peak %s C (%s s%u)", Deci(peakDeci_).s, kMap[peakC_].name, peakS_);
    at = catf(line, sizeof line, at, "; state %s%s", stateName(policy_.state()), policy_.unknown() ? " UNKNOWN" : "");
  }
  uint32_t flags = 0;
  int32_t gpu = 0;
  {
    const Step step(stall::Stage::gpu);
    gpu = adreno830_thermal_state(&flags);
  }
  if (at < int(sizeof line) && (flags & kA830Valid))
    at = catf(line, sizeof line, at, "; a830 %s C%s%s%s", Deci(gpu).s, (flags & kA830Limiting) ? " limiting" : "",
             (flags & kA830Emergency) ? " EMERGENCY" : "", parked_ ? " parked" : "");
  consoleLine(line);
  note("[%us] reads: %llu polls, %llu loads, %llu without VALID, %llu implausible, %llu stale stand-ins", upS(),
       (unsigned long long)m.polls(), (unsigned long long)m.reads(), (unsigned long long)m.invalidReads(),
       (unsigned long long)m.implausible(), (unsigned long long)m.staleUses());
  // Not while the display is off (2026-11-12): binding a thread onto every running core wakes each idle one for a diagnostic line.
  if (clock && gArgs.clock && (gArgs.clock >= 2 || !gDisplay.dark())) {
    uint32_t mhz[kMaxCpus];
    bool on[kMaxCpus];
    measureClocks(mhz, on);
    at = snprintf(line, sizeof line, "[%us] clock (dependent adds, MHz):", upS());
    for (unsigned i = 0; i < gCpuCount && at < int(sizeof line); ++i) {
      if (on[i]) at = catf(line, sizeof line, at, " cpu%u/%u %u", gCpus[i].id, gCpus[i].domain, mhz[i]);
      else at = catf(line, sizeof line, at, " cpu%u/%u off", gCpus[i].id, gCpus[i].domain);
    }
    consoleLine(line);
  }
}

// The registry's temperatures. message: also tell the interested consumers, as every report does.
[[clang::noinline]] void PianoThermal::publish(const Monitor &m, bool message)
{
  const Step at(stall::Stage::clients);
  OSDictionary *t = OSDictionary::withCapacity(8);
  if (!t) return;
  for (unsigned c = 0; c < kControllers; ++c) {
    int32_t d;
    unsigned s;
    if (!m.hottest(c, d, s)) continue;
    shownDeci_[c] = d;
    if (OSNumber *n = OSNumber::withNumber(uint64_t(int64_t(d)), 32)) {
      t->setObject(kMap[c].name, n);
      n->release();
    }
  }
  setProperty("TemperaturesDeciC", t);
  t->release();
  int16_t all[kControllers][kMaxSensors];
  for (unsigned c = 0; c < kControllers; ++c)
    for (unsigned s = 0; s < kMaxSensors; ++s) all[c][s] = m.usable(c, s) ? int16_t(m.deci(c, s)) : int16_t(-32768);
  if (OSData *data = OSData::withBytes(all, sizeof all)) {
    setProperty("SensorsDeciC", data);   // [controller][sensor] int16, -32768 = no reading
    data->release();
  }
  setProperty("ThermalState", stateName(policy_.state()));
  if (peakValid_) setProperty("PeakDeciC", uint64_t(int64_t(peakDeci_)), 32);
  shownNs_ = nowNs();
  publishAtNs_ = 0;
  shownChanges_ = reached_.changes();
  // the interested consumers (PianoBacklight's HBM guard, PianoPolicy's shared GPU slot): the newest map is in the registry
  if (message) messageClients(kIOMessageServicePropertyChange, const_cast<char *>("TemperaturesDeciC"));
}

// After a sweep, and once more when a change was too young to show (publishAtNs_, a deadline of its own: the next sweep may be 1 s
// away): a reader of the registry sees a trip reached or left within 100 ms, and any controller's hottest reading within 1 C and
// 1 s. The readers that act on a message still get one per state change and per report.
[[clang::noinline]] void PianoThermal::publishChange(uint64_t now)
{
  constexpr uint64_t kTripNs = 100000000ull, kDriftNs = 1000000000ull;
  constexpr int32_t kDriftDeci = 10;
  if (shownNs_ > now) shownNs_ = now;
  uint64_t due = reached_.changes() != shownChanges_ ? shownNs_ + kTripNs : 0;
  for (unsigned c = 0; c < kControllers && !due; ++c) {
    int32_t d;
    unsigned s;
    if (!monitor_.hottest(c, d, s)) continue;
    const int32_t by = d - shownDeci_[c];
    if (by >= kDriftDeci || by <= -kDriftDeci) due = shownNs_ + kDriftNs;
  }
  publishAtNs_ = due > now ? due : 0;
  if (due && due <= now) publish(monitor_, false);
}

void PianoThermal::protect(const PolicyEvent &e)
{
  const Sensor &sn = kMap[e.controller].sensors[e.sensor];
  if (e.unknownAfter != e.unknownBefore) {
    if (e.unknownAfter) note("[%us] NO READING: no TSENS sensor gave a fresh reading for %u s; protection is blind", upS(),
                             policy_.config().unknownMs / 1000);
    else note("[%us] readings are back", upS());
  }
  if (e.before != e.after) {
    static ThermalLog history;
    unsigned suppressed;
    const bool show = history.transition(e, nowNs(), pianolog::piano_log_verbose(), suppressed);
    ThermalLog::format(transitionLine_, e, upS(), suppressed);
    thermalStatus(false, transitionLine_, show);
    const Step at(stall::Stage::clients);
    setProperty("ThermalState", stateName(e.after));   // before the message: its readers look here
    // PianoPolicy's shell (its GPU ceiling shares the slot ours leaves at passive) reads the breadcrumb on this event; the 5 s tick
    // is its fallback.
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("ThermalState"));
  }
  if (gArgs.level < 2) return;
  // The GPU: at passive a reversible ceiling (PianoA830's "piano-gpu-ceiling", once it has one: docs/drivers/thermal.md section
  // 10), else the boot-long park; at critical always the park.
  if (e.gpuLimited() && e.after != State::critical && !parked_ && !gpuCapped_) {
    const IOReturn result = gpuCeiling(gArgs.gpuMhz * 1000u);
    if (result == kIOReturnSuccess) {
      gpuCapped_ = true;
      note("[%us] GPU capped at %u MHz (%s)", upS(), gArgs.gpuMhz, e.incomplete ? "incomplete TSENS poll" : "passive trip");
    } else if (result == kIOReturnUnsupported) {
      parked_ = true;
      const Step at(stall::Stage::gpu);
      adreno830_dcvs_park();
      note("[%us] GPU parked at its lowest level (PianoA830 has no reversible ceiling)", upS());
    }
  }
  if (e.after == State::critical && !parked_) {
    parked_ = true;
    const Step at(stall::Stage::gpu);
    adreno830_dcvs_park();
    note("[%us] CRITICAL: GPU parked at its lowest level for the rest of the boot (adreno830_dcvs_park)", upS());
  }
  if (!e.gpuLimited() && gpuCapped_ && !parked_ && gpuCeiling(0) == kIOReturnSuccess) {
    gpuCapped_ = false;
    note("[%us] GPU ceiling cleared (state %s)", upS(), stateName(e.after));
  }
  if (!e.criticalPending && e.after != State::critical) criticalPendingLogged_ = false;
  const uint64_t now = nowNs();
  if (e.after == State::critical && (e.before != State::critical || now - criticalLogNs_ >= 5000000000ull)) {
    criticalLogNs_ = now;   // at entry, then every 5 s while it lasts
    note("[%us] CRITICAL: %s %s C >= %s C (stock critical %s C)%s; %s", upS(), sn.name, Deci(e.deci).s,
         Deci(policy_.criticalDeci(e.controller, e.sensor)).s, Deci(sn.criticalDeci).s,
         gArgs.cpufreq >= 2 ? "; requesting the slowest CPU levels" : "",
         gArgs.shutdown ? "HALTING the system (piano-thermal-shutdown=1)" : "piano-thermal-shutdown=0: NOT shutting down (log only)");
  } else if (e.criticalPending && !criticalPendingLogged_) {
    criticalPendingLogged_ = true;
    note("[%us] critical threshold met (hottest %s s%u %s C): critical if it holds for %u ms", upS(), kMap[e.controller].name, e.sensor,
         Deci(e.deci).s, policy_.config().criticalHoldMs);
  }
}

void PianoThermal::haltIfCritical()
{
  if (gArgs.level < 2 || policy_.state() != State::critical || !gArgs.shutdown) return;
  haltSystem();
}

// ------------------------------------------------------------------------------------------------------------- cpufreq
[[clang::noinline]] void PianoThermal::cpuMapFastChannel(unsigned d)
{
  const auto &dom = domain_[d];
  if (!(dom.attributes & scmi::kDomFastChannel)) return;
  scmi::DomainFastChannels fcd{};
  scmi::describeDomainFastChannels(channel_, dom, d, fcd);  // force the GET attribute on SM8750
  auto map = [&](const scmi::FastChannelDesc &desc, IOMemoryMap *&reg, bool reads) {
    uint64_t refused = 0;
    auto fc = scmi::mapFastChannel(desc,
        [&](uint64_t pa, uint32_t bytes) -> uintptr_t {
          if (scmi::inRange(pa, bytes, scmi::kMboxRx, scmi::kMboxRxBytes)) return gMboxRx.va ? gMboxRx.va + (pa - scmi::kMboxRx) : 0;
          return mapFastRegister(pa, bytes, pa == desc.dbAddr ? fcDbMap_[d] : reg);
        },
        [&](uint64_t pa) {
          IOMemoryMap *&m = pa == desc.dbAddr ? fcDbMap_[d] : reg;
          OSSafeReleaseNULL(m);
        }, refused, reads);
    if (refused) note("cpufreq: domain %u: SCMI fast-channel refused outside CPUCP windows at %#llx", d, refused);
    return fc;
  };
  fcGet_[d] = map(fcd.get, fcGetMap_[d], true);
  fcSet_[d] = map(fcd.set, fcChanMap_[d], false);
  fcDbAddr_[d] = fcd.set.dbAddr;
  fcSet_[d].rateLimitUs = schedutil::rateLimitUs(dom, fcd.set.rateLimitUs);
  note("cpufreq: domain %u: SCMI fast-channel set=%u get=%u doorbell=%u rate=%u us", d,
       fcSet_[d].ready(), fcGet_[d].ready(), fcSet_[d].dbWidth, fcSet_[d].rateLimitUs);
}

void PianoThermal::cpuStartScheduler()
{
  if (bootArg("piano-cpufreq-inherit", 1)) {
    inheritRecommendation(true);
    sched_.inherited = true;
  }
  for (unsigned i = 0; i < gCpuCount; ++i) {
    const auto &c = gCpus[i];
    if (c.domain < kDomains && c.id < kMaxCpus) sched_.domains[c.domain].mask |= uint64_t(1) << c.id;
  }
  for (unsigned d = 0; d < kDomains; ++d) {
    auto &ds = sched_.domains[d];
    if (!domainOk_[d] || !fcSet_[d].ready() || !ds.mask || !domain_[d].levels[domain_[d].count - 1].khz) return;
    ds.index = d;
    ds.table = &domain_[d];
    ds.set = &fcSet_[d];
    ds.current = set_[d];
    ds.safe = scmi::fastestAtMost(domain_[d], stall::kSafeKhz[d]);
    // Some firmware shares an RMW doorbell between clock domains.
    const bool shared = d && fcDbAddr_[d] && fcDbAddr_[d] == fcDbAddr_[0];
    ds.lock.raw = shared ? sched_.domains[0].lock.raw : IOSimpleLockAlloc();
    if (!ds.lock.raw) return;
  }
  nanoseconds_to_absolutetime(32000000, &sched_.halfLife);
  {
    uint64_t duration = 0;
    if (gArgs.boosts && gArgs.inputMs) nanoseconds_to_absolutetime(uint64_t(gArgs.inputMs) * 1000000ull, &duration);
    sched_.inputBoostDurationAbs = duration;
    for (unsigned d = 0; d < kDomains; ++d) {
      // 3801 MHz on the Prime cluster resolves to exact OPP 13 (3801600 kHz); 3802 would overshoot.
      sched_.domains[d].inputBoostFloorKhz = (d == 1 && gArgs.inputMhz[1] == 3801)
                                                 ? schedutil::kInputBoostFloorPrimeKhz
                                                 : gArgs.inputMhz[d] * 1000u;
    }
  }
  gStallCall = thread_call_allocate_with_options(stallCall, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  sched_.base = mach_absolute_time();
  pianoknobctl::Lock lock(gCpuKnobLock);
  registerPerfcontrol(sched_, gCpuKnobs.effective(knobs::schedutil) != 0);
}

// Hand the channels to the poll thread before any mailbox transaction,
// including critical cuts. No sleeping, logging or mailbox IO under a spinlock.
void PianoThermal::cpuPauseScheduler(uint64_t now)
{
  if (!sched_.registered) return;
  // A cluster the stall watch took comes back with a pass that has read the sensors since, and has found every cpu zone under the
  // junction trip: the ladder steps from where it stood before the stall, which on a hot die is too fast.
  int32_t deci = 0;
  const int32_t trip = junctionTrips_.hotDeci ? junctionTrips_.hotDeci : gTrips.hotDeci;
  const bool cool = gStall.holding() && monitor_.allFresh() && cpuHottest(monitor_, deci) && deci < trip;
  for (unsigned d = 0; d < kDomains; ++d) {
    auto &ds = sched_.domains[d];
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      ds.policy.enabled = false;
      cpuAdoptLevels(d);
      cpuAdoptHeld(d);
      if (ds.held.on && cool && sweepAt_ > ds.held.at) {
        ds.held = {};
        gStall.hold(d, false);
      }
      if (ds.changed) {
        readback_[d].accepted(ds.current, now);
        governor_[d].setLevel(ds.current);
        ds.changed = false;
      }
    });
    eventControl_[d] = eventPolicy_[d] = false;
  }
}

// Under the domain's lock, while the callbacks are paused: a level the stall watch set in the middle of this pass is the request in
// force, as if the thread had made it.
void PianoThermal::cpuAdoptHeld(unsigned d)
{
  auto &ds = sched_.domains[d];
  if (!ds.held.on || !ds.changed || ds.since) return;
  ds.changed = false;
  const uint64_t now = nowNs();
  readback_[d].accepted(ds.current, now);
  governor_[d].setLevel(ds.current);
  if (set_[d] != ds.current) cpuRecordLevel(d, ds.current, now);
}

// Under the domain's lock: what the callbacks did since the last pass goes into the counters.
void PianoThermal::cpuAdoptLevels(unsigned d)
{
  auto &ds = sched_.domains[d];
  if (!ds.since) return;
  const uint64_t at = mach_absolute_time();
  if (at > ds.since) ds.levelTime[ds.accounted] += at - ds.since;
  for (unsigned i = 0; i < ds.table->count; ++i) {
    uint64_t ns = 0;
    if (ds.levelTime[i]) absolutetime_to_nanoseconds(ds.levelTime[i], &ns);
    residencyNs_[d][i] += ns;
    gPd[d].totalNs[i] += ns;
    ds.levelTime[i] = 0;
  }
  uint64_t now = 0;
  absolutetime_to_nanoseconds(at, &now);
  levelSinceNs_[d] = gPd[d].sinceNs = now;
  set_[d] = ds.accounted;
  changes_[d] += ds.moves;
  ds.moves = 0;
  ds.since = 0;
}

// For the 30 s report: the counters up to now, with the callbacks going on.
void PianoThermal::cpuTakeLevels(unsigned d)
{
  auto &ds = sched_.domains[d];
  if (sched_.registered)
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      if (!ds.since) return;
      cpuAdoptLevels(d);
      ds.since = mach_absolute_time();
    });
  cpuAccount(d, nowNs());
}

void PianoThermal::cpuResumeScheduler(bool unresolved, bool boost)
{
  if (!sched_.registered) return;
  for (unsigned d = 0; d < kDomains; ++d) {
    auto &ds = sched_.domains[d];
    auto &g = governor_[d];
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      cpuAdoptHeld(d);
      if (!retry_[d].uncertain()) ds.wanted = SchedDomain::kNone;   // answered, or read back since
      ds.current = readback_[d].requested();
      ds.policy = {g.floorLevel(), g.ceiling(cpuPolicy_.power),
                   eventControl_[d] && !unresolved && !boost && !retry_[d].uncertain()};
      if (ds.held.on && ds.held.level < ds.policy.ceiling) ds.policy.ceiling = ds.held.level;   // until the next pass has looked
      eventPolicy_[d] = ds.policy.enabled;
      if (!ds.policy.enabled) return;
      cpuAccount(d, nowNs());
      ds.accounted = set_[d];
      ds.since = mach_absolute_time();
    });
  }
}

[[clang::noinline]] void PianoThermal::cpuDescribeDomain(unsigned d, const scmi::Domain &dom)
{
  auto &list = logLine_;
  int at = 0;
  list[0] = 0;
  for (unsigned i = 0; i < dom.count && at < int(sizeof list) - 12; ++i)
    at = catf(list, sizeof list, at, " %u", dom.levels[i].khz / 1000);
  note("cpufreq: domain %u \"%s\": attributes %#x (%s, %s), rate limit %u us, sustained %u kHz (level %u -> %u MHz), %u levels (MHz):%s", d,
       dom.name, dom.attributes, dom.canSet ? "level set allowed" : "LEVEL SET NOT ALLOWED", dom.indexing ? "by index" : "by value",
       dom.rateLimitUs, dom.sustainedKhz, dom.sustainedLevel, dom.levels[dom.sustained].khz / 1000, dom.count, list);
  {   // the firmware's own figures per level (SCMI DESCRIBE_LEVELS: power cost, transition latency)
    auto &t = logLine_;
    int tat = 0;
    t[0] = 0;
    for (unsigned i = 0; i < dom.count && tat < int(sizeof t) - 24; ++i)
      tat = catf(t, sizeof t, tat, " %u:%u:%u", dom.levels[i].khz / 1000, dom.levels[i].power, dom.levels[i].latencyUs);
    note("cpufreq: domain %u table (MHz:power cost:latency us):%s", d, t);
  }
}

// The poll thread owns the mailbox. Readers only copy the completed summary.
[[clang::noinline]] void PianoThermal::cpuPublishLimits(unsigned d)
{
  const auto &dom = domain_[d];
  const auto &limits = limits_[d];
  const auto &r = limits.range;
  const Step at(stall::Stage::status);
  if (!gThermalLogLock && __atomic_load_n(&gScmiDomains, __ATOMIC_ACQUIRE)) return;
  if (gThermalLogLock) IOLockLock(gThermalLogLock);
  snprintf(gLimitLine[d], sizeof gLimitLine[d],
           " lim_min=%d lim_max=%d lim_keys=%u/%u lim_get=%d lim_write=%u lim_sets=%u lim_set=%d lim_at_ms=%llu",
           r.mhz(dom, r.minIndex), r.mhz(dom, r.maxIndex), r.minKey, r.maxKey, r.status,
           unsigned(!!(dom.attributes & scmi::kDomSetLimits)), limits.attempts, limits.setStatus,
           (unsigned long long)(nowNs() / 1000000ull));
  if (gThermalLogLock) IOLockUnlock(gThermalLogLock);
}

[[clang::noinline]] void PianoThermal::cpuDiscoverLimits(unsigned d, const scmi::Domain &dom)
{
  scmi::CpuLimits other;
  auto &limits = d < kDomains ? limits_[d] : other;
  limits.start(channel_, dom, d);
  const auto &r = limits.range;
  const int minimum = r.mhz(dom, r.minIndex), maximum = r.mhz(dom, r.maxIndex);
  note("cpufreq: domain %u LIMITS_GET %d, min/max keys %u/%u (%d/%d MHz), SET permission %u%s", d, r.status,
       r.minKey, r.maxKey, minimum, maximum, unsigned(!!(dom.attributes & scmi::kDomSetLimits)),
       d < kDomains ? "" : ", observation only");
  if (d < kDomains) {
    cpuPublishLimits(d);
  } else {
    catf(gOtherDomains, sizeof gOtherDomains, int(strlen(gOtherDomains)), " | d%u lim_min=%d lim_max=%d lim_get=%d",
         d, minimum, maximum, r.status);
  }
}

[[clang::noinline]] int PianoThermal::cpuBootLevel(unsigned d, const scmi::Domain &dom)
{
  if (d < kDomains) cpuMapFastChannel(d);
  int idx = -1;
  int32_t r = scmi::levelGet(channel_, dom, d, idx);
  if ((r || idx < 0) && d < kDomains && scmi::fastLevelGet(fcGet_[d], dom, idx)) r = 0;
  if (r || idx < 0) {
    note("cpufreq: domain %u: current level unknown (%d, %s)", d, r, scmi::statusName(r));
    return -1;
  }
  note("cpufreq: domain %u: at boot %u MHz (level %d of %u%s)", d, dom.levels[idx].khz / 1000, idx + 1, dom.count,
       unsigned(idx) >= dom.sustained ? ", at or above sustained: the boot stages left it fast" : "");
  return idx;
}

[[clang::noinline]] void PianoThermal::cpuDiscoverDomains(CpuMode mode)
{
  for (unsigned d = 0; d < protocol_.domains; ++d) {
    scmi::Domain &dom = d < kDomains ? domain_[d] : otherDomain_;
    const int32_t r = scmi::describeDomain(channel_, protocol_.version, d, dom, describeReply_);
    cpuDiscoverLimits(d, dom);
    if (r) {
      note("cpufreq: domain %u: no description (%d, %s)", d, r, scmi::statusName(r));
      continue;
    }
    cpuDescribeDomain(d, dom);
    const int idx = cpuBootLevel(d, dom);
    if (idx < 0) continue;
    // Only CPUs have a DT mapping, cooling zones and a governor. Never map a
    // FastChannel or write an unidentified fabric domain based on its number.
    if (d >= kDomains) continue;
    boot_[d] = idx;
    set_[d] = unsigned(idx);
    auto &khz = gPd[d].khz;
    for (unsigned i = 0; i < dom.count; ++i) khz[i] = dom.levels[i].khz;
    GovernorConfig gc;
    gc.capKhz = mode == CpuMode::fixed || gArgs.capGiven[d] ? capKhz(gArgs.cap[d]) : 0;
    gc.batteryKhz = capKhz(gArgs.bat[d]);
    gc.externalKhz = capKhz(gArgs.ac[d]);
    gc.floorKhz = gArgs.minMhz[d] * 1000;
    gc.hispeedKhz = gArgs.hispeed[d] * 1000;
    gc.stepMs = gArgs.fastMs;
    governor_[d].init(dom.canSet ? mode : CpuMode::report, gc, khz, dom.count, dom.sustained, unsigned(idx));
    governor_[d].setJunctionClampKhz(kJunctionClampKhz[d]);
    levelSinceNs_[d] = nowNs();
    readback_[d].rebase(unsigned(idx), levelSinceNs_[d]);
    gPd[d].count = dom.count < scmi::kMaxLevels ? dom.count : scmi::kMaxLevels;
    gPd[d].set = unsigned(idx);
    gPd[d].sinceNs = levelSinceNs_[d];
    gPd[d].step = -1;
    domainOk_[d] = true;
    if (mode >= CpuMode::fixed) {
      if (!dom.canSet) note("cpufreq: domain %u: the firmware does not allow LEVEL_SET; reporting only", d);
      else if (mode == CpuMode::fixed)
        note("cpufreq: domain %u: fixed at the fastest level <= %u MHz (and <= sustained): %u MHz; thermal limit: %s", d, gArgs.cap[d],
             dom.levels[governor_[d].ceiling(PowerSource::battery)].khz / 1000, tripsText());
      else
        note("cpufreq: domain %u: governor every %u ms, target 80 %% busy, hispeed %u MHz, floor %u MHz, caps: battery %u MHz, power %u "
             "MHz%s; thermal limit: %s",
             d, gArgs.tickMs, gArgs.hispeed[d], gArgs.minMhz[d], gArgs.bat[d], gArgs.ac[d], gc.capKhz ? ", fixed cap given" : "",
             tripsText());
    }
  }
}

void PianoThermal::cpuStart()
{
  readTopology();
  if (!gShmem.va || !gMbox.va) {
    note("cpufreq: SCMI channel or doorbell not mapped (%#llx, %#llx); off", (unsigned long long)scmi::kShmemTx,
         (unsigned long long)scmi::kMboxTx);
    return;
  }
  channel_.io = {nullptr, shmRead, shmWrite, ring, scmiNowUs, scmiPause, scmiSleep};
  int32_t r = scmi::queryProtocol(channel_, protocol_);
  if (r) {
    note("cpufreq: SCMI performance protocol: no answer (%d, %s); off for this boot", r, scmi::statusName(r));
    return;
  }
  note("cpufreq: SCMI performance protocol %u.%u, %u domains", protocol_.version >> 16, protocol_.version & 0xffff, protocol_.domains);
  const CpuMode mode = CpuMode(gArgs.cpufreq);
  cpuDiscoverDomains(mode);
  __atomic_store_n(&gScmiDomains, protocol_.domains, __ATOMIC_RELEASE);
  cpuOk_ = domainOk_[0] || domainOk_[1];
  if (cpuOk_ && mode >= CpuMode::fixed) {
    fill(gCpuHotOid, "piano_cpufreq_hot", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlCpuKnob, knobs::hot, "I",
         "CPU junction passive trip in C (85..95, root writes); per-zone passive and critical trips still apply");
    fill(gPropJunctionOid, "piano_cpufreq_prop_junction", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2, sysctlPropJunction,
         0, "I", "CPU junction controller: 1 the 4-stage proportional closed loop (95/98/101/104.5 C at hot 95), 0 the step-wise "
         "ladder; root writes 0/1");
    note("cpufreq: junction controller (machdep.piano_cpufreq_prop_junction, piano-cpufreq-prop-junction) now %u: 1 = full speed "
         "under 95 C, 1000 -> 880 -> 710 -> 450 per mille through 95 / 98 / 101 / 104.5 C (releases 92 / 95 / 98 / 101.5 C), the "
         "hard-clamp OPP above, Critical shared by both clusters, shifted with piano_cpufreq_hot; 0 = the step-wise ladder",
         gArgs.propJunction);
  }
  if (cpuOk_ && mode == CpuMode::govern) {
    __atomic_store_n(&gPerf, gArgs.perf, __ATOMIC_RELEASE);
    __atomic_store_n(&gSkinPolicy, gEnvArgs.skinPolicy, __ATOMIC_RELEASE);   // before gPerfReady: skinPolicyNow() switches to it
    __atomic_store_n(&gBatteryGuardOn, gEnvArgs.batteryGuard, __ATOMIC_RELEASE);
    __atomic_store_n(&gPerfReady, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAcFloorMhz, gArgs.acFloor, __ATOMIC_RELEASE);
    __atomic_store_n(&gLpmCapMhz, gArgs.lpmCap, __ATOMIC_RELEASE);
    __atomic_store_n(&gBatteryStrictPct, gArgs.batteryStrictPct, __ATOMIC_RELEASE);
    __atomic_store_n(&gAcHoldPct, gArgs.acHoldPct, __ATOMIC_RELEASE);
    __atomic_store_n(&gAcDropPct, gArgs.acDropPct, __ATOMIC_RELEASE);
    note("envelope: machdep.piano_cpufreq_skin_policy now %u (piano-cpufreq-skin-policy): 1 = the safety envelope (no skin cap "
         "under 42 C, the approach to the 45 C ceiling, 47 C emergency, boosts end at 45 C until under 43; GPU table 3 docked (table 2 handheld only by root's machdep.piano_gpu_skin_profile=1)"
         "), 0 = the stock comfort scenes (the GPU: machdep.piano_gpu_skin_table); "
         "machdep.piano_cpufreq_battery_guard now %u: battery 45 C no release (CPU and GPU floors), 48 C CPU Low Power cap, "
         "55 C slowest CPU; GPU steps at 50/52/54/56/58 C", gEnvArgs.skinPolicy, gEnvArgs.batteryGuard);
    if (!gArgs.androidArmed) cpuStartScheduler();
    registerPerf();
    __atomic_store_n(&gBoost, gArgs.boosts, __ATOMIC_RELEASE);
    registerBoost();
    note("boost: machdep.piano_cpufreq_boost now %u: launch %u / %u MHz (floor and ceiling) for %u ms, input %u / %u MHz floor for %u "
         "ms after the last HID report, GPU floor %u MHz at a launch (cap %u MHz, 0 none)%s; only with perf policy >= 1 on Balanced, below %u C skin, and "
         "while the cluster's hottest cpu zone is under %u C with none there in the last %u ms (an open boost ends at %u C) and its thermal limit is not active",
         gArgs.boosts, gArgs.launchMhz[0], gArgs.launchMhz[1], gArgs.launchMs, gArgs.inputMhz[0], gArgs.inputMhz[1], gArgs.inputMs,
         gArgs.gpuLaunchMhz, gArgs.gpuLaunchCapMhz, gArgs.gpuInputMhz ? " and on input" : "", gArgs.skinLimitC, gArgs.gateOpenC, gArgs.gateQuietMs, gArgs.gateEndC);
    note("cpufreq: perf policy (machdep.piano_cpufreq_perf, now %u): 1 = caps by PianoPolicy's profile whatever the source, skin steps "
         "%s (virtual skin of the board thermistors, %s), burst %u / %u MHz for <= %u ms at a load onset (gap %u ms, none from %u C "
         "skin), tick %u ms (machdep.piano_cpufreq_perf_tick_ms), downs held %u ms; 0 = caps by the measured source, hard caps %u / "
         "%u MHz, tick %u ms, 3 ticks down; thermal limit on top in both: %s",
         gArgs.perf, gArgs.skin ? "on" : "off", adc::hookLevel() ? "piano-thermal-adc on" : "piano-thermal-adc OFF: no skin reading, "
         "the lowest step's cap", gArgs.burst[0], gArgs.burst[1], gArgs.burstMs, gArgs.burstGapMs, gArgs.skinLimitC, __atomic_load_n(&gPerfTickMs, __ATOMIC_ACQUIRE),
         gArgs.perfDownMs, gArgs.legacyCap[0], gArgs.legacyCap[1], gArgs.tickMs, tripsText());
    note("cpufreq: perf policy 2 = beyond stock: as 1 without the skin table (sustained ceilings), the onset burst up to %u / %u MHz "
         "(over sustained only while open)", gArgs.burstMax[0], gArgs.burstMax[1]);
    __atomic_store_n(&gWalt, gArgs.walt, __ATOMIC_RELEASE);
    note("fullopp: machdep.piano_cpufreq_fullopp now %u (piano-cpufreq-fullopp): with perf policy >= 1 the whole table (tops %u / %u "
         "MHz, over sustained unless refused), the stock scenes by Energy Mode (Automatic / Low Power: normal, High Power: nolimits "
         "51 C), the battery limit (<= 3 %%: 1785 / 1401, <= 1 %%: 1363 / 1401 MHz), thermal recovery one "
         "level per %u ms under the junction release point, %s; walt: machdep.piano_cpufreq_walt now %u (max of the latest window and the mean of %u, frequency-"
         "invariant); %s",
         __atomic_load_n(&gFullopp, __ATOMIC_ACQUIRE), gArgs.hpmTop[0], gArgs.hpmTop[1], gArgs.fullRiseMs,
         gArgs.fullGate ? "the temperature gate of bursts and boosts kept (piano-cpufreq-fullopp-gate=1)"
                        : "no temperature gate of bursts and boosts beyond the thermal limit",
         gArgs.walt, perf::kWaltHist,
         gArgs.sweep ? "sweep control armed: machdep.piano_cpufreq_sweep0/1 (MHz pin)"
                     : "no sweep control");
    note("fullopp: machdep.piano_cpufreq_launch_clamp now %u (piano-cpufreq-launch-clamp): 1 = the launch pin held under the thermal "
         "limit (clamped, not cancelled at its first step)%s and the boost limit latched until its clear point (normal 48 / 45 C, "
         "nolimits 51 / 49 C) for bursts and boosts; 0 = the pin cancelled at the limit's first step, boosts up to the bare limit",
         __atomic_load_n(&gLaunchClamp, __ATOMIC_ACQUIRE), gArgs.fullGate ? " (not with piano-cpufreq-fullopp-gate=1: the pin keeps its gate)" : "");
  }
  if (cpuOk_ && mode == CpuMode::govern)
    note("cpufreq: power states (perf policy >= 1): ac-strong = external power (a source of >= %u mW) with the battery not draining "
         "(released at or above %u %%; dropped under it after %u ms of a mean under -%u mA, -%u mA under %u %%; back after %u ms "
         "charging), ac-weak, battery-high, battery-auto, low-power, battery-low; machdep.piano_cpufreq_ac_floor "
         "now %u: a floor of %u / %u MHz (cpu0-5 / cpu6-7) in ac-strong with High Power%s and in battery-high; machdep.piano_cpufreq_lpm_cap now %u: a cap of %u / "
         "%u MHz in low-power; the thermal limit, skin steps, battery limit and caps on top; 0 = off",
         gArgs.acMinMw, gArgs.acHoldPct, gArgs.acWindowMs, gArgs.acGraceMa, gArgs.acDeadbandMa, gArgs.acDropPct, gArgs.acReturnMs,
         gArgs.acFloor, gArgs.acFloor ? gArgs.acFloor0 : 0u, gArgs.acFloor,
         gArgs.acFloorAuto ? " or Automatic" : "", gArgs.lpmCap, gArgs.lpmCap ? gArgs.lpmCap0 : 0u, gArgs.lpmCap);
  if (cpuOk_ && mode == CpuMode::govern)
    note("gpu-floor: the GPU-active CPU floor (GpuActiveFloor.h) has no target by default (demand only, since 2026-12-20); "
         "machdep.piano_cpufreq_gpu_floor_mhz sets one (-1: %u / %u MHz on cpu0-5 / cpu6-7, N: N MHz): while the GPU's load (busy x "
         "current / top) is at or above 85 %% over 100 ms, released after 500 ms below, closed at the silicon gate's end; never in "
         "Low Power or battery-low; under every ceiling; machdep.piano_cpufreq_gpu_floor shows the state and counters",
         kGpuFloorMhz[0], kGpuFloorMhz[1]);
  if (gArgs.androidArmed) {
    androidDomains_ = true;
    for (unsigned d = 0; d < kDomains; ++d) {
      const Governor &g = governor_[d];
      const bool known = domainOk_[d] && domain_[d].canSet &&
          g.khz(g.fastestAtMost(kAndroidBaseKhz[d])) == kAndroidBaseKhz[d] &&
          g.khz(g.fastestAtMost(kAndroidNextKhz[d])) == kAndroidNextKhz[d];
      androidDomains_ &= known;
      if (!known) note("PianoCpuAndroidV1 refused domain=%u required_khz=%u,%u", d, kAndroidBaseKhz[d], kAndroidNextKhz[d]);
    }
  }
  IOService *source = copyService("IOPMPowerSource");
  power_ = powerSource(source);
  cpuSampleSoc(source, false);
  OSSafeReleaseNULL(source);
  powerAtNs_ = nowNs();
  if (mode >= CpuMode::fixed) note("cpufreq: power source: %s", powerName(power_));
  if (gArgs.boostS && cpuOk_) {
    boostEndNs_ = uint64_t(gArgs.boostS) * 1000000000ull;
    boostBackoff_ = BoostBackoff{};
    boostBackoff_.stepDeci = int32_t(gArgs.boostStepC) * 10;
    boostBackoff_.endDeci = int32_t(gArgs.boostEndC) * 10;
    boostBackoff_.stepMs = gArgs.fastMs;
    for (unsigned d = 0; d < kDomains; ++d) boostCapLevel_[d] = governor_[d].boostLevel(capKhz(gArgs.boostCap));
    char cap[48] = "";
    if (gArgs.boostCap) snprintf(cap, sizeof cap, " (no faster than %u MHz)", gArgs.boostCap);
    note("cpufreq: boot boost: every cluster that allows LEVEL_SET at its sustained level%s until %u s of uptime (piano-cpufreq-boost), "
         "the thermal limit on top (%s); then %s", cap, gArgs.boostS, tripsText(),
         mode == CpuMode::report ? "back to the level the boot stages left" : mode == CpuMode::fixed ? "the fixed level" : "the governor");
    if (gArgs.boostStepC)
      note("cpufreq: boot boost back-off: the hottest CPU sensor at %u.%u C steps the boost one level down every %u ms (never up "
           "again this boot), at %u.%u C the boost is over (piano-cpufreq-boost-step / -end)", gArgs.boostStepC / 10,
           gArgs.boostStepC % 10, gArgs.fastMs, gArgs.boostEndC / 10, gArgs.boostEndC % 10);
    else
      note("cpufreq: boot boost back-off: no stepping (piano-cpufreq-boost-step=0); at %u.%u C the boost is over "
           "(piano-cpufreq-boost-end)", gArgs.boostEndC / 10, gArgs.boostEndC % 10);
  }
}

// The thread's writes to the clusters, against the stall watch: it may take a cluster at any instant of the pass, also between the
// thread's decision and its write. So a FastChannel write is made under the domain's lock and never goes over a held level; a
// mailbox request, which takes too long for a spin lock, is announced first (the watch does not go over it) and looked at again
// afterwards.
bool PianoThermal::cpuFastSet(unsigned d, unsigned &want)
{
  auto &ds = sched_.domains[d];
  auto &fc = fcSet_[d];
  bool sent = false;
  const auto write = [&] {
    if (ds.held.on && want > ds.held.level) want = ds.held.level;
    sent = scmi::fastLevelSet(fc, domain_[d], want, scmiNowUs(nullptr));
    if (!sent) return;
    fc.lastWriteUs = scmiNowUs(nullptr);
    ds.current = want;
  };
  if (ds.lock.raw) schedutil::withWriter(ds.lock, FastRequest::Demand, write);
  else write();
  return sent;
}

int32_t PianoThermal::cpuMailboxSet(unsigned d, unsigned &want, bool allowFast, bool maySleep)
{
  if (allowFast && cpuFastSet(d, want)) return 0;
  auto &ds = sched_.domains[d];
  if (!ds.lock.raw) return scmi::requestLevel(channel_, nullptr, domain_[d], d, want, maySleep);
  uint64_t from = 0;
  schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
    if (ds.held.on && want > ds.held.level) want = ds.held.level;
    if (want < ds.wanted) ds.wanted = want;     // kNone, or the slowest asked for since the last answer: the watch goes no faster
    from = mach_absolute_time();
  });
  const int32_t r = scmi::requestLevel(channel_, nullptr, domain_[d], d, want, maySleep);
  schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
    if (!scmi::transportFailure(r)) ds.wanted = SchedDomain::kNone;   // without an answer it may still be taken
    if (ds.held.on && (want > ds.held.level || ds.held.at >= from)) {   // written meanwhile: the firmware saw either last, so once more
      auto &fc = *ds.set;
      if (want > ds.wanted) want = ds.wanted;   // no answer: no faster than the slowest asked for since the last one
      want = fc.anew(want < ds.held.level ? want : ds.held.level);
      fc.wrote = false;                         // not held back by the rate limit
      scmi::fastLevelSet(fc, *ds.table, want, scmiNowUs(nullptr));
      fc.lastWriteUs = scmiNowUs(nullptr);
      ds.held.at = mach_absolute_time();
      ds.current = want;
      if (r) ds.changed = true;                 // the caller books an answered request only (cpuAdoptHeld)
    } else if (!r) {
      ds.current = want;
    }
  });
  return r;
}

// The mailbox gives no answer, and the cluster has to go slower: the level over the FastChannel, in the same pass. Never a rise,
// neither over the level before nor over the one written here before: that waits for an answer. A lost request may still be taken,
// also after this write, so it is written again and again, each time a new word (FastChannel::anew), which stands for longer than the
// firmware takes to look: a word that changes to and fro faster can look the same to it each time. Nothing confirms it: the retry
// state keeps the level before, and the mailbox is asked as ever. Without a FastChannel, or within its rate limit, there is the mailbox alone.
void PianoThermal::cpuLower(unsigned d, unsigned want)
{
  const unsigned current = readback_[d].controlLevel(set_[d]), before = retry_[d].fastest(current);
  unsigned level = want < current ? want : current;
  if (level > domain_[d].sustained) level = domain_[d].sustained;   // no faster level goes by FastChannel
  const auto &fc = fcSet_[d];
  if (want >= before || (fc.wrote && fc.last <= (level ? level : 1u) && scmiNowUs(nullptr) - fc.lastWriteUs < scmi::kWordUs)) return;
  unsigned word = fc.anew(level);
  if (!cpuFastSet(d, word)) return;
  __atomic_fetch_add(&gFcLowered, 1u, __ATOMIC_RELAXED);
  const uint64_t now = nowNs();
  retry_[d].unconfirmed(before);
  readback_[d].accepted(level, now);
  governor_[d].setLevel(level);
  if (set_[d] != level) cpuRecordLevel(d, level, now);
}

// The level the governor wants for domain d, sent when it differs from the one set last.
[[clang::noinline]] void PianoThermal::cpuApply(unsigned d, unsigned want, uint64_t now, unsigned ceiling, bool reassert)
{
  Governor &g = governor_[d];
  ScmiRetry &retry = retry_[d];
  if (gStall.holding()) {
    auto &ds = sched_.domains[d];
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      cpuAdoptHeld(d);
      if (ds.held.on && want > ds.held.level) want = ds.held.level;
    });
  }
  const unsigned current = readback_[d].controlLevel(set_[d]);
  // A lost request may still put the cluster over its ceiling: ask for the level in force, not for the ladder's, which would be a
  // rise whenever the firmware takes it. After the answer the next pass goes up.
  if (want > current && retry.exceedsCeiling(current, ceiling)) want = current;
  if (!retry.shouldRequest(current, want, ceiling, now, reassert)) {
    g.setLevel(current);
    return;
  }
  const bool ceilingCorrection = retry.exceedsCeiling(current, ceiling);
  // Ceiling corrections, uncertain requests, sweep pins and above-sustained requests need firmware status.
  const bool allowFast = !reassert && !ceilingCorrection && !retry.uncertain() && !sweepSeen_[d] && want <= domain_[d].sustained;
  const bool maySleep = gArgs.scmiSleep && !ceilingCorrection;
  int32_t r = 0;
  if (eventControl_[d] && !reassert && !ceilingCorrection && !retry.uncertain()) {
    if (gPerfMax.pending()) {
      g.setLevel(current);
      return;
    }
    // Both domains are paused. A rate-limited event must not turn into a
    // mailbox request. The next callback or poll will reconsider demand.
    const Step at(stall::Stage::request, int(d));
    if (!cpuFastSet(d, want)) {
      g.setLevel(current);
      return;
    }
    __atomic_fetch_add(&gFcChanges, 1ull, __ATOMIC_RELAXED);
  } else {
    const Step at(stall::Stage::mailbox, int(d));
    // To go slower nobody waits a second time for a channel that is still taken: cpuLower does it, and the ladder's next step.
    // Nor long for the answer (0.1 ms as a rule): the FastChannel has the level already. A rise waits as ever.
    const uint32_t patience = channel_.freeWaitUs, replyPatience = channel_.replyWaitUs;
    if (want < retry.fastest(current) && channel_.lastError && fcSet_[d].ready()) {
      channel_.freeWaitUs = 0;
      if (want <= current) channel_.replyWaitUs = 5000;
    }
    r = cpuMailboxSet(d, want, allowFast && !gArgs.androidArmed, maySleep);
    channel_.freeWaitUs = patience;
    channel_.replyWaitUs = replyPatience;
  }
  __atomic_store_n(&gScmiSetSpinUs, channel_.levelSetSpinUs, __ATOMIC_RELAXED);
  __atomic_store_n(&gScmiSetSleeps, channel_.levelSetSleeps, __ATOMIC_RELAXED);
  const bool transportFault = scmi::transportFailure(r);
  const bool unsupported = r == -1 || r == -2 || r == -3 || r == -5;
  if (unsupported && want > domain_[d].sustained && !gAboveRefused[d]) {
    gAboveRefused[d] = true;
    // A readback retry can be denied after cpuPlanDomain. Revoke permission
    // before callbacks resume, keeping the last request and observation distinct.
    g.setPerfCap(g.perfKhz(), false);
    gPd[d].ceilKhz = g.khz(g.ceiling(cpuPolicy_.power));
    note("[%us] cpufreq: domain %u: %u MHz (above sustained) refused (%d, %s): bursts and High Power stay at sustained for this boot", upS(), d,
         domain_[d].levels[want].khz / 1000, r, scmi::statusName(r));
    g.setLevel(current);
    return;
  }
  if (gArgs.androidArmed) {
    androidRequestedLevel_[d] = true;
    androidRequestKey_[d] = domain_[d].levels[want].key;
    androidRequestStatus_[d] = r;
  }
  if (r) {
    if (++refusals_[d] <= 3 || refusals_[d] % 100 == 0)
      note("[%us] cpufreq: domain %u: %u MHz refused (%d, %s; %u refusals)", upS(), d, domain_[d].levels[want].khz / 1000, r,
           scmi::statusName(r), refusals_[d]);
    g.setLevel(readback_[d].controlLevel(set_[d]));
    if (transportFault) {
      cpuLower(d, want);
      retry.transportFailed(nowNs(), want);
    } else if (retry.refused(nowNs()))
      note("[%us] cpufreq: domain %u: %u consecutive refusals: back off ordinary requests for 1 s", upS(), d, ScmiRetry::kRefusalLimit);
    return;
  }
  retry.accepted();
  readback_[d].accepted(want, now, reassert);
  if (reassert) __atomic_fetch_add(&gPd[d].reasserts, 1u, __ATOMIC_RELAXED);
  g.setLevel(want);
  cpuRecordLevel(d, want, now);
}

// The time at the present level up to now into the counters. A tick's own time can lie a little before the last account.
void PianoThermal::cpuAccount(unsigned d, uint64_t now)
{
  if (now > levelSinceNs_[d]) {
    residencyNs_[d][set_[d]] += now - levelSinceNs_[d];
    levelSinceNs_[d] = now;
  }
  if (now > gPd[d].sinceNs) {
    if (set_[d] < scmi::kMaxLevels) gPd[d].totalNs[set_[d]] += now - gPd[d].sinceNs;
    gPd[d].sinceNs = now;
  }
}

void PianoThermal::cpuRecordLevel(unsigned d, unsigned level, uint64_t now)
{
  cpuAccount(d, now);
  __atomic_store_n(&gPd[d].set, level, __ATOMIC_RELAXED);
  set_[d] = level;
  ++changes_[d];
}

void PianoThermal::cpuAndroidInputs(uint64_t now)
{
  const Step at(stall::Stage::battery);
  androidInputsAt_ = now;
  refreshService(androidPower_, "IOPMPowerSource", now, androidPowerLookup_);
  const PowerSource source = powerSource(androidPower_);
  if (source != power_) {
    note("[%us] cpufreq: power source: %s -> %s", upS(), powerName(power_), powerName(source));
    powerAtNs_ = 0;
  }
  power_ = source;

  refreshService(androidPolicy_, "PianoPolicy", now, androidPolicyLookup_);
  OSObject *lpm = androidPolicy_ ? androidPolicy_->copyProperty("piano-policy-lpm") : nullptr;
  OSNumber *number = OSDynamicCast(OSNumber, lpm);
  androidLpm_ = number ? androidCpuLpmValue(number->numberOfBits(), number->unsigned64BitValue()) : -1;
  OSSafeReleaseNULL(lpm);
}

[[clang::noinline]] void PianoThermal::cpuAndroidReport(const AndroidCpuInput &in, const AndroidCpuSelection &selection, bool slow)
{
  const int phase = int(in.requested) | int(selection.enabled) << 1 | int(in.source) << 2 | int(in.profile) << 4 |
      (in.lpm + 1) << 6 | int(in.boost) << 8 | int(in.valid) << 9 | int(in.domains) << 10 | int(in.sleeping) << 11;
  if (!slow && phase == androidPhase_) return;
  androidPhase_ = phase;
  uint32_t selected[kDomains] = {}, sustained[kDomains] = {}, thermal[kDomains] = {};
  for (unsigned d = 0; d < kDomains; ++d) {
    if (boot_[d] < 0) continue;
    const Governor &g = governor_[d];
    const unsigned limit = in.boost ? g.boostLevel(capKhz(gArgs.boostCap), boostCapLevel_[d]) : g.ceiling(selection.power);
    selected[d] = g.khz(limit);
    sustained[d] = g.khz(g.sustained());
    thermal[d] = g.khz(g.limit());
  }
  note("PianoCpuAndroidV1 enabled=%u requested=%u source=%s profile=%u lpm=%u lpm_valid=%u boost=%u valid=%u base_khz=2400000,2438400 "
       "selected_khz=%u,%u sustained_khz=%u,%u thermal_limit=%u,%u",
       selection.enabled, in.requested, in.source == PowerSource::external ? "external" : in.source == PowerSource::battery ? "battery" : "unknown",
       unsigned(in.profile), unsigned(in.lpm == 1), in.lpm >= 0, in.boost, in.valid,
       selected[0], selected[1], sustained[0], sustained[1], thermal[0], thermal[1]);
  for (unsigned d = 0; d < kDomains && !channel_.lastError; ++d) {
    if (!domainOk_[d]) continue;
    int actual = -1;
    const Step at(stall::Stage::readback, int(d));
    const int32_t status = scmi::levelGet(channel_, domain_[d], d, actual);
    const bool known = !status && actual >= 0;
    note("PianoCpuAndroidV1 scmi domain=%u get_key=%u get_known=%u get_status=%d actual_khz=%u "
         "request_key=%u request_valid=%u request_status=%d changes=%u refusals=%u",
         d, known ? domain_[d].levels[actual].key : 0u, known, status, known ? domain_[d].levels[actual].khz : 0u,
         androidRequestKey_[d], androidRequestedLevel_[d], androidRequestStatus_[d], changes_[d], refusals_[d]);
  }
}

void PianoThermal::cpuAndroidSuspend()
{
  androidActive_ = false;
  const Profile profile = Profile(__atomic_load_n(&profile_, __ATOMIC_ACQUIRE));
  const AndroidCpuInput in{true, __atomic_load_n(&gAndroidRequested, __ATOMIC_ACQUIRE) == 1,
      domainOk_[0] && domainOk_[1], false, false, true, PowerSource::unknown, profile, androidLpm_};
  const auto selection = androidCpuSelection(in);
  const uint64_t now = nowNs();
  for (unsigned d = 0; d < kDomains; ++d) {
    if (!domainOk_[d]) continue;
    Governor &g = governor_[d];
    g.selectAndroidCap(kAndroidBaseKhz[d]);
    cpuApply(d, g.enforce(selection.power), now, g.ceiling(selection.power));
  }
  cpuAndroidReport(in, selection, false);
}

// Every pass: the thermal limit after a sweep (fixed and governor modes), the caps, and with a load decision the level; report
// mode asks LEVEL_GET at the log cadence only (slow).
[[clang::noinline]] bool PianoThermal::cpuSample(const Monitor &m, uint64_t now, bool fullBefore, bool loadTick,
                                                 bool sensorsDue, int32_t (&busy)[kDomains])
{
  if (gArgs.androidArmed) {
    if (loadTick || !androidInputsAt_) cpuAndroidInputs(now);
  }
  const bool sourceDue = !powerAtNs_ || (fullBefore && (fullSeen_ != 1 || (!socSampled_ && gArgs.androidArmed && loadTick))) ||
      now < powerAtNs_ || now - powerAtNs_ >= 10000000000ull;
  if (sourceDue) {
    const Step at(stall::Stage::battery);
    IOService *source = gArgs.androidArmed ? androidPower_ : copyService("IOPMPowerSource");
    if (!gArgs.androidArmed) {
      const PowerSource p = powerSource(source);
      if (p != power_ && gArgs.cpufreq == 3) note("[%us] cpufreq: power source: %s -> %s", upS(), powerName(power_), powerName(p));
      power_ = p;
    }
    cpuSampleSoc(source, fullBefore);
    if (!gArgs.androidArmed) OSSafeReleaseNULL(source);
    powerAtNs_ = now;
  }
  // The boost's own thermal back-off (2026-11-15, ufs5r3): one decision per poll on the hottest CPU reading, before the
  // domains and only while the boost is live (a step lowers every domain's boost cap level at once; the heat end shortens the
  // boost so each domain's boostStep takes its over transition on this same poll). The cap only steps down: a cooler spell
  // must not raise it again; past the boost's seconds there is nothing left to step or end.
  if (sensorsDue && boostEndNs_ && !boostBackoff_.ended && !boostClockReset_ && now < boostEndNs_) {
    int32_t hotDeci = -32768;
    if (cpuHottest(m, hotDeci)) {
      const BoostBackoffEvent backoff = boostBackoff(boostBackoff_, hotDeci, now / 1000000ull);
      if (backoff == BoostBackoffEvent::step) {
        for (unsigned d = 0; d < kDomains; ++d) {
          if (!domainOk_[d] || !domain_[d].canSet || !boostCapLevel_[d]) continue;
          --boostCapLevel_[d];
          note("[%us] cpufreq: domain %u: boost: capped at %u.%u C: %u MHz", upS(), d, uint32_t(hotDeci) / 10,
               uint32_t(hotDeci) % 10,
               domain_[d].levels[governor_[d].boostLevel(capKhz(gArgs.boostCap), boostCapLevel_[d])].khz / 1000);
        }
      } else if (backoff == BoostBackoffEvent::end) {
        note("[%us] cpufreq: boost: %u.%u C ends the boot boost (the thermal back-off, at or above %u C)", upS(),
             uint32_t(hotDeci) / 10, uint32_t(hotDeci) % 10, gArgs.boostEndC);
      }
    }
  }
  if (loadTick) {
    if (loadEvents_) {
      for (unsigned d = 0; d < kDomains; ++d) busy[d] = loadNow_[d];   // passLoad's, from the scheduler
    } else {
      const Step at(stall::Stage::load);
      domainBusy(busy);
      loadCadence_.observe(now, busy[0], busy[1]);
    }
    __atomic_fetch_add(&gLoadSamples, 1u, __ATOMIC_RELAXED);
  }
  return sourceDue;
}

void PianoThermal::cpuSampleSoc(IOService *source, bool fullOpp)
{
  // The full table's battery limit, BatteryStrict and PianoA830's battery-strict rule share this reading.
  sampledSoc_ = batterySoc(source);
  socSampled_ = fullOpp && sampledSoc_ >= 0;
  if (sampledSoc_ >= 0) __atomic_store_n(&gSocPct, sampledSoc_, __ATOMIC_RELEASE);
}

void PianoThermal::cpuUpdateSocLimit()
{
  const unsigned before = socLimit_.level();
  gSoc = sampledSoc_;
  gSocLevel = socLimit_.update(sampledSoc_);
  if (gSocLevel != before)
    note("[%us] fullopp: battery %d %%: limit level %u -> %u (%u / %u MHz)", upS(), sampledSoc_, before, gSocLevel,
         socLimit_.khz(0) / 1000, socLimit_.khz(1) / 1000);
}

// PianoPower's PianoCharge: the battery's net current = the valid gauges' Pack0MA + Pack1MA (+ charging; PianoPower publishes the
// int32 currents as uint32), their sample at most 5 s old. False: none (the caller checks UptimeMs).
[[clang::noinline]] static bool packCurrentMa(OSDictionary *dict, int32_t &ma)
{
  auto num = [dict](const char *key) -> uint32_t {
    OSNumber *v = dict ? OSDynamicCast(OSNumber, dict->getObject(key)) : nullptr;
    return v && v->unsigned64BitValue() <= 0xffffffffull ? v->unsigned32BitValue() : 0u;
  };
  int32_t sum = 0;
  unsigned packs = 0;
  for (unsigned i = 0; i < 2; ++i) {
    char valid[16], current[16];
    snprintf(valid, sizeof valid, "Pack%uValid", i);
    snprintf(current, sizeof current, "Pack%uMA", i);
    if (!num(valid)) continue;
    sum += int32_t(num(current));
    ++packs;
  }
  const bool ok = packs && num("PackAgeMs") <= 5000;
  ma = ok ? sum : 0;
  return ok;
}

[[clang::noinline]] void PianoThermal::cpuUpdateBalance(uint64_t now)
{
  const uint64_t nowMs = now / 1000000ull;
  if (!inputAtNs_ || now < inputAtNs_ || now - inputAtNs_ >= 1000000000ull) {
    const Step step(stall::Stage::charger);
    inputAtNs_ = now;
    uint32_t mw = 0;
    int32_t ma = 0;
    bool fresh = false, maValid = false;
    if (power_ == PowerSource::external) {
      refreshService(chargeSvc_, "PianoPower", now, chargeLookupNs_);
      OSObject *o = chargeSvc_ ? chargeSvc_->copyProperty("PianoCharge") : nullptr;
      OSDictionary *dict = OSDynamicCast(OSDictionary, o);
      auto num = [dict](const char *key) -> uint32_t {
        OSNumber *v = dict ? OSDynamicCast(OSNumber, dict->getObject(key)) : nullptr;
        return v && v->unsigned64BitValue() <= 0xffffffffull ? v->unsigned32BitValue() : 0u;
      };
      OSNumber *up = dict ? OSDynamicCast(OSNumber, dict->getObject("UptimeMs")) : nullptr;
      if (up) {
        const uint64_t at = up->unsigned64BitValue();
        fresh = at <= nowMs + 1000 && nowMs <= at + 10000;
        // a negative reading (an int32 published as uint32) is out of range: VBUS / AppliedICL > 30 V / 10 A read as none
        const uint32_t vbus = num("VBUS"), icl = num("AppliedICL");
        mw = fresh ? perf::chargerCapabilityMw(num("ContractValid") != 0, num("ContractMV"), num("SourceMA"),
                                               vbus <= 30000 ? vbus : 0, icl <= 10000 ? icl : 0) : 0;
        int32_t sum = 0;
        maValid = packCurrentMa(dict, sum) && fresh;
        ma = maValid ? sum : 0;
      }
      OSSafeReleaseNULL(o);
    }
    inputMw_ = mw;
    inputFresh_ = fresh;
    batteryMa_ = ma;
    batteryMaValid_ = maValid;
    const perf::BalanceConfig bc{gArgs.acMinMw, int32_t(gArgs.acDeadbandMa), int32_t(gArgs.acGraceMa),
                                 __atomic_load_n(&gAcHoldPct, __ATOMIC_ACQUIRE), __atomic_load_n(&gAcDropPct, __ATOMIC_ACQUIRE),
                                 gArgs.acWindowMs, gArgs.acReturnMs, 300000, 300000};
    acReleased_ = balance_.update(nowMs, power_ == PowerSource::external, mw, __atomic_load_n(&gSocPct, __ATOMIC_ACQUIRE), maValid, ma, bc);
    int32_t mean = 0;
    const bool meanOk = balance_.mean(nowMs, gArgs.acWindowMs, mean);
    __atomic_store_n(&gBatteryMa, maValid ? ma : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gBatteryMeanMa, meanOk ? mean : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gBatteryMeanValid, meanOk ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAcReturnMs, balance_.returnHoldMs(), __ATOMIC_RELEASE);
  }
}

[[clang::noinline]] void PianoThermal::cpuUpdateBattery(uint64_t now)
{
  const uint64_t nowMs = now / 1000000ull;
  const bool sweep = battSweep_;
  battSweep_ = false;
  if (BatteryRead::due(now, battAtNs_, sweep)) {
    const Step step(stall::Stage::charger);
    battAtNs_ = now;
    bool valid = false;
    int32_t milli = 0;
    refreshService(chargeSvc_, "PianoPower", now, chargeLookupNs_);
    OSObject *o = chargeSvc_ ? chargeSvc_->copyProperty("PianoCharge") : nullptr;
    OSDictionary *dict = OSDynamicCast(OSDictionary, o);
    OSNumber *up = dict ? OSDynamicCast(OSNumber, dict->getObject("UptimeMs")) : nullptr;
    OSNumber *tv = dict ? OSDynamicCast(OSNumber, dict->getObject("BatteryTempValid")) : nullptr;
    OSNumber *td = dict ? OSDynamicCast(OSNumber, dict->getObject("BatteryTempDeciC")) : nullptr;
    const uint64_t at = up ? up->unsigned64BitValue() : 0;
    const bool fresh = up && at <= nowMs + 1000 && nowMs <= at + 10000;
    if (fresh && tv && td && tv->unsigned32BitValue()) {
      const int32_t dc = int32_t(td->unsigned32BitValue());   // an int32 published as uint32
      valid = dc >= -400 && dc <= 1250;
      milli = dc * 100;
    }
    int32_t ma = 0;
    const bool maValid = packCurrentMa(dict, ma) && fresh;
    OSSafeReleaseNULL(o);
    battChargeValid_ = valid;
    battChargeMilli_ = milli;
    charging_.update(maValid, ma);   // the guard's charging reason (guardHolds)
  }
}

// machdep.piano_cpufreq_state's junction fields (whole words; the sysctl's reads may be one update old)
[[clang::noinline]] static void publishJunction(unsigned d, const Governor &g)
{
  const junction::Loop &loop = g.junction();
  __atomic_store_n(&gPd[d].jnProp, g.proportionalJunction() ? 1u : 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&gPd[d].jnStage, unsigned(loop.stage()), __ATOMIC_RELAXED);
  __atomic_store_n(&gPd[d].jnPermille, g.proportionalJunction() ? g.junctionPermille() : 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&gPd[d].jnClamp, loop.clamped() ? 1u : 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&gPd[d].jnControlDeci, loop.initialized() ? loop.controlDeci() : -9999, __ATOMIC_RELAXED);
}

[[clang::noinline]] void PianoThermal::cpuJunctionInputs(const Monitor &m, CpuDomainPolicy &config, bool critical)
{
  const bool highPowerEnvelope = config.fullNow && !config.beyond && config.highNow && config.envOn;
  const ClusterTrips trips = perf::junctionEnvelope(liveJunctionTrips(config.fullNow, config.hotC), highPowerEnvelope, skin_, batteryGuard_.level());
  config.junctionTightened = trips.hotDeci && (!junctionTrips_.hotDeci || trips.hotDeci < junctionTrips_.hotDeci);
  if (trips.hotDeci != junctionTrips_.hotDeci || trips.releaseDeci != junctionTrips_.releaseDeci ||
      trips.coolRecovery != junctionTrips_.coolRecovery) {
    for (auto &governor : governor_) governor.resetCooling();
    junctionTrips_ = trips;
    __atomic_store_n(&gCoolRecovery, unsigned(trips.coolRecovery), __ATOMIC_RELAXED);
    __atomic_store_n(&gJunctionTripDeci, trips.hotDeci, __ATOMIC_RELAXED);
  }
  const bool bridgeReleaseBand = trips.coolRecovery && config.pstate == perf::PowerState::acStrong;
  for (unsigned d = 0; d < kDomains; ++d) {
    config.thermal[d] = clusterThermal(m, d, trips, critical, &zoneReadings_[d]);
    governor_[d].bindZones(&zoneReadings_[d]);
    governor_[d].setBridgeReleaseBand(bridgeReleaseBand);
    governor_[d].setJunctionStages(clusterJunctionStages(d, trips));
  }
}

[[clang::noinline]] void PianoThermal::cpuSampleSkin()
{
  int32_t in5[perf::kSkinInputs] = {};
  uint32_t mask = 0;
  {
    const Step at(stall::Stage::skin);
    skin_ = adc::hookSkin(in5, mask);
  }
  for (unsigned i = 0; i < perf::kSkinInputs; ++i) skinIn_[i] = in5[i];
  skinInMask_ = mask;
  envelopeSkin_ = perf::envelopeSkin(skin_, skinIn_, skinInMask_);
  gSkinMilli = skin_.milliC;
  gSkinValid = skin_.valid;
  gSkinUsed = skin_.used;
  __atomic_store_n(&gEnvSkinMilli, envelopeSkin_.milliC, __ATOMIC_RELAXED);
  __atomic_store_n(&gEnvSkinValid, envelopeSkin_.valid ? 1u : 0u, __ATOMIC_RELAXED);
  if (gArgs.skin)
    for (unsigned d = 0; d < kDomains; ++d) skinCaps_[d].update(d, skin_);
  for (unsigned d = 0; d < kDomains; ++d) {   // the envelope's rungs, tracked whatever the policy (a switch starts from them)
    envCaps_[d].update(d, envelopeSkin_.valid, envelopeSkin_.milliC);
    __atomic_store_n(&gEnvStep[d], envCaps_[d].step(), __ATOMIC_RELEASE);
    __atomic_store_n(&gEnvKhz[d], envCaps_[d].khz(), __ATOMIC_RELEASE);
  }
}

[[clang::noinline]] void PianoThermal::cpuUpdateSkin(bool perfMode, bool fullNow, bool envOn, bool clampNow, perf::Scene scene)
{
  if (gArgs.cpufreq == 3 && uint32_t(envOn) != envPolicySeen_) {
    envPolicySeen_ = envOn;
    note("[%us] envelope: skin policy %s%s", upS(), envOn ? "safety envelope" : "stock comfort scenes",
         perfMode && gArgs.skin ? "" : " (the envelope needs perf policy >= 1 and piano-cpufreq-skin=1)");
  }
  // The launch / input boost in force (Perf.h): only with perf policy >= 1, machdep.piano_cpufreq_boost, the Balanced caps (not
  // Power Saver) and the skin under its boost limit; the silicon gate below decides per cluster.
  // The launch clamp (Perf.h, 2026-11-29): with the full table Android's boost_limit latch on the scene's limit and clear point,
  // tracked whatever the switch, so switching it on starts from the latch's real state; used for bursts and boosts only when on.
  if (fullNow) {
    const perf::SceneTable st = perf::sceneTable(scene);
    const bool was = boostLatch_.latched();
    // the envelope's latch points when it is the skin policy (45 / 43 C), else the scene's (48 / 45, 51 / 49 C)
    const int32_t latchSet = envOn ? perf::kEnvelopeBoostLimitMilli : st.boostLimitMilli;
    const int32_t latchClear = envOn ? perf::kEnvelopeBoostClearMilli : st.boostClearMilli;
    const perf::Skin &skin = envOn ? envelopeSkin_ : skin_;
    if (boostLatch_.update(skin.valid, skin.milliC, latchSet, latchClear) != was)
      note("[%us] fullopp: boost limit %s at %s C skin (%s: set at %d C, cleared under %d C)%s", upS(), was ? "cleared" : "set",
           Deci(skin.milliC / 100).s, envOn ? "envelope" : st.name, latchSet / 1000, latchClear / 1000,
           clampNow ? "" : " (machdep.piano_cpufreq_launch_clamp=0: not applied)");
    __atomic_store_n(&gBoostLatch, boostLatch_.latched() ? 1u : 0u, __ATOMIC_RELEASE);
    if (gArgs.cpufreq == 3 && uint32_t(clampNow) != clampSeen_) {
      clampSeen_ = clampNow;
      note("[%us] fullopp: launch clamp %s", upS(), clampNow ? "on (the launch pin under the thermal limit, the boost limit latched)"
                                                           : "off (the pin cancelled at the thermal limit's first step)");
    }
  }
}

[[clang::noinline]] void PianoThermal::cpuUpdateGpuFloor(uint64_t nowMs, perf::PowerState pstate)
{
  const Step at(stall::Stage::gpu);
  const auto gpu = PianoGpuLoad::recent(adreno830_dcvs_load(), nowMs);
  const bool prevOn = gpuFloor_.on();
  gpuFloor_.update(nowMs, gpu.loadPermille, pstate == perf::PowerState::lowPower || pstate == perf::PowerState::batteryLow);
  __atomic_store_n(&gGpuFloorOn, gpuFloor_.on() ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gGpuFloorReason, uint32_t(gpuFloor_.reason()), __ATOMIC_RELEASE);
  __atomic_store_n(&gGpuFloorEngages, gpuFloor_.engages(), __ATOMIC_RELEASE);
  __atomic_store_n(&gGpuFloorReleases, gpuFloor_.releases(), __ATOMIC_RELEASE);
  __atomic_store_n(&gGpuFloorAvg, gpu.loadPermille, __ATOMIC_RELEASE);
  __atomic_store_n(&gGpuFloorBusy, gpu.busyPermille, __ATOMIC_RELEASE);
  if (gArgs.cpufreq != 3 || !gPerfReady) return;
  if (gpuFloor_.on() != prevOn)
    note("[%us] gpu-floor: %s (%s, %u.%u%% load over the 100 ms window at %u.%u%% busy; engages=%u releases=%u)", upS(),
         gpuFloor_.on() ? "the CPU floor on" : "the CPU floor off", perf::gpuFloorReasonName(gpuFloor_.reason()),
         __atomic_load_n(&gGpuFloorAvg, __ATOMIC_ACQUIRE) / 10, __atomic_load_n(&gGpuFloorAvg, __ATOMIC_ACQUIRE) % 10,
         __atomic_load_n(&gGpuFloorBusy, __ATOMIC_ACQUIRE) / 10, __atomic_load_n(&gGpuFloorBusy, __ATOMIC_ACQUIRE) % 10,
         gpuFloor_.engages(), gpuFloor_.releases());
}

[[clang::noinline]] void PianoThermal::cpuPowerReport(const CpuDomainPolicy &config, bool batteryStrict, unsigned packRung)
{
  const auto now = config.now;
  const auto profile = config.profile;
  const auto pstate = config.pstate;
  const auto battHeat = config.battHeat;
  const auto acFloorMhz = config.acFloorMhz, lpmCapMhz = config.lpmCapMhz;
  const bool inputStrong = acReleased_, perfMode = config.perfMode, highNow = config.highNow;
  // the floor's High Power leg under the battery guard (Envelope.h gpuPowerStateGuarded): warm and above the ac-weak floor stays off
  const bool acOn = perf::perfFloorKhz(1, acFloorMhz, gArgs.acFloor0, pstate, highNow && battHeat == perf::BatteryHeat::normal,
                                       gArgs.acFloorAuto, releaseCpuFloor()) != 0;
  const bool lpmOn = perf::lowPowerCapMhz(1, lpmCapMhz, gArgs.lpmCap0, pstate, gArgs.bat[1], gArgs.bat[0]) != 0;
  if (perfMode && gArgs.cpufreq == 3 && (uint32_t(pstate) != powerStateSeen_ || uint32_t(acOn) != acFloorSeen_ ||
                                         uint32_t(lpmOn) != lpmCapSeen_)) {
    note("[%us] cpufreq: power state %s (charger %u mW%s, battery %d mA%s, %d %%, %s): floor %s, Low Power cap %s", upS(),
         perf::powerStateName(pstate), inputMw_, inputFresh_ ? "" : ", no fresh reading", batteryMa_, batteryMaValid_ ? "" : " (none)",
         __atomic_load_n(&gSocPct, __ATOMIC_ACQUIRE), profileName(profile), acOn ? "on" : "off", lpmOn ? "on" : "off");
    powerStateSeen_ = uint32_t(pstate);
    acFloorSeen_ = acOn;
    lpmCapSeen_ = lpmOn;
  }
  __atomic_store_n(&gPowerState, uint32_t(pstate), __ATOMIC_RELEASE);
  __atomic_store_n(&gInputMw, inputMw_, __ATOMIC_RELEASE);
  __atomic_store_n(&gInputStrong, inputStrong ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gAcFloorOn, acOn ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLpmCapOn, lpmOn ? 1u : 0u, __ATOMIC_RELEASE);
  // the GPU (combined7, ws-cadence): the same state, without the CPU's battery-low (PianoA830 applies its own battery-strict rule);
  // combined8: the battery guard on top (gpuPowerStateGuarded demotes the battery-strict branch's state as pstate is demoted)
  gpuPowerStateReport(batteryStrict ? perf::powerState(power_ == PowerSource::external, power_ == PowerSource::battery, inputStrong,
                                                      profile == Profile::saver, highNow, false)
                                    : pstate,
                      pstate, battHeat, packRung, power_, profile, inputMw_, inputStrong, now);
}

[[clang::noinline]] bool PianoThermal::cpuTickAndroidValid(const Monitor &m, bool fullNow, uint32_t hotC, bool critical)
{
  const ClusterTrips trips = liveJunctionTrips(fullNow, hotC);
  const auto validForAndroid = [&](unsigned domain) {
    const ThermalInput sample = clusterThermal(m, domain, trips, critical);
    return sample.valid && !sample.cut;
  };
  return validForAndroid(0) && validForAndroid(1);
}

[[clang::noinline]] PianoThermal::CpuTickBattery PianoThermal::cpuTickBattery(bool perfMode, uint64_t now)
{
  cpuUpdateBalance(now);
  const bool inputStrong = acReleased_;
  const uint32_t strictPct = perfMode ? __atomic_load_n(&gBatteryStrictPct, __ATOMIC_ACQUIRE) : 0u;
  const bool batteryStrict = batteryStrict_.update(power_ == PowerSource::battery, __atomic_load_n(&gSocPct, __ATOMIC_ACQUIRE), strictPct);
  __atomic_store_n(&gBatteryStrict, batteryStrict ? 1u : 0u, __ATOMIC_RELEASE);
  // the battery guard (Envelope.h): the warmer of the ADC battery thermistor (the skin's input) and PianoPower's BatteryTempDeciC
  // (the charging policy's warmest reading: both gauges, that thermistor, the firmware's), PianoPower's read once a second whatever
  // the source and fresh within 10 s; no reading is never cool (the guard holds at least warm)
  cpuUpdateBattery(now);
  const bool adcBatt = perfMode && (skinInMask_ & (1u << perf::kSkinBattery)) != 0;
  int32_t battMilli = 0;
  const unsigned packSource = perf::batteryTemp(adcBatt, skinIn_[perf::kSkinBattery], battChargeValid_, battChargeMilli_, battMilli);
  const bool battValid = packSource != 0;
  batteryGuard_.update(battValid, battMilli);
  packLadder_.update(battValid, battMilli);
  const bool guardOn = perfMode && __atomic_load_n(&gBatteryGuardOn, __ATOMIC_ACQUIRE);
  const perf::BatteryHeat battHeat = guardOn ? batteryGuard_.level() : perf::BatteryHeat::normal;
  const unsigned packRung = packLadder_.activeRung(guardOn);
  const uint64_t sample = uint64_t(uint32_t(battMilli)) << 32 | packSource << 8 | unsigned(guardOn) << 3 | packRung;
  __atomic_store_n(&gGpuBatterySample, sample, __ATOMIC_RELEASE);
  __atomic_store_n(&gBattMilli, battValid ? battMilli : 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gBattValid, battValid ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gBattSrc, (adcBatt ? 1u : 0u) | (battChargeValid_ ? 2u : 0u), __ATOMIC_RELEASE);
  __atomic_store_n(&gBattHeat, uint32_t(battHeat), __ATOMIC_RELEASE);
  if (gArgs.cpufreq == 3 && uint32_t(battHeat) != battHeatSeen_) {
    if (battHeatSeen_ != 9 || battHeat != perf::BatteryHeat::normal)
      note("[%us] envelope: battery guard %s at %s C (%s)%s", upS(), perf::batteryHeatName(battHeat),
           battValid ? Deci(battMilli / 100).s : "-", battValid ? (adcBatt && battChargeValid_ ? "ADC + PianoPower" : adcBatt ? "ADC" :
           "PianoPower") : "no reading", battHeat == perf::BatteryHeat::critical ? ": the slowest levels, no boosts"
           : battHeat == perf::BatteryHeat::hot ? ": the Low Power cap, no boosts" : battHeat == perf::BatteryHeat::warm
           ? ": no performance release" : "");
    battHeatSeen_ = uint32_t(battHeat);
  }
  return {inputStrong, batteryStrict, battHeat, packRung};
}
void PianoThermal::cpuTick(const Monitor &m, bool slow, bool loadTick, bool sensorsDue, uint64_t loadWindowNs)
{
  if (!cpuOk_) {
    if (gArgs.androidArmed && androidPhase_ < 0) {
      const AndroidCpuInput in{true, false, false, false, false, false, PowerSource::unknown, Profile::bySource, -1};
      cpuAndroidReport(in, androidCpuSelection(in), false);
    }
    return;
  }
  const uint64_t now = nowNs();
  const uint64_t nowMs = now / 1000000ull;
  const bool critical = gArgs.level >= 2 && policy_.state() == State::critical;
  gStallStages.mark(stall::Stage::pause, mach_absolute_time());
  cpuPauseScheduler(now);
  gStallStages.mark(stall::Stage::inputs, mach_absolute_time());
  // Confirmed shutdown needs only the minimum CPU requests. Skip ordinary SCMI traffic before the halt.
  if (critical && gArgs.shutdown) {
    gPerfMax.permit(PerfMaxLease::guarded, false);
    cpuBus::allow(false);
    for (unsigned d = 0; d < kDomains; ++d) {
      if (!domainOk_[d] || !domain_[d].canSet) continue;
      if (governor_[d].mode() < CpuMode::fixed && !boostRestore_[d] && (!boostEndNs_ || boostEnded_[d])) continue;
      governor_[d].thermal({false, 0, 0, true}, nowMs);
      cpuApply(d, 0, now, 0);
    }
    return;
  }
  [&]() __attribute__((noinline)) {
    const uint32_t perfNow = gArgs.cpufreq == 3 ? __atomic_load_n(&gPerf, __ATOMIC_ACQUIRE) : 0;
    const bool perfMode = perfNow != 0, beyond = perfNow == 2;
    const bool fullBefore = perfMode && __atomic_load_n(&gFullopp, __ATOMIC_ACQUIRE);
    const bool waltNow = perfMode && __atomic_load_n(&gWalt, __ATOMIC_ACQUIRE);
    auto &config = cpuPolicy_;
    config.busy[0] = config.busy[1] = -1;
    const bool socRead = cpuSample(m, now, fullBefore, loadTick, sensorsDue, config.busy);
    const Profile profile = Profile(__atomic_load_n(&profile_, __ATOMIC_ACQUIRE));
    AndroidCpuInput in{
      gArgs.androidArmed, gArgs.androidArmed && __atomic_load_n(&gAndroidRequested, __ATOMIC_ACQUIRE) == 1,
      androidDomains_ && domainOk_[0] && domainOk_[1], false,
      boostEndNs_ && !(boostEnded_[0] && boostEnded_[1]), false, power_, profile, androidLpm_,
    };
    // Selection's High Power verdict depends on the measured source and profile.
    // Android admission additionally uses both junction samples below.
    const bool highNow = androidCpuSelection(in, perfMode).highPower;
    if (perfMode) cpuSampleSkin();
    // the power states (Perf.h PowerState): the MEASURED source (power_), not the profile's power. Once a second (in every perf policy:
    // the GPU side reads the same verdict) PianoPower's PianoCharge, fresh within 10 s of its UptimeMs: the charger's capability (the
    // 5 W sanity minimum) and the battery's net current = the valid gauges' Pack0MA + Pack1MA (+ charging; their sample at most 5 s
    // old: fresher than IOPMPowerSource's InstantAmperage, which PianoPower republishes from the same gauges per battery update),
    // through the battery-balance latch (Perf.h BalanceGate) with the state of charge
    const auto battery = cpuTickBattery(perfMode, now);
    const bool inputStrong = battery.inputStrong;
    const bool batteryStrict = battery.batteryStrict;
    const perf::BatteryHeat battHeat = battery.battHeat;
    const unsigned packRung = battery.packRung;
    const perf::PowerState pstate = perf::batteryDemoted(perf::powerState(power_ == PowerSource::external, power_ == PowerSource::battery,
                                                                          inputStrong, profile == Profile::saver, highNow, batteryStrict),
                                                         battHeat);
    const auto knobsNow = selectCpuKnobs(pstate);
    const bool fullNow = perfMode && knobsNow.fullopp;
    if (fullNow && (socRead || fullSeen_ != 1)) {
      // Column selection can enable full OPP after the regular sample was skipped.
      if (!socRead) {
        const Step at(stall::Stage::battery);
        IOService *source = gArgs.androidArmed ? androidPower_ : copyService("IOPMPowerSource");
        cpuSampleSoc(source, true);
        if (!gArgs.androidArmed) OSSafeReleaseNULL(source);
      }
      cpuUpdateSocLimit();
    }
    if (gArgs.androidArmed) in.valid = cpuTickAndroidValid(m, fullNow, knobsNow.hot, critical);
    const auto selection = androidCpuSelection(in, perfMode);
    // The stock-level policy (Perf.h, machdep.piano_cpufreq_perf): its power is PianoPolicy's profile whatever the source (Low Power
    // Mode = Power Saver = the battery caps, else Balanced = the power caps); mode 0 keeps the measured source as before 2026-11-22
    // (the v13.1x line never had a profile: piano-policy-profile=0).
    if (perfNow != perfSeen_) {
      if (perfSeen_ != 9) ++perfChanges_;
      perfSeen_ = perfNow;
      note("[%us] cpufreq: perf policy %u (%s), tick %u ms", upS(), perfNow,
           perfNow == 2 ? "beyond stock: profile caps, no skin table, onset burst to the burst maximum"
           : perfNow ? "stock-level: profile caps, skin steps, onset burst" : "before 2026-11-22: source caps, hard caps", curTickMs());
    }
    if (gArgs.cpufreq == 3 && (uint32_t(fullNow) != fullSeen_ || uint32_t(waltNow) != waltSeen_)) {
      fullSeen_ = fullNow;
      waltSeen_ = waltNow;
      note("[%us] fullopp: %s, walt %s%s", upS(), fullNow ? "on (the whole OPP table)" : "off",
           waltNow ? "on" : "off", perfMode ? "" : " (both need perf policy >= 1)");
    }
    const perf::Scene scene = perf::sceneFor(fullNow && highNow);
    // The hardware safety envelope uses the same skin policy and battery guard.
    const bool envOn = perfMode && gArgs.skin && __atomic_load_n(&gSkinPolicy, __ATOMIC_ACQUIRE) == 1;
    const int32_t boostLimitMilli = envOn ? perf::kEnvelopeBoostLimitMilli
                                    : fullNow ? perf::sceneTable(scene).boostLimitMilli : int32_t(gArgs.skinLimitC) * 1000;
    const PowerSource power = selection.power;
    const uint64_t launchNs = __atomic_load_n(&gLaunchNs, __ATOMIC_ACQUIRE), inputNs = __atomic_load_n(&gInputNs, __ATOMIC_ACQUIRE);
    const bool clampNow = fullNow && knobsNow.launchClamp;
    cpuUpdateSkin(perfMode, fullNow, envOn, clampNow, scene);
    const bool latchHolds = clampNow && boostLatch_.latched();
    const uint32_t acFloorMhz = perfMode ? __atomic_load_n(&gAcFloorMhz, __ATOMIC_ACQUIRE) : 0u;
    const uint32_t lpmCapMhz = perfMode ? __atomic_load_n(&gLpmCapMhz, __ATOMIC_ACQUIRE) : 0u;
    config.now = now;
    config.hotC = knobsNow.hot;
    config.tickMs = perfMode ? knobsNow.tickMs : gArgs.tickMs;
    config.schedutil = knobsNow.schedutil;
    config.profile = profile;
    config.pstate = pstate;
    cpuUpdateGpuFloor(nowMs, pstate);
    config.battHeat = battHeat;
    config.acFloorMhz = acFloorMhz;
    config.lpmCapMhz = lpmCapMhz;
    config.perfMode = perfMode;
    config.highNow = highNow;
    cpuPowerReport(config, batteryStrict, packRung);
    const perf::Skin &boostSkin = envOn ? envelopeSkin_ : skin_;
    const bool boostsCool = perfMode && __atomic_load_n(&gBoost, __ATOMIC_ACQUIRE) &&
        boostSkin.valid && !perf::skinHoldsBoosts(clampNow, boostLatch_.latched(), boostSkin.milliC, boostLimitMilli) &&
        !perf::batteryHoldsBoosts(battHeat);
    gVideoFloor.permit(boostsCool && pstate != perf::PowerState::lowPower && pstate != perf::PowerState::batteryLow);
    const bool boostsAllowed = boostsCool && power == PowerSource::external;
    gStorageFloor.permit(boostsAllowed);
    __atomic_store_n(&gInputFastAllowed, boostsAllowed ? 1u : 0u, __ATOMIC_RELEASE);
    if (!boostsAllowed) clearInputBoost();
    const perf::BoostKind bk = boostsAllowed ? perf::boostAt(nowNs(), launchNs, gArgs.launchMs, inputNs, gArgs.inputMs) : perf::BoostKind::none;
    androidActive_ = selection.enabled;
    config.launchNs = launchNs;
    config.power = power;
    config.scene = scene;
    config.bk = bk;
    config.boostLimitMilli = boostLimitMilli;
    config.beyond = beyond;
    config.fullNow = fullNow;
    config.envOn = envOn;
    config.clampNow = clampNow;
    config.latchHolds = latchHolds;
    config.loadTick = loadTick;
    cpuControl(m, config, in, selection, {inputNs, loadWindowNs, knobsNow.revision, slow, sensorsDue, critical, waltNow});
  }();
}

[[clang::noinline]] void PianoThermal::cpuUpdatePerfMax(CpuDomainPolicy &config, uint64_t nowMs, const CpuControlInputs &inputs)
{
  const bool settable = domainOk_[0] && domainOk_[1] && domain_[0].canSet && domain_[1].canSet;
  gPerfMax.updateGuard(settable, inputs.critical, batteryGuard_.level() == perf::BatteryHeat::critical,
                       config.thermal[0], config.thermal[1]);
  {
    const Step at(stall::Stage::knobs);
    pianoknobctl::Lock lock(gCpuKnobLock);
    // A pending table lease needs junction inputs from the same knob revision.
    if (gPerfMaxTablePending && inputs.knobRevision == gCpuKnobRevision &&
        gPerfMax.set(gCpuKnobs.effective(knobs::perfMax), nowMs)) gPerfMaxTablePending = false;
    config.perfMax = gPerfMax.active(nowMs);
  }
  maxOptions_.bits = __atomic_load_n(&gPerfMaxOptions, __ATOMIC_ACQUIRE);
}

// Both clusters have been sampled. Resolve both junction ceilings before either request can use schedutil or a pin.
[[clang::noinline]] void PianoThermal::cpuThermalLimits(CpuDomainPolicy &config, const CpuControlInputs &inputs)
{
  const uint64_t nowMs = config.now / 1000000ull;
  const bool proportional = __atomic_load_n(&gPropJunction, __ATOMIC_ACQUIRE) != 0;
  bool due[kDomains] = {};
  for (unsigned d = 0; d < kDomains; ++d) {
    if (!domainOk_[d]) continue;
    Governor &g = governor_[d];
    config.bootStep[d] = domain_[d].canSet
        ? boostStep(nowMs, boostEndNs_ / 1000000ull, boostEnded_[d], boostClockReset_ || boostBackoff_.ended)
        : BoostStep::none;
    config.limitBefore[d] = g.limit();
    g.setRiseMs(config.fullNow ? gArgs.fullRiseMs : gArgs.riseMs);
    g.setProportionalJunction(proportional);
    // A lower trip can require a step even between TSENS sweeps.
    const bool overNewTrip = config.junctionTightened && config.thermal[d].hotExcessDeci >= 0;
    due[d] = (inputs.sensorsDue || inputs.critical || overNewTrip) &&
        (g.mode() >= CpuMode::fixed || config.bootStep[d] != BoostStep::none || boostRestore_[d]);
  }
  Governor::thermalPair(governor_, config.thermal, due, nowMs);
}

[[clang::noinline]] PianoThermal::CpuRequest PianoThermal::cpuPlanDomain(unsigned d, const CpuDomainPolicy &config,
                                                                        const CpuControlInputs &inputs)
{
  const uint64_t now = config.now, nowMs = now / 1000000ull;
  const auto power = config.power;
  const auto &thermal = config.thermal;
  const int32_t maxCoreBusy = config.busy[d];
  const bool loadTick = config.loadTick, perfMax = config.perfMax, perfMode = config.perfMode;
  Governor &g = governor_[d];
  // piano-cpufreq-boost: the sustained level (the thermal limit and the boost's own sticky thermal cap on top, in every mode)
  // until its end — its seconds, or the back-off's heat end, whichever is first — then once the mode's own
  const BoostStep step = config.bootStep[d];
  const unsigned limitBefore = config.limitBefore[d];
  publishJunction(d, g);
  if (step != BoostStep::none) {
    if (step == BoostStep::boost) {
      const unsigned level = g.boostLevel(capKhz(gArgs.boostCap), boostCapLevel_[d]);
      return {level, level, true, true};
    }
    boostEnded_[d] = true;
    g.setLevel(set_[d]);
    if (g.mode() == CpuMode::report) {
      boostRestore_[d] = true;
      note("[%us] cpufreq: domain %u: boot boost over, restoring the boot level as the thermal limit allows", upS(), d);
    } else if (boostClockReset_) {
      note("[%us] cpufreq: domain %u: boot boost ended after a clock reset", upS(), d);
    } else if (now >= boostEndNs_) {
      note("[%us] cpufreq: domain %u: boot boost over at %u s of uptime: %s from %u MHz", upS(), d, gArgs.boostS,
           g.mode() == CpuMode::fixed ? "the fixed level" : "the governor", domain_[d].levels[set_[d]].khz / 1000);
    } else {
      note("[%us] cpufreq: domain %u: boot boost over at %u.%u C (the thermal back-off): %s from %u MHz", upS(), d,
           uint32_t(boostBackoff_.endedDeci) / 10, uint32_t(boostBackoff_.endedDeci) % 10,
           g.mode() == CpuMode::fixed ? "the fixed level" : "the governor", domain_[d].levels[set_[d]].khz / 1000);
    }
  }
  if (g.mode() == CpuMode::report) {
    if (!boostRestore_[d]) return {};
    const unsigned level = g.boostRestoreLevel(unsigned(boot_[d]));
    return {level, level, true, false};
  }
  // a cut: the slowest level from the ladder, or from the loop on a lost reading or the critical point (not its clamp OPP)
  if (g.limit() < limitBefore && g.limit() == 0 && (!g.proportionalJunction() || !thermal[d].valid || thermal[d].cut))
    ++cuts_[d];
  if (g.limit() < g.count() - 1u) ++limitedPolls_[d];
  if (maxCoreBusy >= 0) {
    busySum_[d] += uint32_t(maxCoreBusy);
    ++busyTicks_[d];
    if (uint32_t(maxCoreBusy) > busyMax_[d]) busyMax_[d] = uint32_t(maxCoreBusy);
  }
  if (g.mode() == CpuMode::govern)
    cpuConfigureDomain(d, config);
  // the WALT-like demand (Perf.h WaltCore): each core's window work at the level it ran at, its history kept in every perf mode so
  // switching it on starts from a fresh history; used for the decision only with machdep.piano_cpufreq_walt
  uint32_t demand = 0, totalBusy = 0;
  if (perfMode && loadTick && maxCoreBusy >= 0 && g.mode() == CpuMode::govern) {
    const uint32_t khzNow = g.khz(set_[d]);
    const bool clusterIdle = maxCoreBusy == 0;
    for (unsigned i = 0; i < gCpuCount; ++i) {
      if (gCpus[i].domain != d || gCpus[i].busy < 0) continue;
      totalBusy += uint32_t(gCpus[i].busy);
      // The history is one of equal windows: only the polled governor has those. With load events the callbacks decide the level.
      const uint32_t work = perf::workKhz(uint32_t(gCpus[i].busy), khzNow);
      const uint32_t v = loadEvents_ ? work : gCpus[i].walt.push(work, clusterIdle);
      if (v > demand) demand = v;
    }
    gPd[d].demandKhz = demand;
  }
  if (adaptiveGovernor() && loadTick && maxCoreBusy < 0) g.resetLoadHistory();
  const uint64_t window = adaptiveGovernor() && perfMode ? inputs.loadWindowNs : 0;
  // Only relax the forced target. The ordinary down hold and all boost floors
  // apply under light load. A burst restores the ceiling on its first busy sample.
  const bool pin = perfMode ? maxOptions_.pin(d, perfMax, loadTick, maxCoreBusy, totalBusy, !baseLight_) : perfMax;
  if (!d) baseLight_ = perfMax && !pin;
  unsigned target = !pin && loadTick && maxCoreBusy >= 0 && g.mode() == CpuMode::govern
                  ? g.tick({uint32_t(maxCoreBusy), power, inputs.walt ? demand : 0u,
                            window, uint64_t(gArgs.perfDownMs) * 1000000ull})
                  : g.enforce(power, pin);
  const unsigned ceiling = g.ceiling(power);
  // Refresh even without a new switch, e.g. the last idle transition
  // landed in the firmware rate window. Pins retain their normal slow path.
  eventControl_[d] = sched_.registered && config.schedutil &&
      !perfMax && !sweepSeen_[d] && !inputs.critical && !retry_[d].uncertain();
  if (eventControl_[d]) {
    auto &ds = sched_.domains[d];
    bool topRung = false;
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      const schedutil::Policy policy{g.floorLevel(), ceiling, true};
      target = schedTarget(sched_, ds, policy, mach_absolute_time(), &topRung);
    });
    // The saturation curve (Schedutil.h) is inside schedTarget, the same in the callbacks: no separate poll snap any more.
    if (topRung && target == ceiling) __atomic_fetch_add(&gSaturatedSnaps, 1ull, __ATOMIC_RELAXED);
    g.setLevel(target);
  } else if (g.mode() == CpuMode::govern) {   // without the callbacks' demand: the same floor (CpuHoldLease.h), never in the Governor's own
    const unsigned hold = cpuHoldLevel(domain_[d], mach_absolute_time());
    if (target < hold && target < ceiling) g.setLevel(target = hold < ceiling ? hold : ceiling);
  }
  gPd[d].ceilKhz = g.khz(ceiling);
  gPd[d].perfKhz = g.perfKhz();
  gPd[d].limitKhz = g.khz(g.limit());
  gPd[d].hotDeci = thermal[d].valid ? thermal[d].hottestDeci : -9999;
  __atomic_store_n(&gPd[d].ladDn, g.ladderDown(), __ATOMIC_RELAXED);
  __atomic_store_n(&gPd[d].ladUp, g.ladderUp(), __ATOMIC_RELAXED);
  __atomic_store_n(&gPd[d].ladClr, g.ladderClears(), __ATOMIC_RELAXED);
  __atomic_store_n(&gPd[d].ladTrip, g.ladderTripped() ? 1u : 0u, __ATOMIC_RELAXED);
  gPd[d].step = config.envOn ? envCaps_[d].step() : skinCaps_[d].step(config.scene);
  gPd[d].bursts = burst_[d].windows();
  gPd[d].burstMs = burst_[d].openMs(nowMs);
  return {target, ceiling, true, false};
}

// Called after both clusters' safety cuts. The request already includes the
// governor's power, battery, skin, junction and hard caps.
[[clang::noinline]] void PianoThermal::cpuWiden(unsigned d, const CpuRequest &req, const CpuDomainPolicy &config)
{
  const auto &t = config.thermal[d];
  if (governor_[d].mode() != CpuMode::govern || req.bootBoost || retry_[d].uncertain() ||
      !t.valid || t.cut || t.hotExcessDeci >= 0 || config.battHeat >= perf::BatteryHeat::hot) return;
  const Step at(stall::Stage::limits, int(d));
  if (!limits_[d].widen(channel_, domain_[d], d, req.target, req.ceiling)) return;
  cpuPublishLimits(d);
  note("cpufreq: domain %u ceiling %u MHz,%s", d, governor_[d].khz(req.ceiling) / 1000, gLimitLine[d]);
}

[[clang::noinline]] void PianoThermal::cpuControl(const Monitor &m, CpuDomainPolicy &config, const AndroidCpuInput &in,
                                                const AndroidCpuSelection &selection, const CpuControlInputs &inputs)
{
  const auto inputNs = inputs.inputNs;
  const bool slow = inputs.slow, critical = inputs.critical;
  const auto now = config.now;
  const uint64_t nowMs = now / 1000000ull;
  gStallStages.mark(stall::Stage::plan, mach_absolute_time());
  cpuJunctionInputs(m, config, critical);
  cpuUpdatePerfMax(config, nowMs, inputs);
  cpuThermalLimits(config, inputs);
  const auto power = config.power;
  const auto &thermal = config.thermal;
  const bool fullNow = config.fullNow, perfMax = config.perfMax;
  const auto battHeat = config.battHeat;
  const auto bk = config.bk;
  const auto launchNs = config.launchNs;
  CpuRequest requests[kDomains];
  for (unsigned d = 0; d < kDomains; ++d) {
    if (gArgs.androidArmed) governor_[d].selectAndroidCap(selection.enabled ? kAndroidNextKhz[d] : kAndroidBaseKhz[d]);
    if (domainOk_[d]) requests[d] = cpuPlanDomain(d, config, inputs);
  }
  const uint32_t unanswered = channel_.unanswered;
  // A ceiling request in either cluster precedes any ordinary transaction on the shared channel.
  bool unresolved = false;
  // After a message without an answer the FastChannels of both come before that: the firmware may have taken a lost request for a
  // faster level since, and the next one may keep the pass waiting again.
  for (unsigned d = 0; d < kDomains && channel_.lastError; ++d)
    if (requests[d].apply && retry_[d].exceedsCeiling(readback_[d].controlLevel(set_[d]), requests[d].ceiling)) cpuLower(d, requests[d].target);
  for (unsigned d = 0; d < kDomains; ++d) {
    if (!requests[d].apply || !retry_[d].exceedsCeiling(readback_[d].controlLevel(set_[d]), requests[d].ceiling)) continue;
    cpuApply(d, requests[d].target, now, requests[d].ceiling);
    requests[d].apply = false;
    unresolved |= retry_[d].exceedsCeiling(readback_[d].controlLevel(set_[d]), requests[d].ceiling);
  }
  for (unsigned d = 0; d < kDomains; ++d) {
    if (!requests[d].apply) continue;
    if (unresolved) governor_[d].setLevel(readback_[d].controlLevel(set_[d]));
    else {
      const auto &req = requests[d];
      if (!critical && limits_[d].inherited) cpuWiden(d, req, config);
      cpuApply(d, req.target, now, req.ceiling);
    }
  }
  // A readback can discover a new ceiling violation. Correct it before the CPU bus vote.
  if ((fullNow || gArgs.sweep) && !in.boost && !critical) {
    // A pass waits once for a mailbox that gives no answer. The next check asks again: a lost GET must not end the checks for good.
    for (unsigned d = 0; d < kDomains && !unresolved; ++d) {
      if (channel_.unanswered != unanswered) break;
      unresolved = cpuReadback(d, now, power, requests[d].target);
    }
    if (!unresolved && !channel_.lastError) cpuRefreshLimits(now);
  }
  gStallStages.mark(stall::Stage::resume, mach_absolute_time());
  __atomic_store_n(&gScmiMessages, channel_.messages, __ATOMIC_RELAXED);
  __atomic_store_n(&gScmiFailed, channel_.failures, __ATOMIC_RELAXED);
  __atomic_store_n(&gScmiUnanswered, channel_.unanswered, __ATOMIC_RELAXED);
  __atomic_store_n(&gScmiLastFailed, uint32_t(channel_.failedMessage), __ATOMIC_RELAXED);
  __atomic_store_n(&gScmiLastStatus, channel_.failedStatus, __ATOMIC_RELAXED);
  cpuResumeScheduler(unresolved, in.boost);
  gStallStages.mark(stall::Stage::work, mach_absolute_time());
  // What this pass did to the clocks, by the mailbox too, and whether they may ask the memory for more.
  cpuBus::allow(cpuicc::voteAllowed(critical, unresolved, battHeat >= perf::BatteryHeat::hot, thermal[0].valid, thermal[1].valid,
                                    thermal[0].cut, thermal[1].cut, domainOk_[0], domainOk_[1]));
  cpuBus::need();
  for (unsigned d = 0; d < kDomains; ++d) {
    if (!domainOk_[d]) continue;
    auto &stats = maxStats_[d];
    auto &pd = gPd[d];
    const auto &g = governor_[d];
    const unsigned requested = readback_[d].requested();
    stats.tick(nowMs, perfMax, requested == g.count() - 1u, g.limit() < g.count() - 1u, !d && baseLight_);
    __atomic_store_n(&pd.requestedKhz, g.khz(requested), __ATOMIC_RELAXED);
    __atomic_store_n(&pd.maxMs, stats.elapsedMs(), __ATOMIC_RELAXED);
    __atomic_store_n(&pd.maxTopMs, stats.topMs(), __ATOMIC_RELAXED);
    __atomic_store_n(&pd.maxLimitedMs, stats.limitedMs(), __ATOMIC_RELAXED);
    __atomic_store_n(&pd.maxLightMs, stats.lightMs(), __ATOMIC_RELAXED);
    if (requests[d].bootBoost) {
      if (!boostNoted_[d] && set_[d] == requests[d].target) {
        boostNoted_[d] = true;
        note("[%us] cpufreq: domain %u: boot boost at %u MHz (uptime %llu ms)", upS(), d, domain_[d].levels[set_[d]].khz / 1000,
             (unsigned long long)nowMs);
      }
    } else if (boostRestore_[d]) {
      if (set_[d] == unsigned(boot_[d]) && requests[d].target == set_[d] && !retry_[d].uncertain()) boostRestore_[d] = false;
    } else if (!critical && !unresolved && slow && governor_[d].mode() == CpuMode::report) {
      int idx = -1;
      const Step at(stall::Stage::readback, int(d));
      if (!scmi::levelGet(channel_, domain_[d], d, idx) && idx >= 0 && unsigned(idx) != set_[d])
        cpuRecordLevel(d, unsigned(idx), now);
    }
  }
  // boost bookkeeping and the GPU's side (PianoA830 "piano-gpu-boost": a launch once per exec, input at most every 250 ms only when
  // piano-cpufreq-gpu-input-mhz is given: the input kexts already ask PianoA830 themselves on gpu/boost342)
  {
    const bool any = !unresolved && (boostOn_[0] || boostOn_[1]);
    const perf::BoostKind applied = any ? bk : perf::BoostKind::none;
    if (applied != perf::BoostKind::none && applied != boostKind_) ++gBoostStarts[unsigned(applied)];
    if (boostTickNs_ && now > boostTickNs_ && boostKind_ != perf::BoostKind::none) {
      boostNs_[unsigned(boostKind_)] += now - boostTickNs_;
      gBoostMs[unsigned(boostKind_)] = boostNs_[unsigned(boostKind_)] / 1000000ull;
    }
    boostTickNs_ = now;
    boostKind_ = applied;
    if (applied == perf::BoostKind::launch && launchNs != gpuLaunchSeen_ && gArgs.gpuLaunchMhz) {
      gpuLaunchSeen_ = launchNs;
      gpuBoost(gArgs.gpuLaunchMhz, launchNs, gArgs.launchMs, 1, gArgs.gpuLaunchCapMhz);
    } else if (applied == perf::BoostKind::input && gArgs.gpuInputMhz &&
               (now < gpuInputAt_ || now - gpuInputAt_ >= 250000000ull)) {
      gpuInputAt_ = now;
      gpuBoost(gArgs.gpuInputMhz, inputNs, gArgs.inputMs, 2);
    }
    // No cancel: PianoA830's ceilings (Power Saver's 342 MHz slot, its thermal guard) always win over a boost floor, and its
    // param1 0 means "the input boost", not "stop" (gpu/boost342's PianoGpuBoost.h).
  }
  if (gArgs.androidArmed && !in.boost) {
    for (unsigned d = 0; d < kDomains; ++d)
      androidActive_ |= boot_[d] >= 0 && governor_[d].khz(set_[d]) > kAndroidBaseKhz[d];
  }
  if (gArgs.androidArmed && !critical && !unresolved) cpuAndroidReport(in, selection, slow);
}

[[clang::noinline]] void PianoThermal::cpuConfigureDomain(unsigned d, const CpuDomainPolicy &config)
{
  const auto &[now, launchNs, power, profile, pstate, scene, bk, battHeat, hotC, tickMs, acFloorMhz, lpmCapMhz, boostLimitMilli,
               perfMode, beyond, fullNow, highNow, envOn, clampNow, latchHolds, perfMax, loadTick, junctionTightened, schedutilOn, busy, thermal,
               limitBefore, bootStep] = config;
  const uint64_t nowMs = now / 1000000ull;
  const uint32_t policyTick = pianodark::cpuTickMs(tickMs, cpuDark(), !responsiveCpuLoad(profile, perfMax));
  Governor &g = governor_[d];
  // the GPU-active floor (GpuActiveFloor.h, 2026-12-16): the pad2 session's sweep levels as a request under every ceiling
  // (Governor::enforce clamps a boost floor to the ceiling, so the thermal limit, the skin steps and the hard caps win)
  // and closes on the silicon gate (GpuFloorHeatGate: off at gate-end, again below gate-open)
  const bool gpuFloorCool = gpuFloorHeat_[d].allow(thermal[d].valid, thermal[d].hottestDeci, int32_t(gArgs.gateOpenC) * 10,
                                                   int32_t(gArgs.gateEndC) * 10);
  if (d < 2) {
    __atomic_store_n(&gGpuFloorHot[d], gpuFloorCool ? 0u : 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuFloorHeatCloses[d], gpuFloorHeat_[d].closes(), __ATOMIC_RELEASE);
  }
  const uint32_t gpuFloorMhz = perf::gpuFloorRequestMhz(__atomic_load_n(&gGpuFloorOn, __ATOMIC_ACQUIRE) != 0, gpuFloorCool,
                                                        __atomic_load_n(&gGpuFloorMhz, __ATOMIC_ACQUIRE), kGpuFloorMhz[d]);
  const uint32_t gpuFloorKhz = gpuFloorMhz ? g.khz(g.fastestAtMost(capKhz(gpuFloorMhz))) : 0;
  const perf::Skin &boostSkin = envOn ? envelopeSkin_ : skin_;
  const bool saver = perfMode && profile == Profile::saver;
  g.setBatteryKhz(saver ? gArgs.saverKhz[d] : capKhz(gArgs.bat[d]));
  const uint32_t guardP = lpmCapMhz == gArgs.lpmCap ? gArgs.guardP : lpmCapMhz;
  const bool strict = pstate == perf::PowerState::batteryLow;
  const uint32_t powerCap = capKhz(perf::lowPowerCapMhz(d, strict ? guardP : lpmCapMhz,
      strict ? gArgs.guardE : gArgs.lpmCap0, pstate, gArgs.bat[1], gArgs.bat[0]));
  g.setHispeedKhz(effectiveHispeedKhz(d, profile == Profile::performance && fullNow));
  // The silicon gate of bursts and boosts (perf-cpu1: a burst from the skin cap straight to 4089.6 MHz on a zone already at
  // 78-87 C read 101.9 C one poll later): none opens while the cluster's hottest cpu zone is at piano-cpufreq-gate-open (75 C)
  // or its thermal limit holds, an open one ends at piano-cpufreq-gate-end (85 C).
  const int32_t hottest = thermal[d].valid ? thermal[d].hottestDeci : 9999;
  const bool gateOpen = boostOn_[d] || burst_[d].open();
  // the full table: Android has no temperature gate on its boosts, only the thermal limit (the first term) holds them; with the
  // launch clamp (Perf.h fullBoost, 2026-11-29) not the launch pin, which the Governor keeps under the thermal limit instead
  const bool gateOk = g.limit() >= g.count() - 1u &&
      ((fullNow && !gArgs.fullGate) ||
       (hottest < int32_t(gateOpen ? gArgs.gateEndC : gArgs.gateOpenC) * 10 &&
        (gateOpen || !hotSeenNs_[d] || (now >= hotSeenNs_[d] &&
         now - hotSeenNs_[d] >= uint64_t(gArgs.gateQuietMs) * 1000000ull))));
  const uint32_t sweepMhz = gArgs.sweep ? __atomic_load_n(&gSweepMhz[d], __ATOMIC_ACQUIRE) : 0;
  if (sweepMhz != sweepSeen_[d]) {
    sweepSeen_[d] = sweepMhz;
    note("[%us] sweep: cluster %u %s%u MHz", upS(), d, sweepMhz ? "pinned at " : "free (", sweepMhz ? g.khz(g.fastestAtMost(capKhz(sweepMhz))) / 1000 : 0u);
  }
  gPd[d].sweepKhz = 0;
  bool pinLimited = false, pinRefused = false;   // the launch clamp's telemetry (Perf.h PinStats; the full table only)
  if (sweepMhz) {
    // TEST (piano-cpufreq-sweep): floor = ceiling = the level, over sustained unless refused this boot; no scene, burst or boost;
    // the power caps, the hard caps and the thermal limit (95 C) stay on top (Governor::ceilingFor)
    const uint32_t pin = g.khz(g.fastestAtMost(capKhz(sweepMhz)));
    burst_[d].cancel(nowMs);
    boostOn_[d] = false;
    g.setBoostFloor(pin);
    g.setDownTicks(perf::downTicksFor(gArgs.perfDownMs, policyTick));
    const perf::RuntimeCap rc = perf::sweepCap(pin, g.khz(g.sustained()), gAboveRefused[d]);
    g.setRuntimeCaps(false, 0, rc.khz, rc.above);
    gPd[d].sweepKhz = pin;
  } else if (perfMode && fullNow) {
    // the full table (Perf.h fullopp): the scene's step cap (normal / nolimits by Energy Mode; none below its first trigger =
    // the table's top), the battery limit on top, the onset burst and the launch pin as in policy 1, over sustained allowed
    const uint32_t stepKhz = envOn ? envCaps_[d].khz() : skinCaps_[d].khz(scene);   // Envelope.h: the curve instead of the scene
    gPd[d].sceneKhz = stepKhz;
    const uint32_t topKhz = capKhz(gArgs.hpmTop[d]);
    const uint32_t capNow = perf::fullCapKhz(stepKhz ? stepKhz : topKhz, socLimit_.khz(d));
    const uint32_t burstKhz = capKhz(gArgs.burst[d]);
    const bool burstAllowed = power == PowerSource::external && gateOk && !highNow && !socLimit_.level() &&
        !latchHolds && !perf::batteryHoldsBoosts(battHeat);
    const perf::BurstConfig bc{burstKhz, gArgs.burstMs, gArgs.burstGapMs, boostLimitMilli};
    burst_[d].tick(bc, nowMs, g.rawWant() > g.ceilingFor(power, capNow),
                   burstAllowed, boostSkin.valid, boostSkin.milliC, loadTick && busy[d] >= 0);
    // the boost (Perf.h fullBoost): with the launch clamp the launch pin needs no silicon gate (the Governor keeps floor and
    // ceiling under the thermal limit); the input boost and, with piano-cpufreq-fullopp-gate=1, the pin keep the gate
    const perf::FullBoost fb = perf::fullBoost({bk, gateOk, clampNow, gArgs.fullGate != 0, socLimit_.level() != 0,
                                                envOn || skinCaps_[d].allowsBoost(scene), gArgs.launchMhz[d], gArgs.inputMhz[d]});
    const uint32_t boostFloor = fb.floorKhz, boostCap = capKhz(fb.capMhz);
    pinLimited = boostCap && g.limit() < g.fastestAtMost(boostCap);
    pinRefused = bk == perf::BoostKind::launch && fb.gateRefused;
    boostOn_[d] = boostFloor != 0;
    // the floor's High Power leg under the battery guard (Envelope.h gpuPowerStateGuarded): warm and above the ac-weak floor stays off
    const uint32_t floorKhz =
        perf::perfFloorKhz(d, acFloorMhz, gArgs.acFloor0, pstate, highNow && battHeat == perf::BatteryHeat::normal, gArgs.acFloorAuto,
                           releaseCpuFloor());
    uint32_t wantFloor = boostFloor > floorKhz ? boostFloor : floorKhz;
    if (gpuFloorKhz > wantFloor) wantFloor = gpuFloorKhz;
    g.setBoostFloor(wantFloor);
    g.setDownTicks(perf::downTicksFor(gArgs.perfDownMs, policyTick));
    // the Low Power cap last: nothing (a pin, a burst) lifts the ceiling over it
    const perf::RuntimeCap rc = perf::fullOppCap(capNow, burst_[d].open(), burstKhz, boostCap,
        powerCap, gAboveRefused[d]);
    g.setRuntimeCaps(false, 0, rc.khz, rc.above);
  } else if (perfMode) {
    const bool high = highNow;
    const uint32_t skinKhz = envOn ? envCaps_[d].khz() : !beyond && !high ? skinCaps_[d].khz(perf::Scene::normal) : 0;
    gPd[d].sceneKhz = skinKhz;
    const uint32_t burstKhz = capKhz(beyond ? gArgs.burstMax[d] : gArgs.burst[d]);
    const bool burstAllowed = power == PowerSource::external && gateOk && !high;
    const perf::BurstConfig bc{burstKhz, gArgs.burstMs, gArgs.burstGapMs, boostLimitMilli};
    burst_[d].tick(bc, nowMs, g.rawWant() > g.ceilingFor(power, skinKhz),
                   burstAllowed, boostSkin.valid, boostSkin.milliC, loadTick && busy[d] >= 0);
    // the boost: a floor (launch: floor and ceiling, the stock min = max pin) under the thermal limit
    uint32_t boostFloor = 0, boostCap = 0;
    if (bk != perf::BoostKind::none && gateOk) {
      const uint32_t mhz = bk == perf::BoostKind::launch ? gArgs.launchMhz[d] : gArgs.inputMhz[d];
      boostFloor = mhz * 1000u;
      if (bk == perf::BoostKind::launch) boostCap = capKhz(mhz);
    }
    boostOn_[d] = boostFloor != 0;
    // the floor's High Power leg under the battery guard (Envelope.h gpuPowerStateGuarded): warm and above the ac-weak floor stays off
    const uint32_t floorKhz =
        perf::perfFloorKhz(d, acFloorMhz, gArgs.acFloor0, pstate, high && battHeat == perf::BatteryHeat::normal, gArgs.acFloorAuto,
                           releaseCpuFloor());
    uint32_t wantFloor = boostFloor > floorKhz ? boostFloor : floorKhz;
    if (gpuFloorKhz > wantFloor) wantFloor = gpuFloorKhz;
    g.setBoostFloor(wantFloor);
    g.setDownTicks(perf::downTicksFor(gArgs.perfDownMs, policyTick));
    // High Power: the top level as the cap, over sustained unless refused this boot; beyond (no skin table): the sustained
    // ceiling, the burst over it while open (unless the firmware refused that); the thermal limit on top; Low Power last
    const perf::HighPowerCap hp = perf::highPowerCap(capKhz(gArgs.hpmTop[d]), gAboveRefused[d]);
    const perf::RuntimeCap rc = perf::policyCap(high, beyond, hp, skinKhz, burst_[d].open(), burstKhz, boostCap,
        powerCap, gAboveRefused[d]);
    g.setRuntimeCaps(false, 0, rc.khz, rc.above);
  } else {
    burst_[d].cancel(nowMs);
    boostOn_[d] = false;
    g.setBoostFloor(0);
    g.setDownTicks(3);
    g.setRuntimeCaps(true, capKhz(gArgs.legacyCap[d]), 0);
  }
  if (perfMode && gArgs.skin && !skin_.valid)
    g.setRuntimeCaps(false, 0, perf::fullCapKhz(g.perfKhz(), perf::skinFaultCap(d)));
  // the hardware safety envelope (Envelope.h), last: at the skin ceiling (or a fault) nothing lifts the cluster above the rung;
  // the battery guard's cap from hot up (both are at or under the sustained level)
  if (envOn && envCaps_[d].atCeiling())
    g.setRuntimeCaps(false, 0, perf::fullCapKhz(g.perfKhz(), envCaps_[d].khz()));
  if (battHeat >= perf::BatteryHeat::hot)
    g.setRuntimeCaps(false, 0, perf::fullCapKhz(g.perfKhz(), capKhz(perf::batteryCapMhz(d, battHeat, guardP, gArgs.guardE,
                                                                                        gArgs.bat[1], gArgs.bat[0]))));
  // Maximum requests obey every skin rung, including the approach rungs where a normal burst can briefly lift the cap.
  if (perfMax && envOn) g.clampPerfKhz(envCaps_[d].khz());
  // On a measured battery (owner 12-20; every Energy Mode), last over every branch above (sweep, full table, policy 1/2), the
  // burst and the launch pin: at most the firmware's sustained level (Prime 4089.6), never 4204.8 / 4320; lower scene / Low Power
  // caps stay. Both scheduler paths follow demand up to this ceiling. The 16 ms saturation rung is a floor only.
  perf::applyOnBatteryCap(g, power_ == PowerSource::battery);
  // storage's floor (StorageVote.h): the input boost's level through the input boost's gates, both branches above
  const bool storageBoosts = gateOk && gArgs.inputMhz[d] &&
      (!fullNow || (!socLimit_.level() && (envOn || skinCaps_[d].allowsBoost(scene))));
  // Video frame feeding is bounded by the silicon gate and all policy ceilings.
  const bool videoCool = gateOk && gpuFloorCool && !socLimit_.level() && !saver && !strict;
  gVideoFloor.allow(d, videoCool ? g.fastestAtMost(2016000u) : 0u);
  gStorageFloor.allow(d, storageBoosts ? g.slowestAtLeast(gArgs.inputMhz[d] * 1000u) : 0u);
  pinStats_[d].tick(now, pinLimited, pinRefused, launchNs);
  gPd[d].pinLimitedMs = pinStats_[d].limitedMs();
  gPd[d].pinCancels = pinStats_[d].cancels();
}

// Both LEVEL_GETs and any corrective requests take priority. Optional limit
// reads follow their cadence and stop on an unsupported command or bad transport.
[[clang::noinline]] void PianoThermal::cpuRefreshLimits(uint64_t now)
{
  for (unsigned d = 0; d < kDomains && !channel_.lastError; ++d) {
    auto &limits = limits_[d];
    if (!domainOk_[d] || fwAtNs_[d] != now || limits.range.status == -1 || limits.range.status == -3 ||
        scmi::transportFailure(limits.range.status)) continue;
    const Step at(stall::Stage::limits, int(d));
    limits.refresh(channel_, domain_[d], d);
    cpuPublishLimits(d);
  }
}

[[clang::noinline]] bool PianoThermal::cpuReadback(unsigned d, uint64_t now, PowerSource power, unsigned target)
{
  Governor &g = governor_[d];
  if (!domainOk_[d] || g.mode() < CpuMode::fixed) return false;
  auto &sample = readback_[d];
  // The performance profile can select external caps even while running on battery.
  const bool confirm = maxOptions_.confirmPrime(cpuPolicy_.perfMax, power_, cpuDark()) &&
      !retry_[d].uncertain() && g.ceiling(power) == g.count() - 1u;
  const uint32_t period = sample.checkMs(fwCheckMs(), confirm, d, g.count() - 1u);
  if (now >= fwAtNs_[d] && now - fwAtNs_[d] < uint64_t(period) * 1000000ull) return false;
  fwAtNs_[d] = now;
  // The firmware's own level word stands in for the message only when it says what was asked for, and no ceiling is lowered: then
  // there is nothing to correct. Whatever leads to a request, and the end of a lost one, needs the message's answer; one check in
  // 16 asks both. So a wrong or old word can hide a slower clock for a while, but never raise one, nor hide one over a limit.
  int idx = -1, word = -1;
  auto &fc = gPd[d];
  {
    const Step at(stall::Stage::readback, int(d));
    const bool have = scmi::fastLevelGet(fcGet_[d], domain_[d], word);
    if (have && unsigned(word) == sample.requested() && g.ceiling(power) == g.count() - 1u && !cpuPolicy_.perfMax &&
        !retry_[d].uncertain() && ++fc.fcChecks % 16) {
      idx = word;
    } else if (scmi::levelGet(channel_, domain_[d], d, idx) || idx < 0) {
      sample.missed();
      return false;
    } else if (have) {
      ++(word == idx ? fc.fcSame : fc.fcDiffers);
    }
  }
  const unsigned observed = unsigned(idx);
  auto &retry = retry_[d];
  const bool settledTransport = !retry.uncertain();
  retry.observed();
  auto &pd = gPd[d];
  pd.fwKhz = g.khz(observed);
  __atomic_store_n(&pd.fwAtMs, now / 1000000ull, __ATOMIC_RELAXED);
  if (sample.observed(observed, pd.fw, now, settledTransport) != ScmiReadback::Direction::match && pd.fw.mismatches <= 5)
    note("[%us] fullopp: domain %u: the firmware reports %u MHz, ours %u MHz (%u of %u checks differ)", upS(), d,
         pd.fwKhz / 1000, g.khz(sample.requested()) / 1000, pd.fw.mismatches, pd.fw.checks);
  if (observed != set_[d]) cpuRecordLevel(d, observed, now);
  const unsigned ceiling = g.ceiling(power);
  g.setLevel(sample.controlLevel(observed));
  if (retry.exceedsCeiling(sample.controlLevel(observed), ceiling)) {
    sample.missed();
    cpuApply(d, g.enforce(power), now, ceiling);
    return retry.exceedsCeiling(sample.controlLevel(set_[d]), ceiling);
  }
  // Recheck the lease after the blocking GET. Never turn a sampled shortfall
  // into periodic SETs for an adaptive, capped, sweep or superseded target.
  const unsigned top = g.count() - 1u;
  const bool periodic = (maxOptions_.bits & PerfMaxOptions::kRetryTop) && cpuPolicy_.perfMax &&
      target == top && g.limit() == top && ceiling == top && (d || !baseLight_) &&
      !sweepSeen_[d] && !gAboveRefused[d] && envelopeSkin_.valid && !cpuPolicy_.latchHolds &&
      perf::allowTopRetry(maxOptions_, gPerfMax.active(nowNs() / 1000000ull), power_, cpuPolicy_.pstate, cpuDark(),
                          junctionTrips_.coolRecovery, __atomic_load_n(&gBatteryGuardOn, __ATOMIC_ACQUIRE), cpuPolicy_.thermal[d]);
  if (sample.shouldReassert(observed, ceiling, now, settledTransport, periodic ? top : 0))
    cpuApply(d, sample.requested(), now, ceiling, true);
  return false;
}

[[clang::noinline]] void PianoThermal::cpuReportDomain(unsigned d, uint64_t spanNs,
                                                       PowerSource power, Profile profile)
{
  const scmi::Domain &dom = domain_[d];
  cpuTakeLevels(d);
  auto &line = logLine_;
  int at = snprintf(line, sizeof line, "[%us] cpufreq d%u %s: now %u MHz (boot %u MHz);", upS(), d, dom.name,
                    dom.levels[set_[d]].khz / 1000, dom.levels[boot_[d]].khz / 1000);
  // The window these residencies cover: the first one starts at the domain's init, before the thread's first report (whose
  // spanNs is a few ms: "1996 MHz 26718%", queue5 P5); later ones equal spanNs.
  uint64_t windowNs = 0;
  for (unsigned i = 0; i < dom.count; ++i) windowNs += residencyNs_[d][i];
  if (!windowNs) windowNs = spanNs;
  for (unsigned i = 0; i < dom.count && at < int(sizeof line) - 24; ++i) {
    const uint64_t pct = windowNs ? residencyNs_[d][i] * 100 / windowNs : 0;
    if (pct) at = catf(line, sizeof line, at, " %u MHz %llu%%", dom.levels[i].khz / 1000, (unsigned long long)pct);
    residencyNs_[d][i] = 0;
  }
  const Governor &g = governor_[d];
  if (at < int(sizeof line))
    at = catf(line, sizeof line, at, "; %u changes; busy avg %llu%% max %u%%; ceiling %u MHz (%s%s%s), thermal limit %u MHz (%llu "
             "limited polls, %u cuts)",
             changes_[d], (unsigned long long)(busyTicks_[d] ? busySum_[d] / busyTicks_[d] / 10 : 0), busyMax_[d] / 10,
             g.khz(g.ceiling(power)) / 1000, powerName(power_), profile == Profile::bySource ? "" : "; profile ",
             profile == Profile::bySource ? "" : profileName(profile), g.khz(g.limit()) / 1000, (unsigned long long)limitedPolls_[d],
             cuts_[d]);
  consoleLine(line);
  if (cpuPolicy_.perfMax) {
    const auto &stats = maxStats_[d];
    note("[%us] cpufreq delivery d%u: options=%u req_mhz=%u fw_check_ms=%u max_ms=%llu max_top_ms=%llu max_limited_ms=%llu max_light_ms=%llu",
         upS(), d, maxOptions_.bits, g.khz(readback_[d].requested()) / 1000, fwCheckMs(), stats.elapsedMs(), stats.topMs(),
         stats.limitedMs(), stats.lightMs());
  }
  if (hotMax_[d] > -1000)
    note("[%us] hot d%u: cpu zones at or above 90 / 95 / 105 C: %u / %u / %u readings, %llu / %llu / %llu ms; max %s C", upS(), d,
         hotN_[d][0], hotN_[d][1], hotN_[d][2], (unsigned long long)(hotNs_[d][0] / 1000000ull),
         (unsigned long long)(hotNs_[d][1] / 1000000ull), (unsigned long long)(hotNs_[d][2] / 1000000ull), Deci(hotMax_[d]).s);
  for (unsigned i = 0; i < 3; ++i) hotN_[d][i] = 0, hotNs_[d][i] = 0;
  hotMax_[d] = -1000;
  changes_[d] = 0;
  busySum_[d] = busyTicks_[d] = 0;
  busyMax_[d] = 0;
  limitedPolls_[d] = 0;
  cuts_[d] = 0;
}

void PianoThermal::cpuReport(uint64_t spanNs)
{
  if (!cpuOk_ && !channel_.messages) return;
  const Profile profile = Profile(__atomic_load_n(&profile_, __ATOMIC_ACQUIRE));
  const AndroidCpuInput in{gArgs.androidArmed, false, false, false, false, false, power_, profile, androidLpm_};
  const bool perfMode = gArgs.cpufreq == 3 && __atomic_load_n(&gPerf, __ATOMIC_ACQUIRE) != 0;
  const PowerSource power = androidCpuSelection(in, perfMode).power;
  for (unsigned d = 0; d < kDomains; ++d)
    if (boot_[d] >= 0) cpuReportDomain(d, spanNs, power, profile);
  note("[%us] scmi: %u messages, %u failed, %llu us each on average, %u us at most; own work %llu us/s (left out of busy)", upS(),
       channel_.messages, channel_.failures, (unsigned long long)(channel_.messages ? channel_.totalUs / channel_.messages : 0),
       channel_.maxUs, (unsigned long long)(spanNs >= 1000000000ull ? gSelfNsTotal / (spanNs / 1000000000ull) / 1000 : 0));
  gSelfNsTotal = 0;
  if (gArgs.cpufreq == 3) cpuPerfReport();
  OSDictionary *dict = OSDictionary::withCapacity(4);
  if (dict) {
    for (unsigned d = 0; d < kDomains; ++d) {
      if (boot_[d] < 0) continue;
      if (OSNumber *n = OSNumber::withNumber(uint64_t(domain_[d].levels[set_[d]].khz / 1000), 32)) {
        dict->setObject(d ? "cluster1-MHz" : "cluster0-MHz", n);
        n->release();
      }
    }
    const Step at(stall::Stage::clients);
    setProperty("CpuFreq", dict);
    dict->release();
  }
}

// Every fresh sensor poll: each cluster's hottest cpu zone into the window's 90 / 95 / 105 C counts and times, and the gate's
// last-hot time.
[[clang::noinline]] void PianoThermal::hotAccount(uint64_t now)
{
  // A reading stands for the time since the one before it, but for no more than a guard period: the sweeps at rest are far apart.
  const uint64_t gap = hotAccNs_ && now > hotAccNs_ ? now - hotAccNs_ : 0, most = uint64_t(SweepClock::kGuardMs) * 1000000ull;
  const uint64_t dt = gap < most ? gap : most;
  hotAccNs_ = now;
  for (unsigned d = 0; d < kDomains; ++d) {
    const ThermalInput in = clusterThermal(monitor_, d, gTrips, false);
    if (!in.valid) continue;
    const int32_t hottest = in.hottestDeci;
    if (hottest > hotMax_[d]) hotMax_[d] = hottest;
    if (hottest >= int32_t(gArgs.gateOpenC) * 10) hotSeenNs_[d] = now;
    static const int32_t kLines[3] = {900, 950, 1050};
    for (unsigned i = 0; i < 3; ++i)
      if (hottest >= kLines[i]) {
        ++hotN_[d][i];
        hotNs_[d][i] += dt;
      }
  }
}

// The stock-level policy's 30 s line: the mode, the tick, the virtual skin and its inputs, per cluster the skin step and its cap, the
// bursts (windows, ms open) since boot.
void PianoThermal::cpuPerfReport()
{
  const uint32_t perfNow = __atomic_load_n(&gPerf, __ATOMIC_ACQUIRE);
  auto &line = logLine_;
  int at = snprintf(line, sizeof line, "[%us] perf: policy %u (%s), tick %u ms, %u mode changes; skin ", upS(), perfNow,
                    perfNow == 2 ? "beyond stock" : perfNow ? "stock-level" : "before 2026-11-22", curTickMs(), perfChanges_);
  if (skin_.valid) at = catf(line, sizeof line, at, "%d.%d C", skin_.milliC / 1000, (skin_.milliC % 1000 + 1000) % 1000 / 100);
  else at = catf(line, sizeof line, at, "no reading");
  at = catf(line, sizeof line, at, " (");
  for (unsigned i = 0; i < perf::kSkinInputs; ++i)
    at = catf(line, sizeof line, at, "%s%s %s", i ? ", " : "", perf::kSkinChannel[i],
              skinInMask_ & (1u << i) ? Deci(skinIn_[i] / 100).s : "-");
  at = catf(line, sizeof line, at, ")");
  const uint64_t nowMs = nowNs() / 1000000ull;
  for (unsigned d = 0; d < kDomains; ++d) {
    if (!domainOk_[d]) continue;
    at = catf(line, sizeof line, at, "; c%u step %d cap %u MHz, perf cap %u MHz, %u bursts %llu ms", d, gPd[d].step,
              gPd[d].sceneKhz / 1000,
              governor_[d].perfKhz() / 1000, burst_[d].windows(), (unsigned long long)burst_[d].openMs(nowMs));
  }
  consoleLine(line);
  if (__atomic_load_n(&gFullopp, __ATOMIC_ACQUIRE) || gArgs.sweep) {   // the full table's 30 s line
    const Profile profile = Profile(__atomic_load_n(&profile_, __ATOMIC_ACQUIRE));
    const bool full = perfNow && __atomic_load_n(&gFullopp, __ATOMIC_ACQUIRE);
    at = snprintf(line, sizeof line, "[%us] fullopp: %s, scene %s, walt %s, battery %d %% (limit level %u), launch clamp %s, boost "
                  "limit latch %s", upS(), full ? "on" : "off",
                  full ? perf::sceneTable(perf::sceneFor(androidCpuSelection(
                      {gArgs.androidArmed, false, false, false, false, false, power_, profile, androidLpm_}).highPower)).name : "-",
                  perfNow && __atomic_load_n(&gWalt, __ATOMIC_ACQUIRE) ? "on" : "off", gSoc, gSocLevel,
                  __atomic_load_n(&gLaunchClamp, __ATOMIC_ACQUIRE) ? "on" : "off", __atomic_load_n(&gBoostLatch, __ATOMIC_ACQUIRE) ? "set" : "clear");
    for (unsigned d = 0; d < kDomains; ++d) {
      if (!domainOk_[d]) continue;
      at = catf(line, sizeof line, at, "; c%u step %d cap %u MHz, ceiling %u MHz, sweep %u MHz, fw %u MHz (%u/%u differ), demand %u MHz, "
                "pin clamped %llu ms, %u cancels", d,
                gPd[d].step, gPd[d].sceneKhz / 1000, gPd[d].ceilKhz / 1000, gPd[d].sweepKhz / 1000, gPd[d].fwKhz / 1000,
                gPd[d].fw.mismatches, gPd[d].fw.checks, gPd[d].demandKhz / 1000, (unsigned long long)gPd[d].pinLimitedMs, gPd[d].pinCancels);
    }
    consoleLine(line);
  }
  // the power states (Perf.h PowerState): their own line (the fullopp line is near its buffer)
  note("[%us] power: state %s, charger %u mW, battery %d mA (mean %d), released %u (return %u s), floor %u / %u MHz %s, Low Power cap %u / %u MHz %s, battery %d %% "
       "(strict under %u %%: %s)", upS(),
       perf::powerStateName(perf::PowerState(__atomic_load_n(&gPowerState, __ATOMIC_ACQUIRE))), __atomic_load_n(&gInputMw, __ATOMIC_ACQUIRE),
       __atomic_load_n(&gBatteryMa, __ATOMIC_ACQUIRE), __atomic_load_n(&gBatteryMeanMa, __ATOMIC_ACQUIRE),
       __atomic_load_n(&gInputStrong, __ATOMIC_ACQUIRE), __atomic_load_n(&gAcReturnMs, __ATOMIC_ACQUIRE) / 1000,
       __atomic_load_n(&gAcFloorMhz, __ATOMIC_ACQUIRE) ? gArgs.acFloor0 : 0u,
       __atomic_load_n(&gAcFloorMhz, __ATOMIC_ACQUIRE), __atomic_load_n(&gAcFloorOn, __ATOMIC_ACQUIRE) ? "on" : "off",
       __atomic_load_n(&gLpmCapMhz, __ATOMIC_ACQUIRE) ? gArgs.lpmCap0 : 0u, __atomic_load_n(&gLpmCapMhz, __ATOMIC_ACQUIRE),
       __atomic_load_n(&gLpmCapOn, __ATOMIC_ACQUIRE) ? "on" : "off", __atomic_load_n(&gSocPct, __ATOMIC_ACQUIRE),
       __atomic_load_n(&gBatteryStrictPct, __ATOMIC_ACQUIRE), __atomic_load_n(&gBatteryStrict, __ATOMIC_ACQUIRE) ? "on" : "off");
  // the hardware safety envelope (Envelope.h): its own line
  {
    const int32_t bm = __atomic_load_n(&gBattMilli, __ATOMIC_ACQUIRE);
    const uint32_t src = __atomic_load_n(&gBattSrc, __ATOMIC_ACQUIRE);
    note("[%us] envelope: skin policy %u, c0 rung %d cap %u MHz, c1 rung %d cap %u MHz (ceiling 45 C); battery %s C (%s), guard %s %s",
         upS(), __atomic_load_n(&gSkinPolicy, __ATOMIC_ACQUIRE), __atomic_load_n(&gEnvStep[0], __ATOMIC_ACQUIRE),
         __atomic_load_n(&gEnvKhz[0], __ATOMIC_ACQUIRE) / 1000, __atomic_load_n(&gEnvStep[1], __ATOMIC_ACQUIRE),
         __atomic_load_n(&gEnvKhz[1], __ATOMIC_ACQUIRE) / 1000, __atomic_load_n(&gBattValid, __ATOMIC_ACQUIRE) ? Deci(bm / 100).s : "-",
         src == 3 ? "ADC + PianoPower" : src == 1 ? "ADC" : src == 2 ? "PianoPower" : "no reading",
         __atomic_load_n(&gBatteryGuardOn, __ATOMIC_ACQUIRE) ? "on" : "off",
         perf::batteryHeatName(perf::BatteryHeat(__atomic_load_n(&gBattHeat, __ATOMIC_ACQUIRE))));
  }
  char lastApp[sizeof gLastApp] = {};
  for (unsigned i = 0; i + 1 < sizeof lastApp; ++i) lastApp[i] = __atomic_load_n(&gLastApp[i], __ATOMIC_RELAXED);
  note("[%us] boost: %s; launches %u (last %s, %u not apps), input reports %u (touch %u, keyboard %u, pointer %u, buttons %u); "
       "boosted: launch %u x %llu ms, input %u x %llu ms; GPU boost calls %u, taken %u (%s)", upS(),
       __atomic_load_n(&gBoost, __ATOMIC_ACQUIRE) ? "on" : "off (machdep.piano_cpufreq_boost=0)", __atomic_load_n(&gLaunches, __ATOMIC_RELAXED),
       lastApp[0] ? lastApp : "-", gLaunchIgnored, __atomic_load_n(&gInputs, __ATOMIC_RELAXED),
       __atomic_load_n(&gInputBy[1], __ATOMIC_RELAXED), __atomic_load_n(&gInputBy[2], __ATOMIC_RELAXED),
       __atomic_load_n(&gInputBy[3], __ATOMIC_RELAXED), __atomic_load_n(&gInputBy[4], __ATOMIC_RELAXED),
       gBoostStarts[2], (unsigned long long)gBoostMs[2], gBoostStarts[1], (unsigned long long)gBoostMs[1], gGpuCalls,
       gGpuTaken, gGpuState == 1 ? "PianoA830 takes it" : gGpuState == 2 ? "PianoA830: unsupported" : gGpuState == 3 ? "no PianoA830" : "not asked yet");
}

// ------------------------------------------------------------------------------------------------------------- the thread
[[clang::noinline]] void PianoThermal::updatePolicy(uint64_t now)
{
  const Step at(stall::Stage::policy);
  const PolicyEvent e = policy_.update(monitor_, now / 1000000ull);
  const State gpuState = e.gpuLimited() && gArgs.level >= 2 && e.after < State::passive ? State::passive : e.after;
  __atomic_store_n(&piano_thermal_state, int32_t(gpuState), __ATOMIC_RELEASE);
  protect(e);
}

[[clang::noinline]] void PianoThermal::publishPressure()
{
  pressure::Reading r;
  r.sample(monitor_, reached_, policy_.state(), governor_, domainOk_, envCaps_, cpuPolicy_.envOn);
  const Step at(stall::Stage::clients);
  pressure_.publish(*this, r, monitor_.anyFresh(), envelopeSkin_, gCpuCount);
}

// The windows follow the limits in force (Trips.h): built once before the first sweep, then again whenever one of them has moved
// (the hot row with the power state, the skin's junction rungs, cool recovery, the boot boost's end, the loop's switch).
[[clang::noinline]] void PianoThermal::refreshTrips()
{
  trips::Limits in;
  const PolicyConfig &pc = policy_.config();
  in.warmDeci = pc.warmDeci;
  in.warmHystDeci = pc.warmHystDeci;
  in.criticalMarginDeci = pc.criticalMarginDeci;
  in.criticalHystDeci = pc.criticalHystDeci;
  in.junction = junctionTrips_.hotDeci ? junctionTrips_ : liveJunctionTrips(false, __atomic_load_n(&gCpuHotC, __ATOMIC_ACQUIRE));
  in.junction.cutDeci = gTrips.cutDeci;
  in.junction.marginDeci = gTrips.marginDeci;
  in.proportional = __atomic_load_n(&gPropJunction, __ATOMIC_ACQUIRE) != 0;
  if (gArgs.cpufreq == 3) {
    in.gateOpenDeci = int32_t(gArgs.gateOpenC) * 10;
    in.gateEndDeci = int32_t(gArgs.gateEndC) * 10;
  }
  if (boostEndNs_ && !boostBackoff_.ended && !(boostEnded_[0] && boostEnded_[1])) {
    in.boostStepDeci = boostBackoff_.stepDeci;
    in.boostEndDeci = boostBackoff_.endDeci;
  }
  if (in == limitsUsed_) return;
  limitsUsed_ = in;
  trips::build(trips_, in);
  reached_.update(trips_, monitor_);
  const Step at(stall::Stage::windows);   // it may write the thresholds
  irq::hookTrips(monitor_, trips_);
}

[[clang::noinline]] void PianoThermal::preparePolling()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  for (unsigned c = 0; c < kControllers; ++c) {
    if (!mapWindow(gTm[c], kMap[c].tm, kTmBytes)) gTm[c] = {};
    if (gArgs.srot && !mapWindow(gSrot[c], kMap[c].srot, kSrotBytes)) gSrot[c] = {};
  }
  if (!mapWindow(gShmem, scmi::kShmemTx, 0x1000)) gShmem = {};
  else gShmem.bytes = scmi::kShmemBytes;
  if (gArgs.cpufreq && !mapWindow(gMbox, scmi::kMboxTx, 0x1000)) gMbox = {};
  if (gArgs.cpufreq && !mapWindow(gMboxRx, scmi::kMboxRx, scmi::kMboxRxBytes, kIOMapReadOnly)) gMboxRx = {};
  surveyControllers();
  peekChannel();
  if (gArgs.cpufreq) cpuStart();
  else readTopology();
  governing_ = cpuOk_ && gArgs.cpufreq == 3;
  if (governing_ && cpuIccEnabled()) cpuBus::start(cpuMemoryKbps);
  const uint32_t restMs = irq::hookRestMs();
  sweeps_.configure(gArgs.fastMs, restMs);
  refreshTrips();
  {
    uint64_t ms = 0;
    nanoseconds_to_absolutetime(1000000ull, &ms);
    gStall.configure(ms);
    note("stall watch: a pass every %u ms under load, %u ms on a hot die, else both clusters at %u / %u MHz at the most until "
         "the thread is back (machdep.piano_thermal_gap)", stall::kLimitMs[2], stall::kLimitMs[3], stall::kSafeKhz[0] / 1000,
         stall::kSafeKhz[1] / 1000);
  }
  note("running: the sensors at each threshold interrupt, every %u ms while a polled trip is reached, %u ms while a core or the GPU works or an "
       "interrupt path is not proven (%u ms while any trip is reached), else every %u ms; a report every %u s%s", gArgs.fastMs,
       SweepClock::kGuardMs, SweepClock::kWarmGuardMs, restMs, gArgs.logS, gMapFailures ? " (some windows not mapped)" : "");
  const uintptr_t tmVa[kControllers] = {gTm[0].va, gTm[1].va, gTm[2].va, gTm[3].va};
  irq::hookStart(this, tmVa, restMs, gStartNs);   // piano-thermal-irq (PianoThermalIrq.cpp): nothing without it
  poll_.lastLog = poll_.lastCpuLog = nowNs();
}

[[clang::noinline]] void PianoThermal::reportDark(bool darkLeaving, uint32_t litTick)
{
  const Step at(stall::Stage::dark);
  const uint32_t floorP = __atomic_load_n(&gAcFloorMhz, __ATOMIC_ACQUIRE);
  if (darkLeaving) gDarkIdle.leaveDone();
  gDarkIdle.did("%s: external-power floors %s (cpu6-7 %u / cpu0-5 %u MHz when in force), tick %u ms, fw check %u ms",
                darkLeaving ? "lit" : "dark", darkLeaving ? "back" : "released", floorP, gArgs.acFloor0, curTickMs(),
                fwCheckMs());
  gDarkIdle.value(curTickMs());
  static uint32_t darkLines;
  if (++darkLines <= 8 || darkLines % 100 == 0)
    note("[%us] cpufreq: piano-dark-idle %s: floors %s, tick %u ms (lit %u), fw check %u ms", upS(), darkLeaving ? "lit" : "dark",
         darkLeaving ? "back" : "released", curTickMs(), litTick, fwCheckMs());
}

[[clang::noinline]] void PianoThermal::measureSweep()
{
  // Keep the last complete sweep visible during migration. Never bind or block under the snapshot lock.
  uint32_t mhz[kMaxCpus] = {};
  bool on[kMaxCpus] = {};
  // Alternate the first CPU sampled in each cluster to expose wake/order effects.
  const bool reverse = __atomic_load_n(&gMeasures, __ATOMIC_RELAXED) & 1u;
  measureClocks(mhz, on, reverse);
  uint32_t n = 0;
  {
    const Step at(stall::Stage::status);
    IOLockLock(gThermalLogLock);
    __builtin_memcpy(gClkMhz, mhz, sizeof mhz);
    __builtin_memcpy(gClkOn, on, sizeof on);
    gClkAtMs = nowNs() / 1000000ull;
    n = __atomic_add_fetch(&gMeasures, 1u, __ATOMIC_ACQ_REL);
    IOLockUnlock(gThermalLogLock);
  }
  auto &line = logLine_;
  int at = snprintf(line, sizeof line, "[%us] sweep: clock %u (MHz):", upS(), n);
  for (unsigned i = 0; i < gCpuCount && at < int(sizeof line); ++i)
    at = catf(line, sizeof line, at, " cpu%u/%u %u", gCpus[i].id, gCpus[i].domain, gClkOn[i] ? gClkMhz[i] : 0u);
  for (unsigned k = 0; k < kDomains && at < int(sizeof line); ++k)
    if (domainOk_[k]) at = catf(line, sizeof line, at, "; d%u set %u MHz", k, domain_[k].levels[set_[k]].khz / 1000);
  consoleLine(line);
}

// piano-dark-idle bit 2: the dark branch taken or left at the top of a pass; a lit return is reported after this pass's cpuTick put
// the floors and the tick back (the owner waits for it before the backlight).
[[clang::noinline]] void PianoThermal::passDark()
{
  const Step at(stall::Stage::dark);
  poll_.darkEntered = poll_.darkLeaving = false;
  poll_.litTick = configuredTickMs();
  switch (gDarkIdle.next()) {
    case pianodark::Action::enter:
      if (gDarkIdle.enterBegin()) {
        __atomic_store_n(&gCpuDark, 1u, __ATOMIC_RELEASE);
        poll_.darkEntered = gDarkIdle.enterEnd();
        if (!poll_.darkEntered) {
          __atomic_store_n(&gCpuDark, 0u, __ATOMIC_RELEASE);
          poll_.darkLeaving = true;
        }
      }
      break;
    case pianodark::Action::leave:
      __atomic_store_n(&gCpuDark, 0u, __ATOMIC_RELEASE);
      poll_.darkLeaving = true;
      break;
    case pianodark::Action::none: break;
  }
}

// After a system wake, or a clock that went back: nothing measured before it counts. True: the pass starts anew.
[[clang::noinline]] bool PianoThermal::passRebase(bool woke, uint64_t now)
{
  const Step at(stall::Stage::rebase);
  const bool clockReset = now < poll_.lastPass;
  poll_.lastPass = now;
  if (clockReset) {
    boostClockReset_ = true;
    __atomic_store_n(&gLaunchNs, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gInputNs, 0, __ATOMIC_RELEASE);
    androidPowerLookup_ = androidPolicyLookup_ = 0;
    for (auto &retry : retry_) retry.rebase(now);
  }
  if (!woke && !clockReset) return false;
  gPerfMax.permit(PerfMaxLease::guarded, false);
  powerAtNs_ = 0;
  androidInputsAt_ = 0;
  policy_.resetCriticalStreak();
  gRebase = true;
  loadCadence_.reset();
  irq::hookWoke();
  for (unsigned d = 0; d < kDomains; ++d) {
    readback_[d].rebase(readback_[d].requested(), now);
    maxStats_[d].rebase();
    __atomic_store_n(&gPd[d].fwAtMs, 0ull, __ATOMIC_RELAXED);
    governor_[d].resetCooling();
    governor_[d].resetLoadHistory();
    burst_[d].cancel(now / 1000000ull);
    boostOn_[d] = false;
  }
  if (woke) note("[%us] wake %u: polling again", upS(), sleep_.wakes());
  return true;
}

// The cores' load at the top of the pass. A load event brought the pass if the armed level is gone: the polled governor then goes to
// its active tick at once.
void PianoThermal::passLoad()
{
  const Step at(stall::Stage::load);
  const bool event = poll_.armed && !gLoadArm.armed();
  if (loadEvents_) {
    busiest_ = schedBusy(sched_, loadNow_);
    atWork_.update(busiest_);
    gpuAtWork_.update(PianoGpuLoad::recent(adreno830_dcvs_load(), nowNs() / 1000000ull).loadPermille);
  } else if (event) {
    loadCadence_.observe(nowNs(), 1000, 1000);
  }
  __atomic_store_n(&gGpuIdleSeen, loadEvents_ && !gpuAtWork_.on() ? 1u : 0u, __ATOMIC_RELEASE);   // gpuWorkNotice
}

// The stall guard's reason (Cadence.h). A core or the GPU at work, or the battery charging, is what can heat the die within the rest
// period; where the load is not an event (the fixed level, report mode, the polled governor), nobody knows when work starts and the
// guard always runs. (The GPU's own dies have a governor of their own in PianoA830.)
bool PianoThermal::guardHolds() const
{
  return !irq::hookView().trusted || !monitor_.allFresh() || !loadEvents_ || atWork_.on() || gpuAtWork_.on() || charging_.on() ||
      (boostEndNs_ && !(boostEnded_[0] && boostEnded_[1]));
}

// A cluster's thermal limit holds it down: its controller steps on every reading until it is back at the top.
bool PianoThermal::clusterLimited() const
{
  bool limited = false;
  for (unsigned d = 0; d < kDomains; ++d)
    limited |= domainOk_[d] && governor_[d].limit() < governor_[d].count() - 1u &&
        (governor_[d].mode() >= CpuMode::fixed || (boostEndNs_ && !boostEnded_[d]) || boostRestore_[d]);
  return limited;
}

// The sensors, then everything that acts on them but the governor (cpuTick, next in the pass): the protection first.
[[clang::noinline]] void PianoThermal::passSweep(Sweep why, uint64_t at)
{
  sweepAt_ = mach_absolute_time();
  {
    const Step step(stall::Stage::sweep);
    monitor_.poll(kTsensPass);
  }
  sweeps_.swept(at);
  battSweep_ = BatteryRead::withSweep(why);
  __atomic_fetch_add(&gSensorPolls, 1u, __ATOMIC_RELAXED);
  __atomic_fetch_add(&gSweeps[unsigned(why)], 1u, __ATOMIC_RELAXED);
  const uint64_t now = nowNs();
  updatePolicy(now);
  if (gArgs.cpufreq == 3) hotAccount(now);
  reached_.update(trips_, monitor_);
  {
    const Step step(stall::Stage::thresholds);
    irq::hookPolled(monitor_, trips_, now / 1000000ull);
  }
  int32_t d;
  unsigned c, s;
  if (!monitor_.hottestAll(d, c, s)) return;
  piano_thermal_hottest_deci = d;
  if (peakValid_ && d <= peakDeci_) return;
  peakValid_ = true;
  peakDeci_ = d;
  peakC_ = c;
  peakS_ = s;
}

// The polled governor's load period; unused while load is an event.
uint32_t PianoThermal::polledLoadMs(uint64_t now) const
{
  if (!governing_) return gArgs.tickMs;
  const bool fast = keepFastCpuLoad(now);
  const uint32_t tick = curTickMs(fast);
  if (!adaptiveGovernor() && !fast) return tick;
  return loadCadence_.period(now, tick, __atomic_load_n(&gInputNs, __ATOMIC_ACQUIRE), gArgs.inputMs,
                             __atomic_load_n(&gLaunchNs, __ATOMIC_ACQUIRE), gArgs.launchMs);
}

// anew: the first pass, one after a wake, or one that changed the dark branch.
bool PianoThermal::passLoadDue(uint64_t now, bool anew)
{
  if (!anew && !loadEvents_ && now >= poll_.lastLoad && now - poll_.lastLoad < uint64_t(polledLoadMs(now)) * 1000000ull) return false;
  poll_.lastLoad = now;
  return true;
}

// The times at which something ends that no event reports.
[[clang::noinline]] void PianoThermal::passDeadlines(Wake &wake, uint64_t now)
{
  constexpr uint64_t kMs = 1000000ull;
  if (!cpuOk_) return;
  // PianoPower's battery reading every second, exact (cpuTick reads it; a pass that did not get there, the confirmed shutdown,
  // waits a whole second for the next)
  const uint64_t battery = BatteryRead::next(battAtNs_);
  wake.at(battery > now ? battery : now + BatteryRead::kPeriodNs, true);
  if (boostEndNs_ > now) wake.at(boostEndNs_);
  if (!loadEvents_) {
    if (governing_ || gArgs.androidArmed) wake.at(poll_.lastLoad + uint64_t(polledLoadMs(now)) * kMs);
    return;
  }
  // the launch / input boost in force, a burst
  if (cpuPolicy_.bk != perf::BoostKind::none) {
    const uint64_t launch = perf::boostRemainingNs(now, __atomic_load_n(&gLaunchNs, __ATOMIC_ACQUIRE), gArgs.launchMs);
    wake.in(launch ? launch : perf::boostRemainingNs(now, __atomic_load_n(&gInputNs, __ATOMIC_ACQUIRE), gArgs.inputMs));
  }
  for (const auto &burst : burst_) wake.at(burst.endsAtMs(gArgs.burstMs) * kMs);
  // the GPU-active CPU floor (an instrument, off as shipped) follows the GPU's 100 ms load windows
  if (__atomic_load_n(&gGpuFloorMhz, __ATOMIC_ACQUIRE)) wake.in(100 * kMs);
}

// The end of a pass, for the watch: when the next one must have ended; and the record of this one, if it is late.
[[clang::noinline]] void PianoThermal::passGap(uint64_t end, stall::Pace pace)
{
  const auto ms = [](uint64_t from, uint64_t to) {
    uint64_t ns = 0;
    if (to > from) absolutetime_to_nanoseconds(to - from, &ns);
    return uint32_t(ns / 1000000ull);
  };
  gStallStages.end(end);
  const uint16_t longest = gStallStages.longest();
  gStallStages.restart();   // from here on the time is the next gap's, and still the settling's
  const auto was = gStall.settle(end, pace);
  const uint64_t own = thread_get_runtime_self();
  const uint8_t cpu = uint8_t(cpu_number());
  if (was.at) {
    // Owed under load or heat since the pass before, or since that began: at the latest one limit before the due time.
    const uint64_t owed = passPace_ >= stall::Pace::load ? was.since : was.pace >= stall::Pace::load ? was.at - gStall.limit(was.pace) : end;
    const uint32_t len = ms(was.since, end);
    gStallRecord.pass(passPace_ == stall::Pace::rest ? len : 0, ms(owed, end));
    if (end > was.at) {
      uint64_t ownNs = 0;
      absolutetime_to_nanoseconds(own - passEndOwn_, &ownNs);
      stall::Gap g;
      g.upMs = nowNs() / 1000000ull;
      g.ms = len;
      g.lateMs = ms(was.at, end);
      g.ownUs = uint32_t(ownNs / 1000ull);
      g.pace = was.pace;
      g.stage = longest;
      g.from = passCpu_;
      g.to = cpu;
      g.acted = was.held;
      if (was.seen) {
        g.core = int8_t(gStallProbe.core());
        g.answer = gStallProbe.answer();
        g.irqs = stallIrqs(__atomic_load_n(&gStallEvents, __ATOMIC_ACQUIRE), end, g.core);
      }
      if (gStallRecord.add(g))
        stallLog(g, was.seen);
    }
  }
  passEndOwn_ = own;
  passPace_ = pace;
  passCpu_ = cpu;
}

// The end of a pass: when the sensors are read next, which load wakes the thread, and how long it may sleep.
[[clang::noinline]] Wake::Nap PianoThermal::passSettle(uint64_t now)
{
  const bool events = governing_ && eventPolicy_[0] && eventPolicy_[1];
  if (events != loadEvents_) {
    loadEvents_ = events;
    gRebase = true;   // the polled counters start a new window whenever they are used again
    if (events) busiest_ = schedBusy(sched_, loadNow_);
    atWork_ = {};
    atWork_.update(events ? busiest_ : 0);
  }
  const irq::View path = irq::hookView();
  __atomic_store_n(&gIrqTrusted, path.trusted ? 1u : 0u, __ATOMIC_RELAXED);
  sweeps_.settle(now, {reached_.polled() || path.polled || path.unexplained || clusterLimited() || (!path.trusted && reached_.near()),
                       guardHolds(), reached_.any() || path.crossed});
  const uint32_t period = events ? 0 : polledLoadMs(now);
  __atomic_store_n(&gLoadPeriodMs, period, __ATOMIC_RELAXED);
  __atomic_store_n(&gSensorPeriodMs, sweeps_.periodMs(), __ATOMIC_RELAXED);
  Wake wake(now);
  wake.at(sweeps_.next());
  wake.at(publishAtNs_, true);   // within 100 ms of the change: not later by the timer's leeway
  passDeadlines(wake, now);
  if (gStall.holding()) wake.in(uint64_t(gArgs.fastMs) * 1000000ull);   // the pass that reads the sensors and takes the cluster back
  // The load event before the watch's time: a core that gets there meanwhile wakes the thread at its next switch or quantum, and what
  // that asks of the watch outlives the settling below.
  if (events) poll_.armed = gLoadArm.arm(atWork_.on() && busiest_ < AtWork::kOnPermille ? AtWork::kOnPermille : busiest_);
  else poll_.armed = governing_ && period >= ActivityCadence::kIdleMs ? gLoadArm.arm(0) : gLoadArm.disarm();
  // How long the thread may now be silent: by the cadence it has just set itself (a period set longer by a boot argument is no stall).
  const bool work = atWork_.on() || gpuAtWork_.on() || !events;
  passGap(mach_absolute_time(), sweeps_.periodMs() <= SweepClock::kWarmGuardMs ? stall::Pace::hot
                              : work && sweeps_.periodMs() <= SweepClock::kGuardMs ? stall::Pace::load : stall::Pace::rest);
  return wake.nap(now);
}

// Every piano-thermal-log-s.
[[clang::noinline]] void PianoThermal::passReport(uint64_t now)
{
  const Step at(stall::Stage::report);
  report(monitor_, true);
  publish(monitor_, true);
  if (gArgs.cpufreq) {
    cpuReport(now - poll_.lastCpuLog);
    poll_.lastCpuLog = now;
  }
  uint32_t n[kSweeps] = {};
  for (unsigned i = 1; i < kSweeps; ++i) {
    const uint32_t total = __atomic_load_n(&gSweeps[i], __ATOMIC_RELAXED);
    n[i] = total - poll_.sweepsLogged[i];
    poll_.sweepsLogged[i] = total;
  }
  const uint32_t kicks = __atomic_load_n(&gLoadKicks, __ATOMIC_RELAXED);
  if (n[unsigned(Sweep::irq)] || n[unsigned(Sweep::trip)] || n[unsigned(Sweep::guard)])
    note("[%us] sweeps: %u at an interrupt, %u on a reached trip, %u guard, %u at rest; %u passes, %u load events", upS(),
         n[unsigned(Sweep::irq)], n[unsigned(Sweep::trip)], n[unsigned(Sweep::guard)], n[unsigned(Sweep::rest)], poll_.passes,
         kicks - poll_.kicksLogged);
  poll_.kicksLogged = kicks;
  poll_.passes = 0;
  poll_.lastLog = now;
  peakValid_ = false;   // the peak is per report window
}

uint64_t napEnd(const Wake::Nap &nap)
{
  uint64_t ticks = 0;
  nanoseconds_to_absolutetime(uint64_t(nap.ms + (nap.coalesce ? nap.ms / 8 : 0)) * 1000000ull, &ticks);
  return mach_absolute_time() + ticks;
}

// One pass per wake-up: an interrupt, a load, input, launch, knob or board temperature event, or the nearest deadline. Only
// SweepClock says when the sensors are read; no event but the threshold interrupt makes a sweep due.
[[clang::noinline]] void PianoThermal::pollLoop()
{
  auto &pass = poll_;
  __atomic_store_n(&gStallThread, current_thread(), __ATOMIC_RELEASE);
  for (;;) {
    bool stop = false;
    gStallStages.mark(stall::Stage::park, mach_absolute_time());
    const bool woke = park(stop);
    if (stop) return;
    const uint32_t epoch = irq::hookEpoch();
    gStall.begin(mach_absolute_time());   // after the epoch: what asks for a pass from here on also ends the wait at this one's end
    gStallStages.mark(stall::Stage::work, mach_absolute_time());
    stallKnowThread();
    passDark();
    const uint64_t before = nowNs();
    const bool anew = passRebase(woke, before) || pass.first;
    const uint64_t workStart = thread_get_runtime_self();   // this pass's own work, up to the wait: noteSelf, left out of busy
    passLoad();
    Sweep why = sweeps_.due(before, anew, irq::hookPending(), guardHolds());
    if (why == Sweep::none && gStall.holding()) why = Sweep::guard;   // the watch holds a cluster: read, then take it back
    if (why != Sweep::none) passSweep(why, before);
    const uint64_t now = nowNs();
    const bool slow = pass.first || now - pass.lastLog >= uint64_t(gArgs.logS) * 1000000000ull;
    const uint64_t loadWindow = !anew && now >= pass.lastLoad ? now - pass.lastLoad : 0;
    const bool loadTick = passLoadDue(now, anew || pass.darkEntered || pass.darkLeaving);
    if (gArgs.cpufreq) cpuTick(monitor_, slow, loadTick, why != Sweep::none, loadWindow);
    gStallStages.mark(stall::Stage::work, mach_absolute_time());
    refreshTrips();
    if (pass.darkEntered || pass.darkLeaving) reportDark(pass.darkLeaving, pass.litTick);
    publishPressure();
    haltIfCritical();
    // Measurement does not arm sweep pins or change the governor target.
    if (governing_ && __atomic_exchange_n(&gMeasureReq, 0u, __ATOMIC_ACQ_REL)) measureSweep();
    ++pass.passes;
    if (slow) passReport(now);
    else if (why != Sweep::none || (publishAtNs_ && now >= publishAtNs_)) publishChange(now);
    pass.first = false;
    uint64_t workNs = 0;
    absolutetime_to_nanoseconds(thread_get_runtime_self() - workStart, &workNs);
    noteSelf(workNs);
    gStallStages.mark(stall::Stage::settle, mach_absolute_time());
    const Wake::Nap nap = passSettle(nowNs());
    const uint64_t until = napEnd(nap);
    gStallStages.mark(stall::Stage::wait, mach_absolute_time());
    gStallStages.from(until);   // only what the wait lasts beyond this is late
    irq::hookSleep(nap.ms, nap.coalesce, &sleepWanted_, epoch);
  }
}
