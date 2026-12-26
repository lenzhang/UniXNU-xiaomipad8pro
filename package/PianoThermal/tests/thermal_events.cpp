// SPDX-License-Identifier: GPL-2.0-or-later
// The thermal thread against a virtual clock: PianoThermal.cpp's pollLoop and its pass functions, SchedulerCallbacks.inc's callbacks,
// Cadence.h, Trips.h, TsensIrq.h (over TsensModel.h's controllers), the governor's ladder and the DDR vote, all as shipped;
// test_thermal_events.py puts the functions' text into thermal_events.inc and builds this file (and the mutants).
//
// The world around them: eight cores whose threads switch as on the tablet (about 10,000 context switches/s and 2,000 FastChannel
// writes/s, measured on the daily tablet 2026-12-23), a quantum expiry every 10 ms of a run, die temperatures that move every
// millisecond, a board temperature round every 5 s, input. Doubles: cpuTick (the parts of it that depend on time: the load sample,
// the battery guard, the junction ladder, the level, the DDR vote), the reports, the registry, the kernel's calls.
//
// What is asserted: how often and why the sensors are read (no scheduler, input, board or knob event may do it), how fast a load step
// reaches the clock and the DDR vote, and for every limit the time from the true crossing to the pass that acts on it, with
// interrupts that work, are lost, late or spurious; what Step 89's timers gave is the bound (kToday below).
//   thermal_events             the virtual-clock scenes
//   thermal_events --threads   callbacks, the thread, kicks and the sysctl's reader as real threads (ThreadSanitizer)
#include "TsensModel.h"
#include "Cadence.h"
#include "Cluster.h"
#include "CpuKnobs.h"
#include "Envelope.h"
#include "Governor.h"
#include "Perf.h"
#include "Policy.h"
#include "Schedutil.h"
#include "StallWatch.h"
#include "Scmi.h"
#include "Trips.h"
#include "../PianoPower/CpuIcc.h"
#include "../include/PianoDarkIdle.h"
#include "../include/PianoGpuLoad.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <random>
#include <thread>

static std::atomic<int> failures;
static std::atomic<unsigned> checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

constexpr uint64_t kMs = 1000000ull, kUs = 1000ull, kSec = 1000000000ull;

// ------------------------------------------------------------------------------------------------------------- the kernel's side
using processor_t = void *;
using IOInterruptState = unsigned;
constexpr bool FALSE = false;
constexpr unsigned kMaxCpus = 16, kDomains = 2, kCores = 8;
constexpr unsigned PERFCONTROL_CLASS_IDLE = 1, PERFCONTROL_CLASS_BACKGROUND = 4, PERFCONTROL_CLASS_UTILITY = 5;
constexpr unsigned SCHED_PERFCONTROL_CALLBACKS_VERSION_5 = 5;
enum perfcontrol_event { CONTEXT_SWITCH, QUANTUM_EXPIRY };
struct perfcontrol_thread_data {
  unsigned perfctl_class;
  void *perfctl_state;
};
struct perfcontrol_cpu_counters {};
struct sched_perfcontrol_callbacks {
  unsigned version;
  void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, perfcontrol_thread_data *, perfcontrol_cpu_counters *,
              uint64_t *);
  void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, uint64_t *);
};
static void sched_perfcontrol_register_callbacks(sched_perfcontrol_callbacks *, unsigned) {}
static void sched_perfcontrol_inherit_recommendation_from_tg(unsigned, bool) {}
static void cpu_broadcast_xcall_simple(bool, void (*call)(void *), void *arg) { call(arg); }

static bool gThreads;                       // --threads: the real clock, real waits
static std::atomic<uint64_t> gNow{1000 * kSec};
static uint64_t nowNs()
{
  if (!gThreads) return gNow.load(std::memory_order_relaxed);
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
static uint64_t mach_absolute_time() { return nowNs(); }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static uint64_t scmiNowUs(void *) { return nowNs() / kUs; }
static uint32_t upS() { return uint32_t(nowNs() / kSec); }
static void IOSleep(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static thread_local unsigned tLocks;        // domain locks this thread holds
struct IOSimpleLock {
  std::atomic<bool> held{false};
};
static bool IOSimpleLockTryLock(IOSimpleLock *l)
{
  if (l->held.exchange(true, std::memory_order_acquire)) return false;
  ++tLocks;
  return true;
}
static void IOSimpleLockUnlock(IOSimpleLock *l)
{
  --tLocks;
  l->held.store(false, std::memory_order_release);
}
static unsigned IOSimpleLockLockDisableInterrupt(IOSimpleLock *l)
{
  while (!IOSimpleLockTryLock(l)) {
    CHECK(gThreads);                        // one thread: a lock taken twice
    std::this_thread::yield();
  }
  return 0;
}
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, unsigned) { IOSimpleLockUnlock(l); }

static bool gVerbose;
static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
  if (!gVerbose) return;
  va_list ap;
  va_start(ap, fmt);
  std::vprintf(fmt, ap);
  va_end(ap);
  std::printf("\n");
}

volatile int32_t piano_thermal_state, piano_thermal_hottest_deci;

struct Shown {   // the registry
  uint64_t at = 0;
  unsigned writes = 0;
  int32_t hottest[kControllers] = {};
};

// ------------------------------------------------------------------------------------------------------------- the driver's globals
#define THERMAL_EVENTS_TYPES
#include "thermal_events.inc"               // struct Args, struct Cpu, struct PerfDomain
#undef THERMAL_EVENTS_TYPES
static Args gArgs;
static Cpu gCpus[kMaxCpus];
static unsigned gCpuCount;
static PerfDomain gPd[kDomains];
static PerfMaxLease gPerfMax;
static ClusterTrips gTrips;
static bool gRebase;
static uint32_t gCpuHotC, gPropJunction, gPerf = 1, gPerfTickMs = 5, gProfileNow, gGpuFloorMhz, gMeasureReq, gCpuDark, gCoolRecovery;
static int32_t gJunctionTripDeci;
static uint64_t gLaunchNs, gInputNs;
static uint32_t gSensorPolls, gLoadPeriodMs, gSensorPeriodMs, gIrqTrusted, gActivityKicks, gSweeps[kSweeps];
static bool cpuDark() { return gCpuDark != 0; }
static struct {
  pianodark::Action planned = pianodark::Action::none;
  pianodark::Action next()
  {
    const pianodark::Action a = planned;
    planned = pianodark::Action::none;
    return a;
  }
  bool enterBegin() { return true; }
  bool enterEnd() { return true; }
} gDarkIdle;
static uint64_t coreActiveNs(unsigned cpu);   // the time core cpu has run anything
static bool activeNs(processor_t p, uint64_t &ns)
{
  ns = coreActiveNs(unsigned(static_cast<Cpu *>(p) - gCpus)) / (10 * kMs) * (10 * kMs);   // XNU's 100 Hz tick counters
  return true;
}

struct Vote {
  uint64_t at;
  uint32_t peak;
};
static std::vector<Vote> gVotes;
namespace cpuBus {
static void request(uint32_t peak) { gVotes.push_back({nowNs(), peak}); }
}

// The thread's wake-up. In a scene the wait is World::sleep; every kick is counted by where it came from.
static std::atomic<uint32_t> gEpoch;
static std::mutex gWaitLock;
static std::condition_variable gWaiters;
static Machine *gMachine;
static const TsensIo &kTsensIo = kIo;
static bool gIrqOn = true;
static std::function<void()> gBeforeStep;     // a scene's moment inside hookPolled, just before the machine's step
namespace irq {
static void hookKick()
{
  CHECK(!tLocks);                           // the wake-up takes the scheduler's locks
  if (!gThreads) {
    ++gEpoch;
    return;
  }
  { std::lock_guard<std::mutex> l(gWaitLock); ++gEpoch; }
  gWaiters.notify_all();
}
struct View { bool trusted, crossed, polled, unexplained; };
static View hookView() { return {gMachine->trusted(), gMachine->crossed(), gMachine->polled(), gMachine->unexplained()}; }
static uint32_t hookEpoch() { return gEpoch.load(); }
static bool hookPending() { return gMachine->pending(kEnv); }   // PianoThermalIrq.cpp's
static void hookPolled(const Monitor &m, const trips::Table &table, uint64_t nowMs)
{
  if (!gIrqOn) return;
  if (gMachine->phase() == Phase::starting) {
    gMachine->start(kEnv, m, table, nowMs);
    return;
  }
  if (gBeforeStep) gBeforeStep();
  gMachine->step(kEnv, m, table, nowMs);
}
static void hookTrips(const Monitor &m, const trips::Table &table)
{
  if (gIrqOn) gMachine->retrip(kEnv, m, table);
}
static void hookWoke() { gMachine->woke(); }
static void hookSleep(uint32_t ms, bool coalesce, const volatile bool *stop, uint32_t epoch);
}  // namespace irq

static uint32_t gGpuLoad;                    // per mille of the last DCVS window
uint64_t adreno830_dcvs_load()
{
  const uint32_t v = __atomic_load_n(&gGpuLoad, __ATOMIC_ACQUIRE);   // the threads scene's DCVS thread writes it
  return PianoGpuLoad{v, v}.pack(nowNs());
}
static volatile uint32_t gGpuIdleSeen;       // gpuWorkNotice's (the shipped one, below)

// The stall watch's side of the kernel: its thread call runs in place. No scene here stops the thread, so it must never act.
stall::Watch pianothermal::gStall;
using thread_call_param_t = void *;
using thread_call_t = void (*)(thread_call_param_t, thread_call_param_t);
static void thread_call_enter(thread_call_t call) { call(nullptr, nullptr); }
static uint64_t thread_get_runtime_self() { return nowNs(); }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
static unsigned cpu_number() { return 0; }
static void adreno830_dcvs_park() {}
static int piano_thermal_halt(char *) { CHECK(false); return 0; }
struct Deci {
  char s[16];
  explicit Deci(int32_t d) { deciText(d, s, sizeof s); }
};
#include "SchedulerCallbacks.inc"
#include "StallWatch.inc"
// readCpuKnobs' boot line: piano-cpufreq-hot alone, or nothing.
static const uint32_t *gBootHot;
static bool PE_parse_boot_argn(const char *name, uint32_t *value, size_t)
{
  if (!gBootHot || std::strcmp(name, "piano-cpufreq-hot")) return false;
  *value = *gBootHot;
  return true;
}
namespace pianoknobctl {
template <class Table> static bool readBootRow(Table &, unsigned, const char *) { return true; }
}
using knobs::kPerfTickMinMs;
using knobs::kPerfTickMaxMs;
static knobs::Table gCpuKnobs(knobs::kCpuKnobs);
static uint32_t clampU(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }
static void readCpuKnobs();
#define THERMAL_EVENTS_GLOBALS
#include "thermal_events.inc"               // adaptiveGovernor .. domainBusy
#undef THERMAL_EVENTS_GLOBALS

static void noteSelf(uint64_t) {}
constexpr uint32_t kOpp[2][16] = {
    {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800},
    {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000},
};
static volatile uint32_t gFastWords[kDomains];

// ------------------------------------------------------------------------------------------------------------- the service
struct Board {                               // the ADC round's snapshot and PianoPower's reading
  int32_t adcMilli = 32000, packMilli = 32000, packMa = -150;   // the pack current: + charging
  bool adcValid = true, packValid = true, packMaValid = true;
  PowerSource source = PowerSource::external;                   // IOPMPowerSource's ExternalConnected
  bool strong = true;                                           // PianoCharge: a charger that carries the load
};
static Board gBoard;
struct IOService {};
static IOService gPowerService;
static IOService *copyService(const char *) { return &gPowerService; }
static PowerSource powerSource(IOService *) { return gBoard.source; }
#define OSSafeReleaseNULL(object) ((void)(object))
static uint32_t gLoadSamples;

class PianoThermal {
 public:
  struct PollLoop {
    uint64_t lastLoad = 0, lastLog = 0, lastCpuLog = 0, lastPass = 0;
    uint32_t passes = 0, sweepsLogged[kSweeps] = {}, kicksLogged = 0;
    uint32_t armed = 0;
    bool first = true, darkEntered = false, darkLeaving = false;
    uint32_t litTick = 0;
  };
  struct CpuDomainPolicy {
    uint64_t now = 0;
    PowerSource power = PowerSource::external;
    perf::PowerState pstate = perf::PowerState::acStrong;
    perf::BoostKind bk = perf::BoostKind::none;
    uint32_t hotC = 95;
    bool perfMode = true, beyond = false, fullNow = true, highNow = true, envOn = true, perfMax = false, junctionTightened = false;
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

  // as shipped (thermal_events.inc)
  bool cpuSample(const Monitor &m, uint64_t now, bool fullBefore, bool loadTick, bool sensorsDue, int32_t (&busy)[kDomains]);
  void kick();
  void pollLoop();
  void passDark();
  bool passRebase(bool woke, uint64_t now);
  void passLoad();
  void passSweep(Sweep why, uint64_t at);
  bool passLoadDue(uint64_t now, bool anew);
  Wake::Nap passSettle(uint64_t now);
  void passGap(uint64_t end, stall::Pace pace);
  void cpuAdoptHeld(unsigned d);
  void passDeadlines(Wake &wake, uint64_t now);
  uint32_t polledLoadMs(uint64_t now) const;
  bool guardHolds() const;
  bool clusterLimited() const;
  void refreshTrips();
  void updatePolicy(uint64_t now);
  void publishChange(uint64_t now);
  void cpuPauseScheduler(uint64_t now);
  void cpuResumeScheduler(bool unresolved, bool boost);
  void cpuAdoptLevels(unsigned d);
  void cpuTakeLevels(unsigned d);
  void cpuAccount(unsigned d, uint64_t now);
  void cpuRecordLevel(unsigned d, unsigned level, uint64_t now);
  void cpuThermalLimits(CpuDomainPolicy &config, const CpuControlInputs &inputs);
  void cpuJunctionInputs(const Monitor &m, CpuDomainPolicy &config, bool critical);

