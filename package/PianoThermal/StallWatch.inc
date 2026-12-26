// SPDX-License-Identifier: GPL-2.0-or-later
// Included in PianoThermal.cpp's anonymous namespace after SchedulerCallbacks.inc: what a callback does when the thermal thread's pass
// is late (StallWatch.h). It may run at any point of the pass, on any core, in a context switch or at a quantum's end: it waits for
// nothing, takes the domain locks one at a time and only when they are free (the thread never stops with one: they mask interrupts),
// and leaves the log line and the halt to a thread call.
thread_call_t gStallCall;
Monitor gStallMonitor;      // the watch's own readings and critical hold: the thread's are in use while it stands
Policy gStallPolicy;
uint32_t gStallBusy, gStallActs, gStallLogged, gStallCritical, gStallPace;
int32_t gStallDeci;
stall::Stages gStallStages;
stall::Record gStallRecord;

// One cluster at `cap` at the most: never faster than it is, nor than the thread is asking for. The callbacks go on under the cap;
// while the thread has them paused nothing but its own request can follow, and that one looks at `held` again (cpuFastSet, cpuMailboxSet).
bool stallHold(SchedDomain &ds, unsigned cap, uint64_t stamp)
{
  if (!ds.table || !ds.table->canSet) return true;
  if (!ds.lock.tryLock()) return false;
  auto &held = ds.held;
  if (ds.policy.enabled && ds.policy.ceiling < cap) cap = ds.policy.ceiling;
  if (held.on && held.level < cap) cap = held.level;
  unsigned to = cap < ds.current ? cap : ds.current;
  if (ds.wanted < to) to = ds.wanted;
  bool done = true;
  if (!held.on || to != ds.current) {
    auto &fc = *ds.set;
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
    held = {true, cap, stamp};
    gStall.hold(true);
  }
  ds.lock.unlock();
  return done;
}

// The protections, on the watch's own reading. The sensors' status words are plain loads that need no lock and no answer from
// anyone; the threshold interrupt's handler reads the same registers in interrupt context. As in the thread's own pass a cpu zone
// at the cut, or without a reading, takes the slowest levels; the halt needs its second over 125 C.
enum class Heat { none, near, cut };
Heat stallProtect(uint64_t stamp)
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
  if (critical) __atomic_store_n(&gStallCritical, 1u, __ATOMIC_RELEASE);
  return cut ? Heat::cut : deci >= (gTrips.cutDeci ? gTrips.cutDeci : 1250 - gTrips.marginDeci) - stall::kNearCutDeci ? Heat::near : Heat::none;
}

[[clang::noinline]] void stallLook(uint64_t stamp)
{
  if (!gStall.claim(stamp) || __atomic_exchange_n(&gStallBusy, 1u, __ATOMIC_ACQUIRE)) return;
  const auto due = gStall.due();
  bool act = true;
  if (due.pace == stall::Pace::load || due.pace == stall::Pace::hot) {
    bool done = true;
    const bool over = stamp > due.at;
    // Over the limit the clock comes first, whatever the sensors say; before it they decide.
    if (over) for (auto &ds : gScheduler->domains) done &= stallHold(ds, ds.safe, stamp);
    const Heat heat = stallProtect(stamp);
    act = over || heat != Heat::none;
    if (act) {
      if (!over || heat == Heat::cut)
        for (auto &ds : gScheduler->domains) done &= stallHold(ds, heat == Heat::cut ? 0 : ds.safe, stamp);
      __atomic_store_n(&gStallPace, uint32_t(due.pace), __ATOMIC_RELAXED);
      if (gStall.firstAct()) __atomic_fetch_add(&gStallActs, 1u, __ATOMIC_RELEASE);
    }
    if (over || !done) gStall.lookAgain(stamp, done ? stall::kAgainMs : stall::kSoonMs);
  } else {
    gStall.lookAgain(stamp, stall::kAgainMs);   // at rest: a wake-up
  }
  __atomic_store_n(&gStallBusy, 0u, __ATOMIC_RELEASE);
  if (!act) return;
  irq::hookKick();
  if (gStallCall) thread_call_enter(gStallCall);
}

void haltSystem()
{
  static uint32_t halting;
  if (__atomic_exchange_n(&halting, 1u, __ATOMIC_ACQ_REL)) return;
  static char why[] = "PianoThermal: critical temperature";
  piano_thermal_halt(why);
  note("[%us] reboot_kernel(RB_HALT) returned: the system did not halt", upS());
}

// The thread call: one more wake-up, from a thread this time, then what no callback may do. It shares no lock with the pass.
void stallCall(thread_call_param_t, thread_call_param_t)
{
  irq::hookKick();
  const uint32_t acts = __atomic_load_n(&gStallActs, __ATOMIC_ACQUIRE);
  const bool anew = acts != gStallLogged;
  gStallLogged = acts;
  if (anew && stall::Record::shown(acts)) {
    const int32_t deci = __atomic_load_n(&gStallDeci, __ATOMIC_RELAXED);
    const auto pace = stall::Pace(__atomic_load_n(&gStallPace, __ATOMIC_RELAXED));
    note("[%us] STALL %u: no pass of the thermal thread (limit %u ms, %s; stage %s): clusters at %u / %u MHz at the most, hottest cpu "
         "zone %s C, woken again", upS(), acts, stall::kLimitMs[unsigned(pace)], stall::paceName(pace),
         stall::stageName(gStallStages.now()), stall::kSafeKhz[0] / 1000, stall::kSafeKhz[1] / 1000, Deci(deci).s);
  }
  if (__atomic_load_n(&gStallCritical, __ATOMIC_ACQUIRE) && gArgs.shutdown) {
    adreno830_dcvs_park();
    note("[%us] CRITICAL while the thermal thread stands: HALTING the system", upS());
    haltSystem();
  }
}

// machdep.piano_thermal_gap: one line of totals, then the last gaps over their limit, the newest first.
struct sysctl_oid gStallOid;
int sysctlStall(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  constexpr size_t size = 1600;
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
  const uint64_t now = mach_absolute_time();
  uint64_t lateNs = 0;
  if (due.at && now > due.at) absolutetime_to_nanoseconds(now - due.from, &lateNs);
  int at = snprintf(text, size, "limit_ms=%u hot_limit_ms=%u rest_limit_ms=%u longest_ms=%u longest_rest_ms=%u over=%u acted=%u late_now_ms=%llu",
                    stall::kLimitMs[2], stall::kLimitMs[3], stall::kLimitMs[1], copy->longestLoadMs, copy->longestRestMs, copy->over,
                    __atomic_load_n(&gStallActs, __ATOMIC_RELAXED), (unsigned long long)(lateNs / 1000000ull));
  for (unsigned i = 0; i < copy->kept; ++i) {
    const auto &g = copy->gaps[i];
    at = catf(text, size, at, "\nup_ms=%llu len_ms=%u limit_ms=%u pace=%s stage=%s own_us=%u cpu=%u>%u watch=%u", (unsigned long long)g.upMs,
              g.ms, g.limitMs, stall::paceName(g.pace), stall::stageName(g.stage), g.ownUs, g.from, g.to, unsigned(g.acted));
  }
  const int status = SYSCTL_OUT(req, text, strlen(text) + 1);
  IOFreeData(copy, room);
  return status;
}
