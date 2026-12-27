// SPDX-License-Identifier: GPL-2.0-or-later
// Included in PianoThermal.cpp's anonymous namespace after SchedulerCallbacks.inc: what a callback does when the thermal thread's pass
// is late (StallWatch.h). A look may run at any point of the pass, on any core, in a context
// switch or at a quantum's end: it waits for nothing, takes the domain locks one at a time and only when they are free (the thread
// never stops with one: they mask interrupts), and leaves the log lines, the GPU's park and the halt to a thread call. It has nothing
// to do with the boot guard's watchdog: it neither pings it nor keeps a stuck core from being found.
constexpr uint32_t kSignalNop = 0;   // XNU's SIGPnop

thread_call_t gStallCall;
Monitor gStallMonitor;      // the watch's own readings and critical hold: the thread's are in use while it stands
Policy gStallPolicy;
stall::Look gStallLooking;
stall::Probe gStallProbe;
uint32_t gStallActs, gStallEvents, gStallCritical;   // stalls in which it took the clocks; all stalls it saw
int32_t gStallDeci = -9999;
bool gStallCut;             // the last look's reading asks for the slowest levels; the looks' own (stall::Look)
stall::Record gStallRecord;
stall::IrqCount gStallIrqs; // by the thread call; the callbacks do not count
const schedutil::ThreadLoad *gStallLoad;     // the thermal thread as the callbacks see it

// The thread, on its own core: the callbacks' record of the thread that runs here is its own.
void stallKnowThread()
{
  if (gStallLoad || !gScheduler) return;
  const boolean_t was = ml_set_interrupts_enabled(FALSE);
  const unsigned cpu = unsigned(cpu_number());
  if (cpu < kMaxCpus) __atomic_store_n(&gStallLoad, __atomic_load_n(&gScheduler->cores[cpu].thread, __ATOMIC_RELAXED), __ATOMIC_RELEASE);
  ml_set_interrupts_enabled(was);
}
// The core the thread is on, -1 none.
int stallCore()
{
  const auto *load = __atomic_load_n(&gStallLoad, __ATOMIC_ACQUIRE);
  for (unsigned cpu = 0; load && cpu < kMaxCpus; ++cpu)
    if (__atomic_load_n(&gScheduler->cores[cpu].thread, __ATOMIC_RELAXED) == load) return int(cpu);
  return -1;
}

// One cluster at `cap` at the most: never faster than it is, nor than the thread is asking for. The callbacks go on under the cap;
// while the thread has them paused nothing but its own request can follow, and that one looks at `held` again (cpuFastSet, cpuMailboxSet).
// A request in flight is taken by the firmware whenever it likes, also after this write: then nobody knows the cluster's level
// (ds.current is what was last asked for), and every look writes again.
enum class Held { no, yes, flight };
Held stallHold(SchedDomain &ds, unsigned cap, uint64_t stamp)
{
  if (!ds.table || !ds.table->canSet) return Held::yes;
  if (!ds.lock.tryLock()) return Held::no;
  auto &held = ds.held;
  const bool flight = ds.wanted != SchedDomain::kNone;
  if (ds.policy.enabled && ds.policy.ceiling < cap) cap = ds.policy.ceiling;
  if (held.on && held.level < cap) cap = held.level;
  const unsigned known = flight ? ds.wanted : ds.current;
  unsigned to = cap < known ? cap : known;
  bool done = true;
  if (!held.on || flight || to != ds.current) {
    auto &fc = *ds.set;
    if (flight || to != ds.current) to = fc.anew(to);
    done = scmi::fastLevelSet(fc, *ds.table, to, scmiNowUs(nullptr));
    if (done) {
      fc.lastWriteUs = scmiNowUs(nullptr);
      if (ds.since) {   // the callbacks' account; the thread books the level itself while it has them paused
        if (stamp > ds.since) {
          ds.levelTime[ds.accounted] += stamp - ds.since;
          ds.since = stamp;
        }
        ds.accounted = to;
        ++ds.moves;
      }
      ds.changed = true;
      ds.current = to;
      __atomic_store_n(&gPd[ds.index].set, to, __ATOMIC_RELAXED);
    }
  }
  if (done) {
    if (ds.policy.enabled) ds.policy.ceiling = cap;
    held = {true, cap, mach_absolute_time()};   // when it was written, which may be long after `stamp`: only later readings end it
    gStall.hold(ds.index, true);
  }
  ds.lock.unlock();
  return !done ? Held::no : flight ? Held::flight : Held::yes;
}