  // doubles
  void start();
  bool park(bool &stop);
  void cpuTick(const Monitor &m, bool slow, bool loadTick, bool sensorsDue, uint64_t loadWindowNs);
  void hotAccount(uint64_t) {}
  void cpuAndroidInputs(uint64_t) {}
  void cpuSampleSoc(IOService *, bool) { ++sourceReads_; }
  void reportDark(bool, uint32_t) {}
  void measureSweep() {}
  void haltIfCritical() { halted_ |= policy_.state() == State::critical; }
  void protect(const PolicyEvent &e);
  void publish(const Monitor &m, bool message);
  void passReport(uint64_t now)
  {
    publish(monitor_, true);
    for (unsigned d = 0; d < kDomains; ++d) cpuTakeLevels(d);
    poll_.passes = 0;
    poll_.lastLog = now;
  }

  PollLoop poll_;
  uint64_t sweepAt_ = 0, passEndOwn_ = 0;
  uint32_t passActs_ = 0;
  uint8_t passCpu_ = 0;
  SweepClock sweeps_;
  AtWork atWork_, gpuAtWork_;
  trips::Limits limitsUsed_;
  trips::Table trips_;
  trips::State reached_;
  bool governing_ = false, loadEvents_ = false;
  uint32_t busiest_ = 0;
  int32_t loadNow_[kDomains] = {-1, -1};
  int32_t shownDeci_[kControllers] = {};
  uint64_t shownNs_ = 0, publishAtNs_ = 0;
  uint32_t shownChanges_ = 0;
  CpuDomainPolicy cpuPolicy_{};
  ZoneReadings zoneReadings_[kDomains] = {};
  Monitor monitor_;
  Policy policy_;
  int32_t peakDeci_ = 0;
  unsigned peakC_ = 0, peakS_ = 0;
  bool peakValid_ = false;
  scmi::Domain domain_[kDomains];
  scmi::FastChannel fcSet_[kDomains]{};
  Scheduler sched_{};
  bool eventControl_[kDomains]{}, eventPolicy_[kDomains]{};
  Governor governor_[kDomains];
  bool domainOk_[kDomains] = {};
  unsigned set_[kDomains] = {};
  PerfMaxStats maxStats_[kDomains];
  ScmiReadback readback_[kDomains];
  uint64_t residencyNs_[kDomains][scmi::kMaxLevels] = {};
  uint32_t changes_[kDomains] = {};
  ScmiRetry retry_[kDomains];
  uint64_t levelSinceNs_[kDomains] = {};
  uint64_t powerAtNs_ = 0, androidPolicyLookup_ = 0, androidPowerLookup_ = 0, androidInputsAt_ = 0;
  bool cpuOk_ = false;
  uint64_t boostEndNs_ = 0;
  BoostBackoff boostBackoff_{};
  bool boostEnded_[kDomains] = {}, boostRestore_[kDomains] = {}, boostClockReset_ = false;
  perf::Burst burst_[kDomains];
  perf::Skin skin_{true, 32000, perf::kSkinMask};
  bool boostOn_[kDomains] = {};
  ClusterTrips junctionTrips_;
  perf::JunctionEnvelope junctionEnvelope_;
  PowerSource power_ = PowerSource::external;
  IOService *androidPower_ = nullptr;
  uint64_t inputAtNs_ = 0;
  bool acReleased_ = false, socSampled_ = true;
  uint32_t fullSeen_ = 1, sourceReads_ = 0;
  unsigned boostCapLevel_[kDomains] = {};
  perf::BatteryGuard batteryGuard_;
  uint64_t battAtNs_ = 0;
  int32_t battChargeMilli_ = 0;
  bool battChargeValid_ = false, battSweep_ = false;
  Charging charging_;
  ActivityCadence loadCadence_;
  cpuicc::Demand cpuIccDemand_;
  SleepPlan sleep_;
  bool sleepWanted_ = false;

  bool schedutil_ = true, halted_ = false;
  uint32_t loadSamples_ = 0, packReads_ = 0;
  uint64_t packGapNs_ = 0;                   // the longest time between two readings of PianoPower's battery temperature
  IOSimpleLock locks_[kDomains];
};

static PianoThermal *gThermal;

#define THERMAL_EVENTS_DRIVER
#include "thermal_events.inc"               // the thread's functions
#undef THERMAL_EVENTS_DRIVER

// ------------------------------------------------------------------------------------------------------------- the world
struct Task {
  schedutil::ThreadLoad load{};
  perfcontrol_thread_data data{7, nullptr};
};

struct Core {
  Task tasks[3];                             // two that flicker, one that works
  perfcontrol_thread_data idle{PERFCONTROL_CLASS_IDLE, nullptr};
  int on = -1;
  uint64_t next = 0, quantum = ~0ull, since = 0, active = 0;
  uint64_t workFrom = ~0ull, workTo = 0;     // a continuous run
  uint32_t runUs = 60, gapUs = 1540;         // the flicker's means
};

struct World {
  std::mt19937 rng;
  Model model;
  Machine machine;
  std::unique_ptr<PianoThermal> thermal = std::make_unique<PianoThermal>();
  Core cores[kCores];
  uint64_t end = 0, dieNext = 0, boardNext = 0, boardPeriod = 5 * kSec;
  uint64_t switches = 0, quanta = 0;
  std::function<void(uint64_t)> die;         // moves the temperatures, every ms
  std::function<void(uint64_t)> script;      // anything else, every ms
  bool masked = false;
  std::function<void()> asleep;              // at a system sleep, once
  double lateness = -1;                      // where in the timer's leeway it fires: -1 random, else 0..1

  // interrupts that do not behave
  enum class Path { works, lost, late, spurious } path = Path::works;
  uint64_t lateUntil[kControllers] = {};

  // counters of the thread
  unsigned passes = 0, sweeps = 0, wokenByEvent = 0, wokenByTimer = 0;
  unsigned seen[kSweeps] = {};
  std::function<void(Sweep)> onSweep;        // in the pass that read the sensors, after everything acted on them
  std::function<void()> onPass;
  Shown shown;

  explicit World(unsigned seed, bool flicker = true) : rng(seed)
  {
    gModel = &model;
    gMachine = &machine;
    gThermal = thermal.get();
    model.wake = [] { irq::hookKick(); };
    model.elapse = [](uint64_t ms) { gWorld->run(nowNs() + ms * kMs, nullptr); };
    gWorld = this;
    gNow = 1000 * kSec + (rng() % 100000) * kUs;
    model.nowMs = nowNs() / kMs;
    machine.configure(Config{});
    gBoard = {};
    gLoadSamples = 0;
    gVotes.clear();
    gLaunchNs = gInputNs = 0;
    gIrqOn = true;
    gBeforeStep = nullptr;
    gCpuDark = 0;
    gGpuLoad = 0;
    gGpuIdleSeen = 0;
    gProfileNow = uint32_t(Profile::performance);
    gPropJunction = gGpuFloorMhz = gMeasureReq = 0;
    gCpuHotC = 95;
    for (auto &n : gSweeps) n = 0;
    gCswUpdates = gQuantumUpdates = gFcChanges = gLoadKicks = 0;
    gSensorPolls = 0;
    thermal->start();
    for (unsigned i = 0; i < kCores; ++i) {
      Core &k = cores[i];
      for (Task &t : k.tasks) t.data.perfctl_state = &t.load;
      if (!flicker) k.gapUs = 0;
      k.next = flicker ? nowNs() + rng() % 1600 * kUs : ~0ull;
    }
    dieNext = (nowNs() / kMs + 1) * kMs;
    boardNext = nowNs() + 700 * kMs + rng() % 5000 * kMs;
  }
  ~World()
  {
    gBeforeStep = nullptr;
    unregisterPerfcontrol(thermal->sched_);
    CHECK(!model.runaway && !model.badWrite);
    stall::Record::Copy late;
    CHECK(gStallRecord.copy(late) && !late.over && !gStallActs);   // no pass over its limit, nothing for the watch to do
    for (unsigned i = 0; i < late.kept; ++i)
      std::printf("  a late pass: %u ms of %u ms, %s, stage %s, watch %u\n", late.gaps[i].ms, late.gaps[i].limitMs, stall::paceName(late.gaps[i].pace),
                  stall::stageName(late.gaps[i].stage), late.gaps[i].acted);
  }

  uint32_t around(uint32_t mean) { return mean / 4 + uint32_t(rng() % (mean * 3 / 2 + 1)); }
  void switchTo(unsigned cpu, int task)
  {
    Core &k = cores[cpu];
    const uint64_t now = nowNs();
    if (k.on >= 0) k.active += now - k.since;
    perfcontrol_thread_data *off = k.on < 0 ? &k.idle : &k.tasks[k.on].data, *on = task < 0 ? &k.idle : &k.tasks[task].data;
    ++switches;
    contextSwitch(CONTEXT_SWITCH, cpu, now, 0, off, on, nullptr, nullptr);
    k.on = task;
    k.since = now;
    k.quantum = task < 0 ? ~0ull : now + 10 * kMs;
  }
  void work(unsigned cpu, uint64_t from, uint64_t to)
  {
    cores[cpu].workFrom = from;
    cores[cpu].workTo = to;
    if (from < cores[cpu].next) cores[cpu].next = from;
  }
  bool working(uint64_t at) const
  {
    for (const Core &k : cores)
      if (at >= k.workFrom && at < k.workTo) return true;
    return false;
  }
  void coreEvent(unsigned cpu)
  {
    Core &k = cores[cpu];
    const uint64_t now = nowNs();
    if (now >= k.workFrom && now < k.workTo) {         // the working thread takes the core until it is done
      if (k.on != 2) switchTo(cpu, 2);
      k.next = k.workTo;
      return;
    }
    if (k.on == 2 || k.on < 0) {
      if (k.on == 2) k.workFrom = ~0ull, k.workTo = 0;
      if (k.on == 2 && !k.gapUs) {
        switchTo(cpu, -1);
        k.next = ~0ull;
        return;
      }
      switchTo(cpu, k.on == 2 ? -1 : int(rng() % 2));
      k.next = now + uint64_t(around(k.on < 0 ? k.gapUs : k.runUs)) * kUs;
    } else if (rng() % 8 == 0) {                       // a handoff between two threads
      switchTo(cpu, !k.on);
      k.next = now + uint64_t(around(k.runUs)) * kUs;
    } else {
      switchTo(cpu, -1);
      k.next = now + uint64_t(around(k.gapUs)) * kUs;
    }
    if (k.workTo > now && k.workFrom < k.next) k.next = k.workFrom > now ? k.workFrom : now + 1;
  }
  // Everything up to `until`, in order. True: a kick came after `*epoch`.
  bool run(uint64_t until, const uint32_t *epoch)
  {
    for (;;) {
      if (epoch && gEpoch.load() != *epoch) return true;
      uint64_t at = dieNext;
      unsigned what = kCores * 2;
      if (boardPeriod && boardNext < at) at = boardNext, what = kCores * 2 + 1;
      for (unsigned i = 0; i < kCores; ++i) {
        if (cores[i].next < at) at = cores[i].next, what = i;
        if (cores[i].quantum < at) at = cores[i].quantum, what = kCores + i;
      }
      if (at > until) {
        if (until > nowNs()) gNow = until;
        model.nowMs = nowNs() / kMs;
        return false;
      }
      if (at > nowNs()) gNow = at;
      model.nowMs = nowNs() / kMs;
      if (what < kCores) {
        coreEvent(what);
      } else if (what < kCores * 2) {
        Core &k = cores[what - kCores];
        k.quantum = at + 10 * kMs;
        ++quanta;
        stateUpdate(QUANTUM_EXPIRY, what - kCores, nowNs(), 0, &k.tasks[k.on].data, nullptr);
      } else if (what == kCores * 2) {
        dieNext += kMs;
        if (script) script(at);
        if (die) die(at);
        misbehave(at);
        model.settle();
      } else {
        boardNext += boardPeriod;
        irq::hookKick();                               // PianoThermalAdc.cpp, after publishSnapshot
      }
    }
  }
  void misbehave(uint64_t at)
  {
    if (path == Path::late)
      for (unsigned c = 0; c < kControllers; ++c) {
        Model::Ctl &k = model.ctl[c];
        if (!k.deliver && at >= lateUntil[c]) k.deliver = true;                      // it comes, late
        else if (k.deliver && !model.asserted(c) && rng() % 200 == 0) {              // the next one will be
          k.deliver = false;
          lateUntil[c] = at + (1 + rng() % 45) * kMs;
        }
      }
    if (path == Path::spurious && rng() % 1000 == 0) {
      const unsigned c = rng() % kControllers, s = rng() % kMap[c].count;
      const uint32_t bit = rng() % 2 ? upperBit(s) : lowerBit(s);
      if (model.ctl[c].attached && !(model.ctl[c].mask & bit)) {
        model.ctl[c].mask |= bit;
        model.ctl[c].events |= bit;
        irq::hookKick();
      }
    }
  }
  void sleep(uint32_t ms, bool coalesce, uint32_t epoch)
  {
    if (onPass) onPass();
    const uint64_t wait = ms * kMs, leeway = coalesce && ms >= 20 ? wait / 8 : 0;
    const double where = lateness < 0 ? double(rng() % 1001) / 1000 : lateness;
    const bool kicked = run(nowNs() + wait + uint64_t(double(leeway) * where), &epoch);
    ++(kicked ? wokenByEvent : wokenByTimer);
    run(nowNs() + (5 + rng() % 60) * kUs, nullptr);    // until the thread has a core
    ++passes;
  }
  void go(uint64_t ns)
  {
    end = nowNs() + ns;
    thermal->pollLoop();
  }
  static World *gWorld;
};
World *World::gWorld;

static uint64_t coreActiveNs(unsigned cpu)
{
  if (gThreads) return nowNs() / 4;
  const Core &k = World::gWorld->cores[cpu];
  return k.active + (k.on >= 0 ? nowNs() - k.since : 0);
}

void irq::hookSleep(uint32_t ms, bool coalesce, const volatile bool *stop, uint32_t epoch)
{
  if (!gThreads) return World::gWorld->sleep(ms, coalesce, epoch);
  std::unique_lock<std::mutex> l(gWaitLock);
  gWaiters.wait_for(l, std::chrono::milliseconds(ms), [&] { return gEpoch.load() != epoch; });
  (void)stop;
}

// ------------------------------------------------------------------------------------------------------------- the doubles
static std::atomic<bool> gStop;

void PianoThermal::start()
{
  gArgs = {};
  gArgs.level = gArgs.cpufreq = gArgs.cpuIcc = gArgs.adaptive = true;
  gArgs.level = 2;
  gArgs.cpufreq = 3;
  gArgs.tickMs = 20;
  gArgs.fastMs = 5;
  gArgs.logS = 30;
  gArgs.marginC = 10;
  gArgs.fullReleaseC = 87;
  gArgs.gateOpenC = 80;
  gArgs.gateEndC = 90;
  gArgs.inputMs = 200;
  gArgs.launchMs = 1500;
  gArgs.burstMs = 400;
  gArgs.riseMs = gArgs.fullRiseMs = 100;
  gTrips = {};
  gTrips.marginDeci = 100;
  gCpuCount = kCores;
  for (unsigned i = 0; i < kCores; ++i) {
    gCpus[i] = {};
    gCpus[i].id = i;
    gCpus[i].domain = i >= 6;
    gCpus[i].processor = &gCpus[i];
    gCpus[i].busy = -1;
    gCpus[i].load.fail();
  }
  PolicyConfig pc;
  pc.criticalMarginDeci = 0;
  policy_ = Policy(pc);
  gPerfMax = {};
  gPerfMax.permit(PerfMaxLease::awake, true);
  sched_.halfLife = 32 * kMs;
  sched_.base = nowNs() - 1;
  for (unsigned d = 0; d < kDomains; ++d) {
    gPd[d] = {};
    domain_[d].canSet = true;
    domain_[d].rateLimitUs = 50;
    for (unsigned i = 0; i < 16; ++i) scmi::addLevel(domain_[d], {i + 1, 0, kOpp[d][i], 0, 0});
    domain_[d].sustained = d ? 13 : 15;
    gFastWords[d] = 1;
    fcSet_[d].chan = &gFastWords[d];
    fcSet_[d].rateLimitUs = 50;
    GovernorConfig gc;
    gc.stepMs = 5;
    governor_[d].init(CpuMode::govern, gc, kOpp[d], 16, d ? 13 : 15, 0);
    governor_[d].bindZones(&zoneReadings_[d]);
    readback_[d].rebase(0, nowNs());
    domainOk_[d] = true;
    levelSinceNs_[d] = gPd[d].sinceNs = nowNs();
    gPd[d].count = 16;
    auto &ds = sched_.domains[d];
    ds.index = d;
    ds.mask = d ? 0xc0 : 0x3f;
    ds.table = &domain_[d];
    ds.set = &fcSet_[d];
    ds.lock.raw = &locks_[d];
  }
  registerPerfcontrol(sched_, schedutil_);
  cpuOk_ = governing_ = true;
  sweeps_.configure(gArgs.fastMs, SweepClock::kRestMs);
  gStall = {};
  gStall.configure(gThreads ? kSec : kMs);   // real threads under TSan have no such times
  gStallRecord = {};
  gStallActs = 0;
  refreshTrips();
  poll_.lastLog = poll_.lastCpuLog = powerAtNs_ = nowNs();
}

bool PianoThermal::park(bool &stop)
{
  if (gThreads) {
    stop = gStop.load();
    return false;
  }
  World &w = *World::gWorld;
  stop = nowNs() >= w.end;
  if (!sleepWanted_ || stop) return false;
  sleepWanted_ = false;
  gStall.settle(nowNs(), stall::Pace::none);               // as shipped: nothing to watch while parked
  w.masked = w.rng() % 4 != 0;                             // else a sleep that ends before the platform masks anything
  if (w.masked) CHECK(gMachine->suspendPrepare(kEnv) == int(kControllers) || !gMachine->live());
  if (w.asleep) w.asleep();
  if (w.masked) gMachine->suspendFinish(kEnv);
  return true;
}

// What the shipped cpuTick does with time: the load sample, the battery guard on every pass and PianoPower's reading once a second,
// the ladder on a sweep, the level under its ceiling, the DDR vote.
void PianoThermal::cpuTick(const Monitor &m, bool slow, bool loadTick, bool sensorsDue, uint64_t loadWindowNs)
{
  const uint64_t now = nowNs();
  const bool critical = policy_.state() == State::critical;
  cpuPauseScheduler(now);
  CpuDomainPolicy &config = cpuPolicy_;
  config.busy[0] = config.busy[1] = -1;
  cpuSample(m, now, true, loadTick, sensorsDue, config.busy);
  loadSamples_ = gLoadSamples;
  if (!inputAtNs_ || now - inputAtNs_ >= kSec) {          // cpuUpdateBalance: once a second, on the source as last read
    inputAtNs_ = now;
    acReleased_ = power_ == PowerSource::external && gBoard.strong;
  }
  const bool sweep = battSweep_;
  battSweep_ = false;
  if (BatteryRead::due(now, battAtNs_, sweep)) {          // cpuUpdateBattery: PianoPower's reading holds until the next
    if (battAtNs_ && now - battAtNs_ > packGapNs_) packGapNs_ = now - battAtNs_;
    battAtNs_ = now;
    battChargeValid_ = gBoard.packValid;
    battChargeMilli_ = gBoard.packMilli;
    charging_.update(gBoard.packMaValid, gBoard.packMa);
    ++packReads_;
  }
  int32_t milli = 0;
  const bool valid = perf::batteryTemp(gBoard.adcValid, gBoard.adcMilli, battChargeValid_, battChargeMilli_, milli) != 0;
  const perf::BatteryHeat heat = batteryGuard_.update(valid, milli);
  config.pstate = perf::batteryDemoted(perf::powerState(power_ == PowerSource::external, power_ == PowerSource::battery, acReleased_, false,
                                                        config.highNow), heat);
  const uint64_t launchNs = __atomic_load_n(&gLaunchNs, __ATOMIC_ACQUIRE), inputNs = __atomic_load_n(&gInputNs, __ATOMIC_ACQUIRE);
  config.now = now;
  config.hotC = gCpuHotC;
  config.bk = heat == perf::BatteryHeat::normal ? perf::boostAt(now, launchNs, gArgs.launchMs, inputNs, gArgs.inputMs) : perf::BoostKind::none;
  if (!gThreads) World::gWorld->run(now + 30 * kUs, nullptr);   // the pass takes time: callbacks and kicks go on
  cpuJunctionInputs(m, config, critical);
  cpuThermalLimits(config, {inputNs, loadWindowNs, 0, slow, sensorsDue, critical, false});
  for (unsigned d = 0; d < kDomains; ++d) {
    Governor &g = governor_[d];
    g.setRuntimeCaps(false, 0, heat >= perf::BatteryHeat::hot ? (d ? 1958400u : 1785600u) : kOpp[d][15], true);
    unsigned target = loadTick && config.busy[d] >= 0 ? g.tick({uint32_t(config.busy[d]), config.power, 0u, loadWindowNs, 100 * kMs})
                                                      : g.enforce(config.power);
    const unsigned ceiling = critical ? 0u : g.ceiling(config.power);
    if (target > ceiling) target = ceiling;
    boostOn_[d] = config.bk != perf::BoostKind::none;
    eventControl_[d] = sched_.registered && schedutil_ && !critical && !retry_[d].uncertain();
    if (eventControl_[d]) {
      auto &ds = sched_.domains[d];
      schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
        target = schedTarget(sched_, ds, schedutil::Policy{g.floorLevel(), ceiling, true, 0}, mach_absolute_time());
      });
      g.setLevel(target);
    }
    if (target != set_[d]) {
      schedutil::withWriter(sched_.domains[d].lock, FastRequest::Demand, [&] { scmi::fastLevelSet(fcSet_[d], domain_[d], target, scmiNowUs(nullptr)); });
      readback_[d].accepted(target, now);
      cpuRecordLevel(d, target, now);
    }
  }
  if (boostEndNs_ && now >= boostEndNs_) boostEnded_[0] = boostEnded_[1] = true;   // cpuPlanDomain
  cpuResumeScheduler(false, boostEndNs_ && !(boostEnded_[0] && boostEnded_[1]));
  uint32_t total = 0;
  if (loadTick)
    for (unsigned i = 0; i < gCpuCount; ++i)
      if (gCpus[i].busy > 0) total += uint32_t(gCpus[i].busy);
  const int32_t busiest = config.busy[0] < 0 || config.busy[1] < 0 ? -1 : config.busy[0] > config.busy[1] ? config.busy[0] : config.busy[1];
  const uint32_t previous = cpuIccDemand_.peak();
  const bool allowed = !critical && heat < perf::BatteryHeat::hot && config.thermal[0].valid && config.thermal[1].valid && !config.thermal[0].cut &&
      !config.thermal[1].cut;
  const uint32_t demand = cpuIccDemand_.update(now, allowed, loadTick, busiest, total, boostOn_[0] || boostOn_[1]);
  if (demand != previous) cpuBus::request(demand);
  if (!gThreads && sensorsDue) {
    World &w = *World::gWorld;
    Sweep why = Sweep::none;
    for (unsigned i = 1; i < kSweeps; ++i)
      if (gSweeps[i] != w.seen[i]) why = Sweep(i), w.seen[i] = gSweeps[i];
    ++w.sweeps;
    if (w.onSweep) w.onSweep(why);
  }
}

void PianoThermal::protect(const PolicyEvent &) {}

void PianoThermal::publish(const Monitor &m, bool)
{
  Shown *s = gThreads ? nullptr : &World::gWorld->shown;
  for (unsigned c = 0; c < kControllers; ++c) {
    int32_t d;
    unsigned i;
    if (!m.hottest(c, d, i)) continue;
    shownDeci_[c] = d;
    if (s) s->hottest[c] = d;
  }
  shownNs_ = nowNs();
  publishAtNs_ = 0;
  shownChanges_ = reached_.changes();
  if (s) {
    s->at = shownNs_;
    ++s->writes;
  }
}

// ------------------------------------------------------------------------------------------------------------- the scenes
static unsigned swept(Sweep why) { return gSweeps[unsigned(why)]; }
static double perSecond(uint64_t n, uint64_t ns) { return double(n) * 1e9 / double(ns); }

// F1, F2: the scheduler's stream alone. At rest no event of it reads a sensor or wakes the thread; the sensors are read every second,
// with PianoPower's battery, and every fifth rest sweep has a controller's heartbeat.
static void testStream()
{
  World w(1);
  constexpr uint64_t span = 120 * kSec;
  w.go(span);
  const double csw = perSecond(w.switches, span), writes = perSecond(gFcChanges, span);
  std::printf("  stream at rest: %.0f context switches/s, %.0f FastChannel writes/s: %.2f sweeps/s, %.2f passes/s, %.2f waits/s\n", csw, writes,
              perSecond(w.sweeps, span), perSecond(w.passes, span), perSecond(w.wokenByTimer + unsigned(span / w.boardPeriod), span));
  CHECK(csw > 9000 && csw < 13000 && writes > 1700 && writes < 3000);   // the daily tablet: about 10,000 and 2,000
  CHECK(swept(Sweep::start) == 1 && !swept(Sweep::irq) && !swept(Sweep::trip) && !swept(Sweep::guard));
  CHECK(swept(Sweep::rest) >= span / (1125 * kMs) - 1 && swept(Sweep::rest) <= span / kSec);
  CHECK(gLoadKicks == 0);
  // a heartbeat's own interrupt ends the next wait; PianoPower's battery comes with the rest sweep
  CHECK(w.passes <= w.sweeps + unsigned(span / w.boardPeriod) + w.machine.beats() + 2 && w.thermal->packReads_ <= w.sweeps + 1);
  CHECK(w.machine.live() && w.machine.trusted() && w.machine.misses() == 0);
  CHECK(w.machine.beats() >= span / (5625 * kMs) - 1 && w.machine.beats() <= span / (4375 * kMs) + 1);
  CHECK(gLoadPeriodMs == 0 && gSensorPeriodMs == SweepClock::kRestMs && gIrqTrusted == 1);
}

// F1: a quiet desktop, 0.45 load steps/s. A guard sweep only while a core works, or within its period after.
static void testDesktop()
{
  World w(2);
  constexpr uint64_t span = 240 * kSec;
  uint64_t next = nowNs() + 500 * kMs, lastWork = 0;
  unsigned steps = 0, wrong = 0;
  w.script = [&](uint64_t at) {
    if (w.working(at)) lastWork = at;
    if (at < next) return;
    const unsigned cpu = w.rng() % kCores;
    w.work(cpu, at + w.rng() % 1000 * kUs, at + (40 + w.rng() % 160) * kMs);
    ++steps;
    next = at + (600 + w.rng() % 3200) * kMs;
  };
  w.onSweep = [&](Sweep why) { wrong += why == Sweep::guard && nowNs() - lastWork > 115 * kMs; };
  w.go(span);
  std::printf("  quiet desktop, %.2f load steps/s: %.2f sweeps/s (guard %.2f, rest %.2f), %.2f passes/s, %.2f load events/s\n", perSecond(steps, span),
              perSecond(w.sweeps, span), perSecond(swept(Sweep::guard), span), perSecond(swept(Sweep::rest), span), perSecond(w.passes, span),
              perSecond(gLoadKicks, span));
  CHECK(!swept(Sweep::irq) && !swept(Sweep::trip) && !wrong);
  CHECK(perSecond(w.sweeps, span) < 1.8 && perSecond(w.passes, span) < 4.6);    // the rest sweep every second
  CHECK(gLoadKicks >= steps && gLoadKicks <= 3 * steps);
}

// F1: an app that keeps a core at work most of the time, under every trip.
static void testApp()
{
  World w(3);
  constexpr uint64_t span = 60 * kSec;
  uint64_t next = nowNs() + 100 * kMs;
  w.script = [&](uint64_t at) {
    if (at < next) return;
    const uint64_t run = (20 + w.rng() % 200) * kMs;
    w.work(w.rng() % kCores, at, at + run);
    next = at + run + (5 + w.rng() % 60) * kMs;
  };
  w.go(span);
  std::printf("  an app at work: %.2f sweeps/s, %.2f passes/s, %.2f load events/s (Step 89 on the tablet: 21.7 sweeps, 176.8 load samples)\n",
              perSecond(w.sweeps, span), perSecond(w.passes, span), perSecond(gLoadKicks, span));
  CHECK(!swept(Sweep::irq) && !swept(Sweep::trip));
  CHECK(perSecond(w.sweeps, span) <= 10.5 && perSecond(w.passes, span) <= 30);
  // what the statistics say of the time: every ns is at some level
  for (unsigned d = 0; d < kDomains; ++d) {
    auto ns = std::make_unique<uint64_t[]>(scmi::kMaxLevels);
    CHECK(schedResidency(d, ns.get()));
    uint64_t sum = 0;
    for (unsigned i = 0; i < 16; ++i) sum += ns[i];
    CHECK(sum >= span && sum <= span + 200 * kMs);
  }
}