// The protections, on the watch's own reading: true when the clusters belong at their slowest levels. The sensors' status words are
// plain loads that need no lock and no answer from anyone; the threshold interrupt's handler reads the same registers in interrupt
// context. Not while the thread stands in them itself (stall::sensorsFree). As in the thread's own pass a cpu zone at the cut, or
// without a reading, takes the slowest levels; the halt needs its second over 125 C.
bool stallProtect(uint64_t stamp)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(stamp, &ns);
  gStallMonitor.poll(kTsensIo);
  gStallPolicy.update(gStallMonitor, ns / 1000000ull);
  const bool critical = gArgs.level >= 2 && gStallPolicy.state() == State::critical;
  int32_t deci = -9999;
  cpuHottest(gStallMonitor, deci);
  __atomic_store_n(&gStallDeci, deci, __ATOMIC_RELAXED);
  bool cut = critical;
  for (unsigned d = 0; d < kDomains; ++d) {
    const ThermalInput in = clusterThermal(gStallMonitor, d, gTrips, critical);
    cut |= in.cut || !in.valid;
  }
  __atomic_store_n(&gStallCritical, critical ? 1u : 0u, __ATOMIC_RELEASE);
  return cut;
}

// Both clusters, at their safe or their slowest level. When to look again.
uint32_t stallTake(const stall::Watch::Due &due, bool slowest, uint64_t stamp)
{
  const auto mark = gStall.mark(due, stall::Watch::kHeld);
  if (mark == stall::Watch::Marked::gone) return stall::kAgainMs;
  if (mark == stall::Watch::Marked::first) __atomic_fetch_add(&gStallActs, 1u, __ATOMIC_RELEASE);
  uint32_t again = stall::kAgainMs;
  for (auto &ds : gScheduler->domains) {
    const Held held = stallHold(ds, slowest ? 0 : ds.safe, stamp);
    const uint32_t ms = held == Held::no ? stall::kSoonMs : held == Held::flight ? stall::kFlightMs : stall::kAgainMs;
    if (ms < again) again = ms;
  }
  cpuBus::need();
  return again;
}

[[clang::noinline]] void stallLook(uint64_t stamp, uint32_t cpu)
{
  if (!gStall.claim(stamp) || !gStallLooking.begin(stamp, gStall.ticks(stall::kLookMs))) return;
  auto due = gStall.due();
  const auto seen = due.at && stamp > due.at ? gStall.mark(due, stall::Watch::kSeen) : stall::Watch::Marked::gone;
  if (seen == stall::Watch::Marked::gone) {   // the thread was faster
    gStallLooking.end();
    return;
  }
  if (seen == stall::Watch::Marked::first) {
    gStallCut = false;
    gStallProbe.restart();
    __atomic_store_n(&gStallDeci, -9999, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gStallEvents, 1u, __ATOMIC_RELEASE);
  }
  if (due.pace < stall::Pace::load) {   // the GPU may have started without a notice (gpuWorkNotice)
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(stamp, &ns);
    if (PianoGpuLoad::recent(adreno830_dcvs_load(), ns / 1000000ull).loadPermille >= AtWork::kOnPermille) {
      gStall.pull(stamp, stall::Pace::load);
      due.pace = stall::Pace::load;
    }
  }
  // Under load the clocks come first, by what the look before has read, then what names the stall, and the sensors last: a look that
  // does not come back from them has done the rest.
  const bool cut = gStallCut;
  uint32_t again = cut || due.pace >= stall::Pace::load ? stallTake(due, cut, stamp) : stall::kAgainMs;
  const int core = stallCore();
  if (gStallProbe.look(stamp, core, core < 0 ? 0 : armcpu_core_sgi[core], core == int(cpu), gStall.ticks(stall::kAnswerMs)))
    cpu_signal(cpu_datap(core), kSignalNop, nullptr, nullptr);
  irq::hookKick();
  if (gStallCall) thread_call_enter(gStallCall);
  if (stall::sensorsFree(stall::stageOf(gStallStages.now())) && !gStallLooking.blind()) {
    gStallCut = stallProtect(stamp);
    if (gStallCut && !cut) {   // so soon after the first write the channel may refuse: then the next look, 1 ms on, begins with it
      const uint32_t soon = stallTake(due, true, stamp);
      if (soon < again) again = soon;
    }
  }
  gStall.lookAgain(due, stamp, again);
  gStallLooking.end();
}