// Step 89's worker, for the DDR vote: a load reading every 20 ms at rest and every 5 ms from 350 per mille on, over the 10 ms tick
// counters (Governor.h CoreLoad is the same class).
struct Step89Vote {
  CoreLoad load[kCores];
  cpuicc::Demand demand;
  uint64_t next = 0, busyAt = 0;
  uint64_t firstAt = 0, topAt = 0;
  void tick(uint64_t now, std::mt19937 &rng)
  {
    if (now < next) return;
    int32_t busiest = -1;
    uint32_t total = 0;
    for (unsigned i = 0; i < kCores; ++i) {
      const int32_t b = load[i].read(now, coreActiveNs(i) / (10 * kMs) * (10 * kMs), 0, false);
      if (b > busiest) busiest = b;
      if (b > 0) total += uint32_t(b);
    }
    if (busiest < 0 || busiest >= 350) busyAt = now;
    const uint32_t floor = cpuicc::Demand().peak(), peak = demand.update(now, true, true, busiest, total, false);
    if (peak > floor && !firstAt) firstAt = now;
    if (busiest >= 500 && !topAt) topAt = now;
    const uint64_t period = busyAt && now - busyAt < 200 * kMs ? 5 * kMs : 20 * kMs;
    next = now + period + (period >= 20 * kMs ? period / 8 * (rng() % 1001) / 1000 : 0);
  }
};

// F3: a load step from rest, at 24 phases of everything. The clock follows from the callbacks; the DDR vote comes no later than Step
// 89's 20 ms check gave it; the step itself reads no sensor.
static void testLoadStep()
{
  uint64_t raise = 0, top = 0, vote[2] = {}, old[2] = {}, sumNew = 0, sumOld = 0, dropped = 0;
  for (unsigned phase = 0; phase < 24; ++phase) {
    World w(100 + phase);
    const unsigned cpu = phase % 2 ? 6 : 2, d = cpu >= 6;
    const uint64_t from = nowNs() + 7 * kSec + w.rng() % 20000 * kUs, floor = cpuicc::Demand().peak();
    // a thread with a history of its own: nearly idle, so it starts from the bottom
    w.cores[cpu].tasks[2].load = {nowNs(), 0, 0, 0};
    w.work(cpu, from, from + 500 * kMs);
    auto before = std::make_unique<Step89Vote>();
    for (auto &l : before->load) l.fail();
    before->next = nowNs() + w.rng() % 20000 * kUs;
    uint64_t raisedAt = 0, topAt = 0;
    unsigned sweepsBefore = 0;
    bool early = false;
    w.script = [&](uint64_t at) {
      before->tick(at, w.rng);
      if (at < from) {
        sweepsBefore = w.sweeps;
        gVotes.clear();
        before->firstAt = before->topAt = 0;
        return;
      }
      if (!raisedAt && gPd[d].set >= 8) raisedAt = at;
      if (!topAt && gPd[d].set == 15) topAt = at;
      if (at < from + 50 * kMs) early |= w.sweeps != sweepsBefore && swept(Sweep::guard);
    };
    w.go(9 * kSec);
    CHECK(raisedAt && topAt && !early && gVotes.size() >= 1 && before->firstAt);
    raise = std::max(raise, raisedAt - from);
    top = std::max(top, topAt - from);
    uint64_t first = 0, second = 0;
    for (const Vote &v : gVotes) {
      if (v.peak > floor && !first) first = v.at - from;
      if (v.peak >= cpuicc::kPeakKBps[2] && !second) second = v.at - from;
    }
    CHECK(first && second && gVotes.back().peak == floor);
    dropped = std::max(dropped, gVotes.back().at - from - 500 * kMs);
    vote[0] = std::max(vote[0], first);
    vote[1] = std::max(vote[1], second);
    old[0] = std::max(old[0], before->firstAt - from);
    old[1] = std::max(old[1], before->topAt - from);
    sumNew += second;
    sumOld += before->topAt - from;
  }
  std::printf("  a load step from rest: clock past the middle in %.1f ms, at the top in %.1f ms; DDR vote %.1f / %.1f ms (Step 89: %.1f / %.1f; "
              "means of the top vote %.1f and %.1f), back %.0f ms after the load\n", raise / 1e6, top / 1e6, vote[0] / 1e6, vote[1] / 1e6, old[0] / 1e6, old[1] / 1e6,
              sumNew / 24e6, sumOld / 24e6, dropped / 1e6);
  CHECK(dropped <= 1250 * kMs);                             // its hold of a second, from the guard pass that sees the core idle
  CHECK(raise <= 21 * kMs && top <= 42 * kMs);
  CHECK(vote[0] <= old[0] + kMs && vote[1] <= old[1] + kMs && sumNew <= sumOld);
}

// F5: a board round wakes the thread once and reads no sensor; 48 C acts in that very pass; PianoPower's own reading is taken every
// second.
static void testBoard()
{
  World w(4);
  constexpr uint64_t span = 200 * kSec;
  const uint64_t t0 = nowNs();
  uint64_t hotAt = 0, warmAt = 0, coolAt = 0, seenHot = 0, seenWarm = 0;
  unsigned readsWarm = 0;
  w.script = [&](uint64_t at) {
    const uint64_t s = (at - t0) / kSec;
    // the thermistor of the round that is just out: 40 C, 46 C from 60 s, 48 C from 100 s, 40 C from 150 s
    const int32_t milli = s < 60 ? 40000 : s < 100 ? 46000 : s < 150 ? 48000 : 40000;
    if (w.boardNext - at > kMs) return;                      // published with the round, not before
    if (milli >= 46000 && !warmAt) warmAt = w.boardNext, readsWarm = w.thermal->packReads_;
    if (milli >= 48000 && !hotAt) hotAt = w.boardNext;
    if (milli < 43000 && hotAt && !coolAt) coolAt = w.boardNext, readsWarm = w.thermal->packReads_ - readsWarm;
    gBoard.adcMilli = gBoard.packMilli = milli;
  };
  w.onPass = [&] {
    if (!seenWarm && w.thermal->batteryGuard_.level() == perf::BatteryHeat::warm) seenWarm = nowNs();
    if (!seenHot && w.thermal->batteryGuard_.level() == perf::BatteryHeat::hot) seenHot = nowNs();
    if (w.thermal->batteryGuard_.level() == perf::BatteryHeat::hot) CHECK(gPd[1].set <= 4 && gPd[0].set <= 7);   // the Low Power caps
  };
  w.go(span);
  CHECK(warmAt && hotAt && coolAt && seenWarm >= warmAt && seenWarm - warmAt < kMs && seenHot >= hotAt && seenHot - hotAt < kMs);
  CHECK(w.thermal->batteryGuard_.level() == perf::BatteryHeat::normal);
  CHECK(swept(Sweep::rest) + 1 == w.sweeps);
  const double warmS = double(coolAt - warmAt) / 1e9;
  std::printf("  board rounds: 48 C acted on %.3f ms after its round; %.2f readings of PianoPower's battery/s from 45 C up, at most %.0f ms apart in any state\n",
              (seenHot - hotAt) / 1e6, readsWarm / warmS, w.thermal->packGapNs_ / 1e6);
  CHECK(readsWarm / warmS > 0.99 && w.thermal->packGapNs_ <= 1005 * kMs);
}

// Review P1-3: only PianoPower's reading says 48 C, the ADC has none (no rounds) or a cooler one (40 C, rounds every 5 s). The
// guard acts within the old second, whether the cached state was warm (47.9 C) or normal (44.9 C): PianoPower is read every second
// in every state, on a deadline the timer's leeway does not move.
static void testPack()
{
  uint64_t worst[2][2] = {};   // [the ADC: none, cooler][cached: normal, warm]
  unsigned reads = 0;
  double span = 0;
  for (unsigned phase = 0; phase < 64; ++phase) {
    World w(5800 + phase, false);
    const unsigned adc = phase % 2, warm = phase / 2 % 2;
    if (!adc) w.boardPeriod = 0, gBoard.adcValid = false;
    gBoard.adcMilli = 40000;
    gBoard.packMilli = warm ? 47900 : 44900;
    const uint64_t t0 = nowNs(), hot = t0 + 3 * kSec + w.rng() % 5000000 * kUs;
    const unsigned reads0 = w.thermal->packReads_;
    uint64_t published = 0, acted = 0;
    w.script = [&](uint64_t at) {
      if (at >= hot && !published) published = at, gBoard.packMilli = 48000;
    };
    w.onPass = [&] {
      if (!acted && w.thermal->batteryGuard_.level() == perf::BatteryHeat::hot) acted = nowNs();
      if (!published) CHECK(w.thermal->batteryGuard_.level() == (warm ? perf::BatteryHeat::warm : perf::BatteryHeat::normal));
    };
    w.go(hot - nowNs() + 7 * kSec);
    CHECK(published && acted > published);
    worst[adc][warm] = std::max(worst[adc][warm], acted > published ? acted - published : 7 * kSec);
    reads += w.thermal->packReads_ - reads0;
    span += double(nowNs() - t0) / 1e9;
    CHECK(w.thermal->packGapNs_ <= 1005 * kMs);
  }
  std::printf("  PianoPower's battery alone at 48 C, 64 phases: the guard is hot after at most %.1f / %.1f ms with no ADC (from 44.9 / "
              "47.9 C), %.1f / %.1f ms with the ADC at 40 C; %.2f readings/s\n", worst[0][0] / 1e6, worst[0][1] / 1e6, worst[1][0] / 1e6,
              worst[1][1] / 1e6, reads / span);
  for (auto &a : worst)
    for (uint64_t ns : a) CHECK(ns <= 1005 * kMs);
}

// Input, launches, profile and knob writes: passes, no sweep.
static void testEvents()
{
  World w(5);
  constexpr uint64_t span = 30 * kSec;
  unsigned kicks = 0;
  uint64_t boosted = 0, unboosted = 0;
  w.script = [&](uint64_t at) {
    if (at / kMs % 8 == 0 && at / kSec % 2) {                // a finger on the glass: 125 reports/s, every other second
      __atomic_store_n(&gInputNs, at, __ATOMIC_RELEASE);
      w.thermal->kick();
      ++kicks;
    }
    const uint64_t since = at - gInputNs;
    if (gInputNs && since > 2 * kMs && since < 190 * kMs) ++(w.thermal->cpuPolicy_.bk == perf::BoostKind::input ? boosted : unboosted);
    if (gInputNs && since > 235 * kMs) CHECK(w.thermal->cpuPolicy_.bk == perf::BoostKind::none);   // the end is a deadline: 200 ms + 1/8
  };
  w.go(span);
  CHECK(kicks > 1500 && gActivityKicks >= kicks && boosted > 1000 && unboosted < 20);
  CHECK(!swept(Sweep::irq) && !swept(Sweep::trip) && swept(Sweep::guard) <= 2 && swept(Sweep::rest) <= span / kSec + 1);
}

// F6: random temperatures. The true crossing of every trip against the pass that has it, for each kind of interrupt trouble.
struct Watch {
  World &w;
  const trips::Table &table;
  struct Zone {
    double deci = 450, target = 450, slope = 0;
    bool above[trips::List::kMax] = {};
    uint64_t since[trips::List::kMax] = {};   // over the trip, and no reading has said so yet
    uint8_t state[trips::List::kMax] = {};    // what the thread knew at the crossing
  };
  std::unique_ptr<Zone[][kMaxSensors]> zones = std::make_unique<Zone[][kMaxSensors]>(kControllers);
  // worst reaction by what the thread knew: 0 a polled trip reached, 1 some trip reached, 2 a core at work, 3 rest; and the crossings
  uint64_t worst[4] = {}, lastWork = 0;
  unsigned crossings[4] = {}, unread = 0;
  uint64_t next[kDomains] = {}, nextOther = 0;
  unsigned other[2][2] = {{2, 9}, {3, 2}};
  explicit Watch(World &world) : w(world), table(world.thermal->trips_) {}

  bool domainWorks(unsigned d, uint64_t at) const
  {
    for (unsigned i = d ? 6 : 0; i < (d ? kCores : 6u); ++i)
      if (at >= w.cores[i].workFrom && at < w.cores[i].workTo) return true;
    return false;
  }
  double pick(double a, double b) { return a + (b - a) * double(w.rng() % 10001) / 10000; }
  void step(uint64_t at)
  {
    if (w.working(at)) lastWork = at;
    // the CPU zones heat only while their cluster works, by up to 220 C/s (Cluster.h: Ubuntu's worst); else they cool
    for (unsigned d = 0; d < kDomains; ++d) {
      const bool works = domainWorks(d, at);
      if (at >= next[d]) {
        next[d] = at + uint64_t(pick(40, 500)) * kMs;
        static constexpr double peaks[] = {600, 820, 880, 930, 960, 1010, 1100, 1170};
        for (unsigned s = kMap[d].cpuFirst; s <= kMap[d].cpuLast; ++s) {
          zones[d][s].target = peaks[w.rng() % 8] + pick(-10, 10);
          zones[d][s].slope = pick(0.1, 2.2);
        }
      }
      for (unsigned s = kMap[d].cpuFirst; s <= kMap[d].cpuLast; ++s) {
        Zone &z = zones[d][s];
        const double to = works ? z.target : 450;
        if (z.deci < to) z.deci = std::min(to, z.deci + z.slope);
        else z.deci = std::max(to, z.deci - 1.5);
      }
    }
    // two other zones (GPU die, modem, camera ...), up to 15 C/s whatever the CPUs do
    if (at >= nextOther) {
      nextOther = at + uint64_t(pick(500, 6000)) * kMs;
      const unsigned i = w.rng() % 2, c = 2 + w.rng() % 2;
      zones[other[i][0]][other[i][1]].target = 450;
      other[i][0] = c;
      other[i][1] = w.rng() % kMap[c].count;
      Zone &z = zones[c][other[i][1]];
      z.target = w.rng() % 10 < 7 ? pick(400, 840) : w.rng() % 4 ? pick(850, 1040) : pick(1050, 1265);
      z.slope = pick(0.005, 0.15);
    }
    for (unsigned c = 2; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        Zone &z = zones[c][s];
        if (z.deci < z.target) z.deci = std::min(z.target, z.deci + (z.slope ? z.slope : 0.05));
        else z.deci = std::max(z.target, z.deci - 0.15);
      }
    for (unsigned c = 0; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        Zone &z = zones[c][s];
        const int32_t d = int32_t(z.deci);
        w.model.ctl[c].temp[s] = d;
        const trips::List &l = table.list[c][s];
        for (unsigned i = 0; i < l.count; ++i) {
          if (!z.above[i] && d >= l.trip[i].deci) {
            z.above[i] = true;
            const PianoThermal &t = *w.thermal;
            if (t.reached_.reached(c, s) & l.trip[i].bit()) continue;   // still inside its hysteresis: its consumers are at it
            z.since[i] = at;
            z.state[i] = t.reached_.polled() ? 0 : t.reached_.any() ? 1 : lastWork && at - lastWork < 30 * kMs ? 2 : 3;
          } else if (z.above[i] && d < l.trip[i].deci) {
            z.above[i] = false;
            if (z.since[i]) done(z, i, at), ++unread;      // came and went without a reading
          }
        }
      }
  }
  void done(Zone &z, unsigned i, uint64_t at)
  {
    const unsigned k = z.state[i];
    ++crossings[k];
    worst[k] = std::max(worst[k], at - z.since[i]);
    z.since[i] = 0;
  }
  void read()
  {
    const Monitor &m = w.thermal->monitor_;
    for (unsigned c = 0; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        const trips::List &l = table.list[c][s];
        for (unsigned i = 0; i < l.count; ++i)
          if (zones[c][s].since[i] && m.usable(c, s) && m.deci(c, s) >= l.trip[i].deci) done(zones[c][s], i, nowNs());
      }
  }
};

// Step 89's sensor timer over the same temperatures: 100 ms (High Power), 5 ms from 10 C under the junction trip.
struct Step89Sweeps {
  uint64_t next = 0, since = 0, worst = 0;
  bool above = false;
  void tick(uint64_t now, const Model &m, std::mt19937 &rng)
  {
    int32_t hottest = -9999;
    for (unsigned d = 0; d < kDomains; ++d)
      for (unsigned s = kMap[d].cpuFirst; s <= kMap[d].cpuLast; ++s) hottest = std::max(hottest, m.ctl[d].temp[s]);
    if (!above && hottest >= 950) above = true, since = now;
    if (above && hottest < 950) above = false, since = 0;
    if (now < next) return;
    if (since && hottest >= 950) worst = std::max(worst, now - since), since = 0;
    next = now + (hottest >= 850 ? 5 * kMs : 100 * kMs + rng() % 12501 * kUs);
  }
};

// Today's bound (Step 89, High Power): one 100 ms sweep and its 1/8 leeway.
constexpr uint64_t kToday = 112500 * kUs, kPass = 800 * kUs;
constexpr uint64_t kRestBound = kSec + kSec / 8;   // the rest sweep and its leeway, when no exact deadline takes the leeway away

static void testLimits(World::Path path, unsigned seeds)
{
  static constexpr const char *names[] = {"work", "are lost", "come up to 45 ms late", "come without a cause"};
  uint64_t worst[4] = {}, old = 0;
  unsigned crossings[4] = {}, sweeps = 0, off = 0, unread = 0;
  constexpr uint64_t span = 30 * kSec;
  for (unsigned seed = 1; seed <= seeds; ++seed) {
    World w(seed * 31 + unsigned(path) * 1000);
    for (Core &k : w.cores) k.gapUs = 12000;               // a thinner stream: this scene is about temperatures
    Watch watch(w);
    auto step89 = std::make_unique<Step89Sweeps>();
    w.path = path;
    const uint64_t lostAt = nowNs() + kSec + w.rng() % 20000 * kMs;
    uint64_t next = nowNs();
    w.script = [&](uint64_t at) {
      if (at >= next) {                                    // load that comes and goes, on one core or several
        const uint64_t run = (20 + w.rng() % (w.rng() % 4 ? 300 : 3000)) * kMs;
        for (unsigned n = 1 + w.rng() % 3; n; --n) w.work(w.rng() % kCores, at, at + run);
        next = at + run + (w.rng() % 3 ? w.rng() % 200 : w.rng() % 3000) * kMs;
      }
      if (path == World::Path::lost && at >= lostAt)
        for (auto &k : w.model.ctl) k.deliver = false;
      watch.step(at);
      step89->tick(at, w.model, w.rng);
    };
    w.onSweep = [&](Sweep) { watch.read(); };
    w.go(span);
    for (unsigned k = 0; k < 4; ++k) {
      worst[k] = std::max(worst[k], watch.worst[k]);
      crossings[k] += watch.crossings[k];
    }
    old = std::max(old, step89->worst);
    sweeps += w.sweeps;
    unread += watch.unread;
    off += w.machine.phase() == Phase::failed;
    if (path != World::Path::lost) CHECK(w.machine.live());
  }
  std::printf("  limits, interrupts that %s: %u crossings; worst until acted on: %.1f ms with a polled trip reached, %.1f with any trip, %.1f under load, "
              "%.1f ms at rest; %u never read; %.1f sweeps/s; path off %u of %u (Step 89, 95 C: %.1f ms)\n", names[unsigned(path)],
              crossings[0] + crossings[1] + crossings[2] + crossings[3], worst[0] / 1e6, worst[1] / 1e6, worst[2] / 1e6, worst[3] / 1e6, unread,
              perSecond(sweeps, seeds * span), off, seeds, old / 1e6);
  CHECK(seeds < 16 || (crossings[0] > 20 && crossings[1] > 100 && crossings[2] > 100));
  CHECK(old > 5 * kMs && old <= kToday + kMs);
  switch (path) {
    case World::Path::works:
      for (const uint64_t t : worst) CHECK(t <= 2 * kMs);
      CHECK(!unread && crossings[3] > 5);
      break;
    case World::Path::spurious:                            // it may be taken for a crossing: the window is then one trip too high
      CHECK(worst[0] <= 5 * kMs + kPass && worst[1] <= 56250 * kUs + kPass && worst[2] <= 56250 * kUs + kPass && worst[3] <= 56250 * kUs + kPass);
      break;
    case World::Path::late:
      for (const uint64_t t : worst) CHECK(t <= 47 * kMs);
      break;
    case World::Path::lost:
      CHECK(worst[0] <= 5 * kMs + kPass);
      CHECK(worst[1] <= 56250 * kUs + kPass);
      CHECK(worst[2] <= kToday + kPass);
      CHECK(worst[3] <= kRestBound + kPass);              // no core at work: the accepted case (docs/drivers/thermal.md 13.6)
      break;
  }
}
// The worst case itself: a core starts, a zone runs from 60 C at 220 C/s, and its interrupt does not come (nobody knows yet). 95 C has
// to be acted on within what Step 89's 100 ms sweep gave, at every phase, and no hotter.
static void testLostRamp()
{
  uint64_t worst = 0, old = 0;
  int32_t hottest = 0, oldHottest = 0;
  for (unsigned phase = 0; phase < 400; ++phase) {
    World w(5000 + phase, false);
    const uint64_t load = nowNs() + 1500 * kMs + w.rng() % 5000000 * kUs, heat = load + w.rng() % 250 * kMs;
    const unsigned cpu = w.rng() % kCores, d = cpu >= 6, zone = kMap[d].cpuFirst + w.rng() % (kMap[d].cpuLast - kMap[d].cpuFirst + 1);
    const int32_t from = 600 + int32_t(w.rng() % 250);
    w.work(cpu, load, load + 2 * kSec);
    uint64_t crossed = 0, acted = 0, oldNext = nowNs() + w.rng() % 100000 * kUs, oldActed = 0;
    int32_t actedAt = 0, oldActedAt = 0;
    w.script = [&](uint64_t at) {
      if (at < load) return;
      for (auto &k : w.model.ctl) k.deliver = false;
      const int32_t t = at < heat ? from : std::min(1250, from + int32_t((at - heat) * 22 / (10 * kMs)));
      w.model.ctl[d].temp[zone] = t;
      if (!crossed && t >= 950) crossed = at;
      if (at >= oldNext) {
        if (crossed && !oldActed) oldActed = at, oldActedAt = t;
        oldNext = at + (t >= 850 ? 5 * kMs : 100 * kMs + w.rng() % 12501 * kUs);
      }
    };
    w.onSweep = [&](Sweep) {
      if (!acted && w.thermal->monitor_.deci(d, zone) >= 950) acted = nowNs(), actedAt = w.thermal->monitor_.deci(d, zone);
      if (acted) CHECK(w.thermal->governor_[d].limit() < 15 && w.thermal->governor_[d].ladderTripped());
    };
    w.go(heat - nowNs() + 400 * kMs);
    CHECK(crossed && acted && oldActed);
    worst = std::max(worst, acted - crossed);
    old = std::max(old, oldActed - crossed);
    hottest = std::max(hottest, actedAt);
    oldHottest = std::max(oldHottest, oldActedAt);
  }
  std::printf("  95 C at 220 C/s, interrupt lost, 400 phases: acted on after at most %.1f ms at %.1f C (Step 89: %.1f ms, %.1f C)\n", worst / 1e6,
              hottest / 10.0, old / 1e6, oldHottest / 10.0);
  CHECK(worst <= kToday + kPass && hottest <= 950 + 112 * 22 / 10 + 10);
}

// piano-cpufreq=2: the fixed level (the cap, here the top: above 2.5 GHz) with the ladder under it; the scheduler's callbacks only
// count. Load is no event there.
static void fixedMode(World &w)
{
  PianoThermal &t = *w.thermal;
  gArgs.cpufreq = 2;
  t.governing_ = false;
  t.schedutil_ = false;
  for (unsigned d = 0; d < kDomains; ++d) {
    GovernorConfig gc;
    gc.stepMs = 5;
    t.governor_[d].init(CpuMode::fixed, gc, kOpp[d], 16, d ? 13 : 15, 15);
    t.governor_[d].bindZones(&t.zoneReadings_[d]);
  }
}

// Review P1-2: the fixed level heats a cluster and its interrupt does not come (nobody knows yet). The guard runs whenever load is no
// event, so 95 C is acted on as in the governor's worst case (testLostRamp). Step 89's fixed level over the same temperatures: its
// 5 s rest poll below 70 C, 5 ms from 70 C above 2.5 GHz.
static void testFixedRamp()
{
  uint64_t worst = 0, oldCool = 0, oldWarm = 0;
  int32_t hottest = 0;
  for (unsigned phase = 0; phase < 200; ++phase) {
    World w(5600 + phase, false);
    fixedMode(w);
    const uint64_t heat = nowNs() + 1500 * kMs + w.rng() % 5000000 * kUs;
    const unsigned d = phase % 2, zone = kMap[d].cpuFirst + w.rng() % (kMap[d].cpuLast - kMap[d].cpuFirst + 1);
    const int32_t from = 600 + int32_t(w.rng() % 250);
    uint64_t crossed = 0, acted = 0, oldNext = nowNs() + (from >= 700 ? 0 : w.rng() % 5000 * kMs), oldActed = 0;
    int32_t actedAt = 0;
    w.script = [&](uint64_t at) {
      if (at >= heat - 200 * kMs)
        for (auto &k : w.model.ctl) k.deliver = false;
      const int32_t t = at < heat ? from : std::min(1250, from + int32_t((at - heat) * 22 / (10 * kMs)));
      w.model.ctl[d].temp[zone] = t;
      if (!crossed && t >= 950) crossed = at;
      if (at >= oldNext) {
        if (crossed && !oldActed) oldActed = at;
        oldNext = at + (t >= 700 ? 5 * kMs : 5000 * kMs + w.rng() % 625001 * kUs);
      }
    };
    w.onSweep = [&](Sweep) {
      if (!acted && w.thermal->monitor_.deci(d, zone) >= 950) acted = nowNs(), actedAt = w.thermal->monitor_.deci(d, zone);
      if (acted) CHECK(w.thermal->governor_[d].limit() < 15 && w.thermal->governor_[d].ladderTripped());
    };
    w.go(heat - nowNs() + 6 * kSec);
    CHECK(crossed && acted && oldActed && !w.thermal->loadEvents_);
    worst = std::max(worst, acted - crossed);
    hottest = std::max(hottest, actedAt);
    (from >= 700 ? oldWarm : oldCool) = std::max(from >= 700 ? oldWarm : oldCool, oldActed - crossed);
  }
  std::printf("  the fixed level, 95 C at 220 C/s, interrupt lost, 200 phases: acted on after at most %.1f ms at %.1f C (Step 89's fixed level: "
              "%.1f ms from under 70 C, %.1f ms from 70 C up)\n", worst / 1e6, hottest / 10.0, oldCool / 1e6, oldWarm / 1e6);
  CHECK(worst <= kToday + kPass && hottest <= 950 + 112 * 22 / 10 + 10);
}