// Interrupts since the watch saw late pass `event`, those of the core the thread is on. Plain loads: ArmCpu's counts.
[[clang::noinline]] stall::Irqs stallIrqs(uint32_t event, uint64_t now, int core)
{
  return gStallIrqs.since(event, now, gStall.ticks(1), core, armcpu_spi_count, armcpu_core_timer, armcpu_core_sgi);
}
struct IrqText {
  char s[112] = "";
  explicit IrqText(const stall::Irqs &n)
  {
    if (n.ms) snprintf(s, sizeof s, "; in %u ms device interrupt %u x %u, others %u, timer %u, signals %u", n.ms, n.top, n.count, n.others, n.timer, n.signals);
  }
};
[[clang::noinline]] void stallGoesOn(uint32_t event, uint64_t now, int core)
{
  note("[%us] STALL %u goes on%s", upS(), event, IrqText(stallIrqs(event, now, core)).s);
}
[[clang::noinline]] void stallLog(const stall::Gap &g, bool seen)
{
  note("[%us] pass gap %u ms, %u ms over the limit (%s): stage %s, own CPU %u us, cpu%u -> cpu%u, core %d, signal %s, watch %s%s", upS(),
       g.ms, g.lateMs, stall::paceName(g.pace), stall::PlaceText(g.stage).s, g.ownUs, g.from, g.to, g.core,
       stall::answerName(g.answer), g.acted ? "held the clocks" : seen ? "saw it" : "did not look", IrqText(g.irqs).s);
}

void haltSystem()
{
  static uint32_t halting;
  if (__atomic_exchange_n(&halting, 1u, __ATOMIC_ACQ_REL)) return;
  static char why[] = "PianoThermal: critical temperature";
  piano_thermal_halt(why);
  note("[%us] reboot_kernel(RB_HALT) returned: the system did not halt", upS());
}

// The thread call: one more wake-up, from a thread this time, then what no callback may do. It shares no lock with the pass, and is
// not in the boot guard's group of thread calls (kernel high). A stall may end in a reset without a panic, so all that is known goes
// to the console while it lasts: when it is seen, when the core has answered or not, and after 1, 2, 4, 8, 12 ... s.
void stallCall(thread_call_param_t, thread_call_param_t)
{
  static uint32_t logged, nextMs = 1000;
  static bool answered;
  irq::hookKick();
  const uint32_t events = __atomic_load_n(&gStallEvents, __ATOMIC_ACQUIRE);
  const auto due = gStall.due();
  const uint64_t now = mach_absolute_time(), since = gStallStages.since(), from = gStall.passEnd();
  const int core = gStallProbe.core();
  const stall::Answer answer = gStallProbe.answer();
  uint64_t ms = 0, stageMs = 0;
  absolutetime_to_nanoseconds(now > from ? now - from : 0, &ms);
  absolutetime_to_nanoseconds(now > since ? now - since : 0, &stageMs);
  ms /= 1000000ull;
  stageMs /= 1000000ull;
  bool show = false;
  if (events != logged) {
    show = due.seen && stall::Record::shown(events);   // else the pass is over, and its own line names the place
    logged = events;
    nextMs = 1000;
    answered = core < 0;
    if (due.seen) gStallIrqs.begin(events, now, armcpu_spi_count, armcpu_core_timer, armcpu_core_sgi);
  }
  if (due.seen) {
    if (!answered && answer != stall::Answer::none) {
      answered = true;
      show |= stall::Record::shown(events);
    }
    if (ms >= nextMs) {
      show = true;
      while (nextMs <= ms) nextMs = nextMs < 4000 ? 2 * nextMs : nextMs + 4000;
    }
  }
  if (show) {
    char where[40];
    if (core < 0) snprintf(where, sizeof where, "on no core");
    else snprintf(where, sizeof where, "on cpu%d (takes a signal: %s)", core, answer == stall::Answer::none ? "asked" : stall::answerName(answer));
    const int32_t deci = __atomic_load_n(&gStallDeci, __ATOMIC_RELAXED);
    note("[%us] STALL %u: thermal thread silent %llu ms (%s), at %s for %llu ms, %s; clocks %s, cpu %s C", upS(), events,
         (unsigned long long)ms, stall::paceName(due.pace), stall::PlaceText(gStallStages.now()).s, (unsigned long long)stageMs, where,
         gStall.holding() ? "held" : "free", deci > -9999 ? Deci(deci).s : "-");
    if (ms >= 1000) stallGoesOn(events, now, core);
  }
  if (!__atomic_load_n(&gStallCritical, __ATOMIC_ACQUIRE)) return;
  static uint32_t parked;
  if (!__atomic_exchange_n(&parked, 1u, __ATOMIC_ACQ_REL)) {   // for the rest of the boot, as the thread does (protect)
    adreno830_dcvs_park();
    note("[%us] CRITICAL while the thermal thread stands: GPU parked at its lowest level%s", upS(), gArgs.shutdown ? ", HALTING the system" : "");
  }
  if (gArgs.shutdown) haltSystem();
}