// The one case that is slower than Step 89: no core at work, something else heats a zone, and the interrupts are lost. The rest sweep
// sees it within its second; the heartbeats find the dead lines within four rounds, and then the guard runs for good.
static void testLostAtRest()
{
  uint64_t worst = 0, worstLater = 0, noticed = 0;
  for (unsigned seed = 0; seed < 40; ++seed) {
    World w(7000 + seed);
    const uint64_t dead = nowNs() + 2 * kSec + w.rng() % 5000 * kMs;
    const unsigned c = 2 + w.rng() % 2, z = w.rng() % kMap[c].count;
    const bool allDead = seed % 2;                         // or only that controller's line
    uint64_t start = dead + w.rng() % 30000 * kMs, crossed = 0, knownAt = 0;
    bool known = false;
    w.script = [&](uint64_t at) {
      if (at >= dead)
        for (unsigned k = 0; k < kControllers; ++k)
          if (allDead || k == c) w.model.ctl[k].deliver = false;
      if (!knownAt && at >= dead && !w.machine.trusted()) knownAt = at;
      const int32_t t = at < start ? 500 : std::min(1000, 500 + int32_t((at - start) / (10 * kMs)));   // 10 C/s
      w.model.ctl[c].temp[z] = t;
      if (!crossed && t >= 850) crossed = at, known = knownAt != 0;
    };
    w.onSweep = [&](Sweep) {
      if (!crossed || w.thermal->monitor_.deci(c, z) < 850) return;
      uint64_t &most = known ? worstLater : worst;
      most = std::max(most, nowNs() - crossed);
      CHECK(w.thermal->policy_.state() == State::warm);
      crossed = 0;
      start = ~0ull;
      w.end = nowNs();
    };
    w.go(60 * kSec);
    if (knownAt) noticed = std::max(noticed, knownAt - dead);
  }
  std::printf("  no core at work, interrupts lost: acted on after at most %.2f s; %.1f ms once the dead line is known (found within %.1f s)\n",
              worst / 1e9, worstLater / 1e6, noticed / 1e9);
  CHECK(worst > 100 * kMs && worst <= kRestBound + kPass && worstLater && worstLater <= kToday + kPass);
  CHECK(noticed && noticed <= 4 * 5625 * kMs + 100 * kMs);
}

// Review P1-4 (d), the case the lead accepts: an interrupt line that died within its detection window, a heat source with no
// activity signal (no core, GPU, charging or boost), everything else idle; 10 C/s from 83 C. Policy's 85 C on a zone that only
// Policy reads or on a CPU zone: the rest sweep reads it within its second (no leeway: PianoPower's exact deadline is with it);
// the CPU zone's 95 C ladder comes after the 85 C trip has started the 50 ms guard.
static void testResidual()
{
  uint64_t worst[3] = {}, sum[3] = {};
  unsigned n[3] = {}, known = 0;
  for (unsigned phase = 0; phase < 400; ++phase) {
    World w(7600 + phase, false);
    const unsigned kind = phase % 2;
    const unsigned c = kind ? phase / 2 % 2 : 2 + phase / 2 % 2;
    const unsigned z = kind ? kMap[c].cpuFirst + w.rng() % (kMap[c].cpuLast - kMap[c].cpuFirst + 1) : w.rng() % kMap[c].count;
    const uint64_t dead = nowNs() + 1500 * kMs + w.rng() % 3000 * kMs, start = dead + w.rng() % 2000 * kMs;
    uint64_t crossed = 0, acted = 0, crossed95 = 0, acted95 = 0;
    bool trusted = true;
    w.script = [&](uint64_t at) {
      if (at >= dead)
        for (auto &k : w.model.ctl) k.deliver = false;
      const int32_t t = at < start ? 830 : std::min(1100, 830 + int32_t((at - start) / (10 * kMs)));   // 10 C/s
      w.model.ctl[c].temp[z] = t;
      if (!crossed && t >= 850) crossed = at, trusted = w.machine.trusted();
      if (!crossed95 && t >= 950) crossed95 = at;
    };
    w.onSweep = [&](Sweep) {
      const int32_t d = w.thermal->monitor_.deci(c, z);
      if (crossed && !acted && d >= 850) {
        acted = nowNs();
        CHECK(w.thermal->policy_.state() >= State::warm);
        if (!kind) w.end = nowNs();
      }
      if (kind && crossed95 && !acted95 && d >= 950) {
        acted95 = nowNs();
        CHECK(w.thermal->governor_[c].limit() < 15 && w.thermal->governor_[c].ladderTripped());
        w.end = nowNs();
      }
    };
    w.go(30 * kSec);
    CHECK(crossed && acted && (!kind || acted95));
    if (!trusted) {
      ++known;
      continue;
    }
    const uint64_t took[2] = {acted - crossed, acted95 - crossed95};
    for (unsigned k = 0; k < 1u + kind; ++k) {
      const unsigned i = k ? 2 : kind;
      worst[i] = std::max(worst[i], took[k]);
      sum[i] += took[k];
      ++n[i];
    }
  }
  std::printf("  the accepted case, 400 phases (%u with the line already known dead): 85 C acted on after at most %.1f ms (mean %.0f) on a "
              "zone only Policy reads, %.1f ms (mean %.0f) on a CPU zone; its 95 C ladder after at most %.1f ms\n", known, worst[0] / 1e6,
              sum[0] / 1e6 / std::max(1u, n[0]), worst[1] / 1e6, sum[1] / 1e6 / std::max(1u, n[1]), worst[2] / 1e6);
  CHECK(n[0] > 100 && n[1] > 100 && worst[0] > 900 * kMs && worst[1] > 900 * kMs);
  CHECK(worst[0] <= kRestBound + kPass && worst[1] <= kRestBound + kPass && worst[2] <= kToday + kPass);
}

// Review P1-4 (c): charging is work. With 1.5 A into the pack the guard runs at rest, so a zone that passes 85 C on a line that
// died unnoticed is acted on as under load; the guard ends within PianoPower's second and its first period once the current falls
// under 50 mA (a taper between 50 and 100 mA keeps it).
static void testCharging()
{
  uint64_t worst = 0;
  unsigned measured = 0;
  for (unsigned phase = 0; phase < 40; ++phase) {
    World w(7900 + phase, false);
    gBoard.packMa = 1500;
    const unsigned c = 2 + phase % 2, z = w.rng() % kMap[c].count;
    const uint64_t dead = nowNs() + 1500 * kMs + w.rng() % 3000 * kMs, start = dead + w.rng() % 2000 * kMs;
    uint64_t crossed = 0, acted = 0;
    bool trusted = true;
    w.script = [&](uint64_t at) {
      if (at >= dead)
        for (auto &k : w.model.ctl) k.deliver = false;
      const int32_t t = at < start ? 830 : std::min(900, 830 + int32_t((at - start) / (10 * kMs)));   // 10 C/s
      w.model.ctl[c].temp[z] = t;
      if (!crossed && t >= 850) crossed = at, trusted = w.machine.trusted();
    };
    w.onSweep = [&](Sweep) {
      if (!crossed || acted || w.thermal->monitor_.deci(c, z) < 850) return;
      acted = nowNs();
      CHECK(w.thermal->policy_.state() >= State::warm);
      w.end = nowNs();
    };
    w.go(30 * kSec);
    CHECK(crossed && acted);
    if (!trusted) continue;
    worst = std::max(worst, acted - crossed);
    ++measured;
  }
  // the guard's own time: on with the current, off after it
  World w(7950, false);
  const uint64_t t0 = nowNs(), on = t0 + 3 * kSec, taper = on + 10 * kSec, off = taper + 5 * kSec;
  unsigned guards[3] = {};
  uint64_t lastGuard = 0;
  w.script = [&](uint64_t at) { gBoard.packMa = at < on ? -150 : at < taper ? 1500 : at < off ? 70 : 20; };
  w.onSweep = [&](Sweep why) {
    if (why != Sweep::guard) return;
    const uint64_t at = nowNs();
    ++guards[at < on ? 0 : at < off ? 1 : 2];
    lastGuard = at;
  };
  w.go(25 * kSec);
  std::printf("  charging, interrupts lost, 40 phases (%u not yet known dead): 85 C acted on after at most %.1f ms; %.1f guard sweeps/s "
              "while charging, the last %.0f ms after the current fell\n", measured, worst / 1e6, guards[1] / 15.0, lastGuard > off ? (lastGuard - off) / 1e6 : 0.0);
  CHECK(measured > 20 && worst <= kToday + kPass);
  CHECK(guards[0] == 0 && guards[1] >= 15 * 8 && guards[2] && lastGuard <= off + kSec + 113 * kMs);
}

// Review P1-4 (b): the GPU starts with no core at work. Its first DCVS window shows the load after 100 ms; gpu-votes-follow's CPU
// input calls in every 200 ms from the DCVS thread while the GPU runs (piano-thermal-cpu-mhz: gpuWorkNotice), and the first such
// call that sees the load kicks the thread, and the guard is in force from that pass (its first sweep 50 ms on, or a sweep sooner).
// Without the follow, the next rest sweep's pass sees the load. A GPU under the work line (150 per mille) kicks nobody.
static void testGpuStart()
{
  uint64_t worst[2] = {};
  for (unsigned phase = 0; phase < 40; ++phase) {
    World w(8100 + phase, false);
    const bool follow = phase % 2;
    const uint64_t t0 = nowNs(), light = t0 + 2 * kSec, start = light + 3 * kSec + w.rng() % 1000 * kMs;
    uint64_t call = t0 + w.rng() % 200 * kMs, first = 0;
    unsigned lightKicks = 0, before = 0;
    w.script = [&](uint64_t at) {
      gGpuLoad = at < light ? 0 : at < start ? 150 : at >= start + 100 * kMs ? 600 : 150;
      if (at >= call) {
        call = at + 200 * kMs;
        if (follow && at >= light) {
          const uint32_t epoch = gEpoch.load();
          gpuWorkNotice(at / kMs);
          lightKicks += at < start && gEpoch.load() != epoch;
        }
      }
      if (at < start) before = swept(Sweep::guard);
    };
    bool guarded = false;
    w.onPass = [&] {
      if (nowNs() >= start && !first && gSensorPeriodMs <= SweepClock::kGuardMs) first = nowNs();
      if (first && nowNs() >= first + 170 * kMs) guarded |= swept(Sweep::guard) > before, w.end = nowNs();   // 50 ms, or 100 after a rest sweep
    };
    w.go(start - nowNs() + 3 * kSec);
    CHECK(first && guarded && !lightKicks && !before);
    worst[follow] = std::max(worst[follow], first - start);
  }
  std::printf("  the GPU starts, no core at work: the guard in force after at most %.1f ms with gpu-votes-follow's calls, %.1f ms without\n",
              worst[1] / 1e6, worst[0] / 1e6);
  CHECK(worst[1] <= 100 * kMs + 200 * kMs + kMs + kPass && worst[0] <= kRestBound + kPass);
}

// The GPU at work and no core: the guard runs, so a zone beside it that passes its trip on a dead line is acted on as before. The
// guard ends with the GPU's work.
static void testLostUnderGpu()
{
  uint64_t worst = 0;
  for (unsigned seed = 0; seed < 40; ++seed) {
    World w(7500 + seed);
    const uint64_t dead = nowNs() + 2 * kSec, work = dead + w.rng() % 5000 * kMs, start = work + 5 * kSec + 700 * kMs + w.rng() % 500 * kMs;
    const unsigned c = 3, z = w.rng() % kMap[c].count;     // nothing there but Policy reads
    const int32_t passive = passiveOf(kMap[c].sensors[z]);
    uint64_t crossed = 0, acted = 0;
    unsigned guards = 0;
    w.script = [&](uint64_t at) {
      gGpuLoad = at >= work && !acted ? 900 : 0;
      if (at >= dead) w.model.ctl[c].deliver = false;
      const int32_t t = at < start || acted ? 500 : 500 + int32_t((at - start) / (2 * kMs));   // 50 C/s
      w.model.ctl[c].temp[z] = t;
      if (!crossed && t >= passive) crossed = at;
    };
    w.onSweep = [&](Sweep why) {
      if (crossed && !acted && w.thermal->monitor_.deci(c, z) >= passive) {
        acted = nowNs();
        worst = std::max(worst, acted - crossed);
        CHECK(w.thermal->policy_.state() >= State::passive);
      }
      guards += acted && nowNs() > acted + kSec && why == Sweep::guard;
    };
    w.go(start - nowNs() + 4 * kSec);
    CHECK(acted);
    if (w.machine.trusted()) CHECK(!guards);
  }
  std::printf("  the GPU at work, no core, interrupts lost: a passive trip acted on after at most %.1f ms\n", worst / 1e6);
  CHECK(worst && worst <= 6 * kMs + kPass);                // the warm trip under it brought the 50 ms guard, the approach the 5 ms sweeps
}

// The ladder over the trip: the same steps as Step 89's worker took over the same temperatures, both reading every 5 ms.
static void testLadder()
{
  unsigned down[2] = {}, up[2] = {}, clears[2] = {}, higher = 0;
  uint64_t over = 0;
  for (unsigned seed = 0; seed < 12; ++seed) {
    World w(9000 + seed);
    auto old = std::make_unique<Governor[]>(kDomains);
    auto monitor = std::make_unique<Monitor>();
    auto zones = std::make_unique<ZoneReadings[]>(kDomains);
    GovernorConfig gc;
    gc.stepMs = 5;
    gc.riseMs = 100;
    for (unsigned d = 0; d < kDomains; ++d) old[d].init(CpuMode::govern, gc, kOpp[d], 16, d ? 13 : 15, 0), old[d].bindZones(&zones[d]);
    const uint64_t t0 = nowNs() + kSec;
    uint64_t next = nowNs(), overSince = 0;
    double t = 800, slope = 0;
    w.script = [&](uint64_t at) {
      if (at < t0) return;
      if ((at - t0) / kMs % 250 == 0) {                    // smooth ramps between 80 and 101 C, each long enough to take steps
        const double target = 800 + double(w.rng() % 211);
        slope = (target - t) / 250;
        for (unsigned i = 0; i < 2; ++i) w.work(i ? 6 : 1, at, at + 250 * kMs);
      }
      t += slope;
      for (unsigned d = 0; d < kDomains; ++d) w.model.ctl[d].temp[kMap[d].cpuFirst] = int32_t(t);
      if (at >= next) {
        monitor->poll(kIo);
        const ClusterTrips trips = w.thermal->junctionTrips_;
        const ThermalInput in[2] = {clusterThermal(*monitor, 0, trips, false, &zones[0]), clusterThermal(*monitor, 1, trips, false, &zones[1])};
        for (unsigned d = 0; d < kDomains; ++d) old[d].thermal(in[d], at / kMs);
        bool limited = false;
        for (unsigned d = 0; d < kDomains; ++d) limited |= old[d].limit() < 15;
        next = at + (t >= 850 || limited ? 5 * kMs : 100 * kMs + w.rng() % 12501 * kUs);
      }
      if (t >= 950 && !overSince) overSince = at;
      if (t < 950) overSince = 0;
      if (overSince && at - overSince > 10 * kMs) {
        ++over;
        for (unsigned d = 0; d < kDomains; ++d) higher += w.thermal->governor_[d].limit() > old[d].limit() + 1u;
      }
    };
    w.go(60 * kSec);
    for (unsigned d = 0; d < kDomains; ++d) {
      down[0] += old[d].ladderDown(), up[0] += old[d].ladderUp(), clears[0] += old[d].ladderClears();
      down[1] += w.thermal->governor_[d].ladderDown(), up[1] += w.thermal->governor_[d].ladderUp(), clears[1] += w.thermal->governor_[d].ladderClears();
    }
  }
  std::printf("  ladder over the trip: %u down, %u up, %u clears (Step 89's timing: %u, %u, %u); more than one level above it in %u of %llu ms\n", down[1],
              up[1], clears[1], down[0], up[0], clears[0], higher, (unsigned long long)over);
  CHECK(down[0] > 300 && down[1] * 100 >= down[0] * 97 && down[1] * 100 <= down[0] * 110);
  CHECK(clears[1] * 100 >= clears[0] * 95 && clears[1] * 100 <= clears[0] * 105 && higher * 200 < over);
}

// System sleep: the lower interrupts masked, the upper ones kept; what crossed meanwhile is in the first pass after the wake, which
// reads the sensors, arms every window again and has every controller answer.
static void testSleep()
{
  for (unsigned seed = 0; seed < 12; ++seed) {
    World w(11000 + seed);
    const uint64_t t0 = nowNs();
    unsigned naps = 0, sweepsAtSleep = 0;
    uint64_t wokeAt = 0, beats = 0, lateSweep = 0;
    int32_t asleepAt = 0;
    bool limitedBefore = false;
    w.asleep = [&] {
      ++naps;
      limitedBefore = w.thermal->governor_[1].limit() < 15;   // a ladder that an earlier 95 C stepped down climbs back sweep by sweep
      asleepAt = 400 + int32_t(w.rng() % 700);             // it wakes with this zone at 40 .. 110 C
      w.model.ctl[1].temp[2] = asleepAt;
      for (unsigned c = 0; c < kControllers && w.masked; ++c) CHECK((w.model.ctl[c].mask & lowerIntBits(kMap[c].count)) == lowerIntBits(kMap[c].count));
      w.run(nowNs() + (100 + w.rng() % (naps % 4 ? 3000 : 60000)) * kMs, nullptr);
      sweepsAtSleep = w.sweeps;
      beats = w.machine.beats();
      wokeAt = nowNs();
    };
    uint64_t next = t0 + 3 * kSec;
    w.script = [&](uint64_t at) {
      if (at < next) return;
      next = at + (2000 + w.rng() % 9000) * kMs;
      w.thermal->sleepWanted_ = true;
      irq::hookKick();                                     // setPowerState
    };
    w.onSweep = [&](Sweep why) {
      if (!wokeAt) return;
      CHECK(why == Sweep::start && w.sweeps == sweepsAtSleep + 1);
      lateSweep = std::max(lateSweep, nowNs() - wokeAt);
      const Monitor &m = w.thermal->monitor_;
      CHECK(m.deci(1, 2) == asleepAt);
      if (asleepAt >= 950 || !limitedBefore) CHECK((w.thermal->governor_[1].limit() < 15) == (asleepAt >= 950));
      const trips::Window win = w.machine.armedWindow(1, 2);
      CHECK(asleepAt > win.low && (asleepAt < win.high || w.machine.unexplained() || irq::hookPending() || gModel->ctl[1].events));
      if (w.machine.rest()) CHECK(w.machine.beats() == beats + kControllers);
      wokeAt = 0;
    };
    w.go(120 * kSec);
    CHECK(naps >= 5 && lateSweep < kMs && w.machine.live() && w.machine.misses() == 0);
    for (unsigned c = 0; c < kControllers; ++c)
      if (w.machine.rest()) CHECK((w.model.ctl[c].mask & ourBits(kMap[c].count)) == 0);
  }
}

// The registry: a trip reached or left shows within 100 ms, any controller's hottest within 1 C and a second of the sweep that read it.
static void testPublish()
{
  World w(13);
  w.lateness = 1;                                        // every timer at the end of its leeway
  Watch watch(w);
  uint64_t next = nowNs(), changedAt = 0, worst = 0;
  unsigned stale = 0;
  w.script = [&](uint64_t at) {
    if (at >= next) {
      w.work(w.rng() % kCores, at, at + (50 + w.rng() % 1500) * kMs);
      next = at + (500 + w.rng() % 6000) * kMs;
    }
    watch.step(at);
  };
  w.onPass = [&] {
    const PianoThermal &t = *w.thermal;
    const uint64_t now = nowNs();
    if (t.reached_.changes() == t.shownChanges_) {
      if (changedAt) worst = std::max(worst, w.shown.at > changedAt ? w.shown.at - changedAt : 0);
      changedAt = 0;
    } else if (!changedAt) {
      changedAt = now;
    }
    if (now - w.shown.at > 1100 * kMs)
      for (unsigned c = 0; c < kControllers; ++c) {
        int32_t d;
        unsigned s;
        if (t.monitor_.hottest(c, d, s)) stale += d - w.shown.hottest[c] >= 10 || w.shown.hottest[c] - d >= 10;
      }
  };
  constexpr uint64_t span = 120 * kSec;
  w.go(span);
  std::printf("  registry: %.1f updates/s; a changed trip shows after at most %.0f ms\n", perSecond(w.shown.writes, span), worst / 1e6);
  CHECK(w.shown.writes > 60 && perSecond(w.shown.writes, span) <= 10.5 && worst <= 102 * kMs && !stale);
}

// The interrupts off (piano-thermal-irq=0): Step 89's 100 ms sweep all the time, 50 ms while a trip is reached, 5 ms from 10 C under
// a polled trip; every limit within today's bound.
static void testNoInterrupts()
{
  uint64_t worst[4] = {};
  unsigned crossings = 0;
  for (unsigned seed = 0; seed < 8; ++seed) {
    World w(14000 + seed);
    gIrqOn = false;
    Watch watch(w);
    uint64_t next = nowNs();
    w.script = [&](uint64_t at) {
      if (at >= next) {
        const uint64_t run = (20 + w.rng() % 600) * kMs;
        w.work(w.rng() % kCores, at, at + run);
        next = at + run + w.rng() % 2000 * kMs;
      }
      watch.step(at);
    };
    w.onSweep = [&](Sweep) { watch.read(); };
    w.go(30 * kSec);
    for (unsigned k = 0; k < 4; ++k) worst[k] = std::max(worst[k], watch.worst[k]), crossings += watch.crossings[k];
    CHECK(!gIrqTrusted && !swept(Sweep::rest) && !swept(Sweep::irq));
  }
  std::printf("  without the interrupts: %u crossings, worst %.1f / %.1f / %.1f / %.1f ms\n", crossings, worst[0] / 1e6, worst[1] / 1e6, worst[2] / 1e6,
              worst[3] / 1e6);
  CHECK(crossings > 100 && worst[0] <= 5 * kMs + kPass && worst[1] <= 56250 * kUs + kPass && worst[2] <= kToday + kPass && worst[3] <= kToday + kPass);
}

// Without the callbacks (machdep.piano_cpufreq_schedutil=0): the polled governor, 100 ms at rest, 5 ms from the pass that a load event
// brings; the guard always on.
static void testPolledGovernor()
{
  World w(15);
  const uint64_t from = nowNs() + 5 * kSec + 37 * kMs;
  w.work(1, from, from + kSec);
  __atomic_store_n(&gSchedutil, 0u, __ATOMIC_RELEASE);
  w.thermal->schedutil_ = false;
  unsigned first = 0, rest = 0, busy = 0;
  uint64_t firstVote = 0;
  w.onPass = [&] {
    if (nowNs() < from - 4 * kSec) first = w.thermal->loadSamples_;   // it starts at the active tick
    else if (nowNs() < from) rest = w.thermal->loadSamples_;
    else if (nowNs() < from + kSec) busy = w.thermal->loadSamples_;
    for (const Vote &v : gVotes)
      if (v.at >= from && v.peak > cpuicc::Demand().peak() && !firstVote) firstVote = v.at - from;
  };
  w.go(8 * kSec);
  std::printf("  the polled governor: %.1f load samples/s at rest, %u in a second of load, first DDR vote after %.1f ms\n", (rest - first) / 4.0, busy - rest, firstVote / 1e6);
  CHECK(rest - first >= 36 && rest - first <= 41 && busy - rest >= 170 && busy - rest <= 201 && firstVote && firstVote <= 40 * kMs);
  CHECK(swept(Sweep::guard) >= 70 && !swept(Sweep::rest) && gLoadPeriodMs);
}

// The boot boost's own back-off (88 / 90 C) has its trips while it lasts, polled, and they go with it.
static void testBootBoost()
{
  World w(16);
  PianoThermal &t = *w.thermal;
  t.boostEndNs_ = nowNs() + 20 * kSec;
  t.boostBackoff_.stepDeci = 880;
  t.boostBackoff_.endDeci = 900;
  const uint64_t t0 = nowNs();
  bool window = false, polled = false, gone = false;
  w.script = [&](uint64_t at) {
    const uint64_t ms = (at - t0) / kMs;
    w.model.ctl[0].temp[kMap[0].cpuFirst] = ms < 3000 ? 860 : ms < 6000 ? 885 : ms < 9000 ? 700 : 600;
    if (ms > 2000 && ms < 3000) window |= w.machine.armedWindow(0, kMap[0].cpuFirst).high == 880;
    if (ms > 4000 && ms < 6000) polled |= gSensorPeriodMs == 5;
    if (ms > 21000) gone |= w.machine.armedWindow(0, kMap[0].cpuFirst).high == 850 && gSensorPeriodMs == SweepClock::kRestMs;
  };
  w.go(30 * kSec);
  CHECK(window && polled && gone);
}

// The hot knob moves under a zone that sits still: the windows follow in that pass and the ladder acts on the next reading.
static void testLimitMoves()
{
  World w(17);
  const uint64_t t0 = nowNs(), at0 = t0 + 7300 * kMs;
  const unsigned z = kMap[1].cpuFirst;
  uint64_t acted = 0;
  w.script = [&](uint64_t at) {
    w.model.ctl[1].temp[z] = 846;
    if (at >= at0 && gCpuHotC == 95) {
      CHECK(w.machine.armedWindow(1, z) == (trips::Window{trips::kMinDeci, 850}));
      gCpuHotC = 84;                                       // machdep.piano_cpufreq_hot, or the power state's row
      w.thermal->kick();
    }
  };
  w.onPass = [&] {
    if (nowNs() >= at0 && !acted && w.thermal->governor_[1].limit() < 15) acted = nowNs();
  };
  w.go(8 * kSec);
  CHECK(acted && acted - at0 <= 6 * kMs);
  CHECK(w.machine.armedWindow(1, z).high >= 850 && w.machine.armedWindow(1, z).low == sensorRelease(kMap[1].sensors[z], w.thermal->junctionTrips_) - 1);
}

// The 105 C state through the pass's own functions: a zone at 101 C at full speed; the trip is 95 C, its window armed and the ladder
// moving in the pass that sees a condition gone, between sweeps too.
static void testCoolState()
{
  void (*const leave[])(PianoThermal &) = {
      [](PianoThermal &t) { t.cpuPolicy_.highNow = false; },
      [](PianoThermal &) { gBoard.source = PowerSource::battery; },
      [](PianoThermal &) { gBoard.strong = false; },
      [](PianoThermal &) { gBoard.packMilli = 45000; },
      [](PianoThermal &) { gBoard.adcValid = gBoard.packValid = false; },
  };
  for (unsigned i = 0; i < sizeof leave / sizeof leave[0]; ++i) {
    World w(40 + i);
    const uint64_t t0 = nowNs(), at0 = t0 + 3300 * kMs;
    const unsigned z = kMap[1].cpuFirst;
    gCpuHotC = 105;
    uint64_t left = 0, tripped = 0, acted = 0;
    bool full = false;
    w.script = [&](uint64_t at) {
      w.model.ctl[1].temp[z] = 1010;
      if (at >= at0 && !left) {
        full = w.thermal->junctionTrips_.hotDeci == 1050 && w.thermal->governor_[1].limit() == 15 && gJunctionTripDeci == 1050 &&
            w.machine.armedWindow(1, z).high == 1050;
        left = at;
        leave[i](*w.thermal);
        w.thermal->kick();
      }
    };
    w.onPass = [&] {
      if (!left) return;
      if (!tripped && w.thermal->junctionTrips_.hotDeci == 950) tripped = nowNs();
      if (!acted && w.thermal->governor_[1].limit() < 15) acted = nowNs();
    };
    w.go(6 * kSec);
    // The power source, the charger and PianoPower's battery are read once a second; the mode is in the next pass.
    const uint64_t bound = i < 1 ? 6 * kMs : 1006 * kMs;
    CHECK(full && tripped && acted);
    CHECK(tripped - left <= bound && acted - tripped <= 1 * kMs);
    CHECK(gJunctionTripDeci == 950 && w.thermal->governor_[1].limit() == 0);   // 101 C is over the 95 C trip's backstop
  }
  // A skin at 46 C or without a reading ends cool recovery alone: 105 C and the top level stay.
  for (const perf::Skin skin : {perf::Skin{true, 46000, perf::kSkinMask}, perf::Skin{}}) {
    World w(50);
    const uint64_t at0 = nowNs() + 3300 * kMs;
    const unsigned z = kMap[1].cpuFirst;
    gCpuHotC = 105;
    unsigned seen = 0, wrong = 0;
    w.script = [&](uint64_t at) {
      w.model.ctl[1].temp[z] = 1010;
      if (at >= at0) w.thermal->skin_ = skin;
    };
    w.onPass = [&] {
      if (w.thermal->junctionTrips_.coolRecovery || nowNs() < at0) return;
      ++seen;
      wrong += w.thermal->junctionTrips_.hotDeci != 1050 || w.thermal->governor_[1].limit() != 15;
    };
    w.go(6 * kSec);
    CHECK(seen >= 25 && !wrong && gJunctionTripDeci == 1050);
  }
}

// Back into High Power within the 10 s that the power source is read at outside the state: unplugged meanwhile, no pass takes the trip
// to 105 C on what was read before; plugged in all along, it is 105 C again within a second.
static void testCoolPower()
{
  unsigned old = 0;
  uint64_t longest = 0;
  for (const bool unplug : {true, false})
    for (unsigned i = 0; i < 40; ++i) {
      World w(60 + i);
      PianoThermal &t = *w.thermal;
      const uint64_t t0 = nowNs(), out = t0 + 3 * kSec + w.rng() % 1000 * kMs, pull = out + 1100 * kMs + w.rng() % 400 * kMs,
                     back = pull + 100 * kMs + w.rng() % 7000 * kMs;
      gCpuHotC = 105;
      bool was = false, left = false, unplugged = false, returned = false, stale = false;
      uint64_t again = 0;
      unsigned wrong = 0;
      w.script = [&](uint64_t at) {
        if (at >= out && !left) {
          left = true;
          was = t.junctionTrips_.hotDeci == 1050;
          t.cpuPolicy_.highNow = false;
          t.kick();
        }
        if (at >= pull && !unplugged) unplugged = true, gBoard.source = unplug ? PowerSource::battery : PowerSource::external;
        if (at >= back && !returned) {
          returned = true;
          stale = t.power_ == PowerSource::external && t.acReleased_ && t.powerAtNs_ < pull;   // the thread knows nothing of it yet
          t.cpuPolicy_.highNow = true;
          t.kick();
        }
      };
      w.onPass = [&] {
        if (!returned || t.junctionTrips_.hotDeci != 1050) return;
        if (!again) again = nowNs();
        wrong += gBoard.source != PowerSource::external;
      };
      w.go(back - nowNs() + 15 * kSec);
      CHECK(was && !wrong && (unplug ? !again : again && again - back <= 1006 * kMs));
      old += unplug && stale;
      if (again) longest = std::max(longest, again - back);
      if (!unplug) CHECK(t.sourceReads_ <= 26);          // asked for once, then once a second: never on every pass
    }
  CHECK(old >= 20);                                       // the case was there
  std::printf("  back in High Power, 40 phases each: unplugged meanwhile (%u of 40 with the old reading still cached) never 105 C; plugged in, "
              "105 C again after at most %.1f ms\n", old, longest / 1e6);
}

// The boot argument piano-cpufreq-hot fills the whole row, 40 to 105 C; 0 keeps the compiled one, as no argument does.
static void testBootHot()
{
  struct Case { bool given; uint32_t value, strong, other; };
  for (const Case &c : {Case{false, 0, 105, 95}, Case{true, 0, 105, 95}, Case{true, 90, 90, 90}, Case{true, 105, 105, 105},
                        Case{true, 1, 40, 40}, Case{true, 118, 105, 105}, Case{true, 0xffffffffu, 105, 105}}) {
    CHECK(gCpuKnobs.replace("hot=105,95,95,95,95,95"));
    gBootHot = c.given ? &c.value : nullptr;
    readCpuKnobs();
    for (unsigned s = 0; s < knobs::kStates; ++s) {
      gCpuKnobs.select(perf::PowerState(s));
      CHECK(gCpuKnobs.effective(knobs::hot) == (s ? c.other : c.strong));
    }
  }
  gBootHot = nullptr;
}

// 125 C on a zone that only Policy watches: critical one second after it is reached, from readings 5 ms apart.
static void testCritical()
{
  for (const bool lost : {false, true}) {
    World w(18 + lost);
    const uint64_t from = nowNs() + 9 * kSec + w.rng() % 5000 * kMs;
    uint64_t reached = 0, halted = 0;
    w.script = [&](uint64_t at) {
      if (lost && at >= from)
        for (auto &k : w.model.ctl) k.deliver = false;
      if (at >= from - 100 * kMs && !w.cores[3].workTo) w.work(3, at, at + 10 * kSec);
      const int32_t t = at < from ? 600 : std::min(1255, 600 + int32_t((at - from) / (2 * kMs)));   // 50 C/s
      w.model.ctl[3].temp[2] = t;
      if (t >= 1250 && !reached) reached = at;
    };
    w.onPass = [&] {
      if (w.thermal->halted_ && !halted) halted = nowNs();
    };
    w.go(from - nowNs() + 4 * kSec);
    CHECK(reached && halted && halted - reached >= kSec && halted - reached <= 1008 * kMs);
    CHECK(gPd[0].set == 0 && gPd[1].set == 0);
  }
}

// Review P1-1 (12-23): a crossing whose interrupt comes in the middle of a step, after the step took the handler's records. apply()
// keeps it masked in the machine's inbox for the next step, and that step must come in the very next pass, an interrupt sweep, not at
// the next rest sweep (a zone that only Policy reads, at trusted rest: nothing else would read it).
static void testLateRecord()
{
  unsigned injected = 0, prompt = 0, moved = 0;
  uint64_t slowest = 0;
  for (unsigned seed = 0; seed < 24; ++seed) {
    World w(7700 + seed);
    const unsigned c = 2 + seed % 2, s = w.rng() % kMap[c].count;
    const uint64_t from = nowNs() + 3 * kSec + w.rng() % 6000 * kMs;
    uint64_t at = 0;
    unsigned irqBefore = 0, passAt = 0;
    bool armed = false, checked = false;
    gBeforeStep = [&] {
      if (armed || nowNs() < from || !w.machine.trusted() || w.machine.crossed() || w.machine.rest() == false) return;
      armed = true;
      w.model.locked = true;                               // it comes while the step holds the lock: after the step's take
      w.model.ctl[c].temp[s] = w.machine.armedWindow(c, s).high + 5;
      w.model.settle();
      at = nowNs();
      irqBefore = swept(Sweep::irq);
      passAt = w.passes;
    };
    w.onPass = [&] {
      if (!armed || checked || w.passes == passAt) return;   // the injection's own pass ends first
      checked = true;
      ++injected;
      prompt += swept(Sweep::irq) == irqBefore + 1;
      moved += w.machine.reached(c, s) != 0 && w.machine.armedWindow(c, s).high > w.model.ctl[c].temp[s];
      slowest = std::max(slowest, nowNs() - at);
      w.end = nowNs();
    };
    w.go(from - nowNs() + 8 * kSec);
  }
  std::printf("  a record taken in the middle of a step: %u of %u processed in the next pass (an interrupt sweep), %u windows moved; at most %.1f ms\n",
              prompt, injected, moved, slowest / 1e6);
  CHECK(injected == 24 && prompt == injected && moved == injected && slowest <= 2 * kMs);
}

// A sensor without a reading, a controller that lost its setup: seen by the guard or at the next sweep.
static void testLostReadings()
{
  World w(20);
  const uint64_t t0 = nowNs();
  bool guard = false, limited = false, other = false;
  uint64_t resetAt = 0;
  w.script = [&](uint64_t at) {
    const uint64_t ms = (at - t0) / kMs;
    w.model.ctl[0].valid[3] = ms < 8000 || ms > 12000;     // a CPU zone
    for (int32_t &d : w.model.ctl[0].temp) d = 400 + int32_t(w.rng() % 5);   // a reading that never falls would hold the ladder
    w.model.ctl[3].valid[2] = ms < 38000 || ms > 46000;    // one that only Policy reads
    if (ms > 8000 + 5700 && !resetAt) {
      resetAt = at;
      w.model.reset(2);
    }
  };
  w.onPass = [&] {
    const uint64_t ms = (nowNs() - t0) / kMs;
    if (ms > 43700 && ms < 46000) other |= gSensorPeriodMs == 100;
    if (ms > 13650 || ms < 8000) return;
    guard |= gSensorPeriodMs <= 100;
    limited |= w.thermal->governor_[0].limit() == 0;
  };
  w.go(60 * kSec);
  CHECK(other && gSensorPeriodMs == SweepClock::kRestMs);
  CHECK(guard && limited && w.thermal->governor_[0].limit() == 15);
  CHECK(w.machine.resets() == 1 && w.machine.trusted() && w.machine.live());
  CHECK((w.model.ctl[2].mask & ourBits(16)) == 0 && w.model.ctl[2].intEn == 7);
}

// ------------------------------------------------------------------------------------------------------------- real threads
// Eight cores' callbacks, the thread, kicks and the sysctl's reader, for ThreadSanitizer.
static void testThreads()
{
  gThreads = true;
  auto model = std::make_unique<Model>();
  auto machine = std::make_unique<Machine>();
  auto thermal = std::make_unique<PianoThermal>();
  gModel = model.get();
  gMachine = machine.get();
  gThermal = thermal.get();
  model->nowMs = 1;
  machine->configure(Config{});
  gCpuHotC = 95;
  gStop = false;
  thermal->start();
  std::vector<std::thread> threads;
  std::atomic<uint64_t> calls{0}, reads{0};
  for (unsigned cpu = 0; cpu < kCores; ++cpu)
    threads.emplace_back([&, cpu] {
      auto tasks = std::make_unique<Task[]>(3);
      for (unsigned i = 0; i < 3; ++i) tasks[i].data.perfctl_state = &tasks[i].load;
      perfcontrol_thread_data idle{PERFCONTROL_CLASS_IDLE, nullptr};
      std::mt19937 rng(cpu + 1);
      while (!gStop) {
        Task &t = tasks[rng() % 3];
        contextSwitch(CONTEXT_SWITCH, cpu, mach_absolute_time(), 0, &idle, &t.data, nullptr, nullptr);
        const unsigned quanta = nowNs() / (250 * kMs) % 2 && cpu % 3 == 0 ? 1 + rng() % 5 : 0;   // a quarter second of load on three cores
        for (unsigned i = 0; i < quanta; ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(8));
          stateUpdate(QUANTUM_EXPIRY, cpu, mach_absolute_time(), 0, &t.data, nullptr);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200));
        contextSwitch(CONTEXT_SWITCH, cpu, mach_absolute_time(), 0, &t.data, &idle, nullptr, nullptr);
        std::this_thread::sleep_for(std::chrono::microseconds(rng() % (rng() % 4 ? 1500 : 20000)));
        calls += 2 + quanta;
      }
    });
  threads.emplace_back([&] {
    auto ns = std::make_unique<uint64_t[]>(scmi::kMaxLevels);
    while (!gStop) {
      uint64_t sum[2] = {};
      for (unsigned d = 0; d < kDomains; ++d)
        if (schedResidency(d, ns.get()))
          for (unsigned i = 0; i < 16; ++i) sum[d] += ns[i];
      reads += __atomic_load_n(&gPd[0].set, __ATOMIC_RELAXED) + __atomic_load_n(&gSensorPeriodMs, __ATOMIC_RELAXED) + (sum[0] != 0);
      thermal->kick();
      __atomic_store_n(&gInputNs, nowNs(), __ATOMIC_RELEASE);
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
  });
  std::atomic<unsigned> notices{0};
  threads.emplace_back([&] {   // the GPU's DCVS thread: its load word, and gpu-votes-follow's call into PianoThermal (gpuWorkNotice)
    std::mt19937 rng(99);
    while (!gStop) {
      __atomic_store_n(&gGpuLoad, rng() % 2 ? 600u : 0u, __ATOMIC_RELEASE);
      gpuWorkNotice(nowNs() / kMs);
      ++notices;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  });
  std::thread worker([&] { thermal->pollLoop(); });
  std::this_thread::sleep_for(std::chrono::seconds(4));
  gStop = true;
  irq::hookKick();
  for (auto &t : threads) t.join();
  irq::hookKick();
  worker.join();
  std::printf("  threads: %llu callbacks, %u load events, %u load samples, %u sweeps, %u GPU notices\n", (unsigned long long)calls.load(), gLoadKicks,
              thermal->loadSamples_, gSensorPolls, notices.load());
  CHECK(calls > 200 && gLoadKicks && thermal->loadSamples_ > 50 && gSensorPolls >= 1 && notices > 10);
  unregisterPerfcontrol(thermal->sched_);
  gThreads = false;
}

int main(int argc, char **argv)
{
  gVerbose = std::getenv("THERMAL_EVENTS_VERBOSE") != nullptr;
  const unsigned seeds = std::getenv("THERMAL_EVENTS_SEEDS") ? unsigned(std::atoi(std::getenv("THERMAL_EVENTS_SEEDS"))) : 16;
  const struct {
    const char *name;
    std::function<void()> run;
  } scenes[] = {
      {"stream", testStream}, {"desktop", testDesktop}, {"app", testApp}, {"step", testLoadStep}, {"board", testBoard}, {"events", testEvents},
      {"ramp", testLostRamp}, {"rest", testLostAtRest}, {"gpu", testLostUnderGpu}, {"ladder", testLadder}, {"sleep", testSleep}, {"publish", testPublish},
      {"off", testNoInterrupts}, {"polled", testPolledGovernor}, {"boost", testBootBoost}, {"limit", testLimitMoves}, {"cool", testCoolState}, {"coolpower", testCoolPower}, {"boothot", testBootHot}, {"critical", testCritical},
      {"readings", testLostReadings}, {"record", testLateRecord}, {"fixed", testFixedRamp}, {"pack", testPack}, {"residual", testResidual}, {"charging", testCharging}, {"gpustart", testGpuStart},
      {"works", [&] { testLimits(World::Path::works, seeds); }}, {"lost", [&] { testLimits(World::Path::lost, seeds); }},
      {"late", [&] { testLimits(World::Path::late, seeds); }}, {"spurious", [&] { testLimits(World::Path::spurious, seeds); }},
  };
  if (argc > 1 && !std::strcmp(argv[1], "--list")) {
    for (const auto &s : scenes) std::printf("%s\n", s.name);
    return 0;
  }
  if (argc > 1 && !std::strcmp(argv[1], "--threads")) {
    testThreads();
  } else {
    for (const auto &s : scenes) {
      bool wanted = argc < 2;
      for (int i = 1; i < argc; ++i) wanted |= !std::strcmp(argv[i], s.name);
      if (!wanted) continue;
      const int before = failures;
      s.run();
      if (failures != before) std::printf("  ^ %s\n", s.name);
    }
  }
  if (failures) {
    std::printf("thermal_events: %d of %u checks FAILED\n", failures.load(), checks.load());
    return 1;
  }
  std::printf("thermal_events: %u checks passed\n", checks.load());
  return 0;
}
