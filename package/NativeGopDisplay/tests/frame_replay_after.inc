// SPDX-License-Identifier: BSD-2-Clause-Patent
uint32_t ioSurfaceID(const IOSurface *surface) { return uint32_t(reinterpret_cast<uintptr_t>(surface)); }
gopcompose::fliptrace::JobInfo gFlipTraceJob;
gopcompose::fliptrace::Ring flipTraceRing, *gFlipTrace = &flipTraceRing;
uint64_t gFlipTraceDoneEntry = gopcompose::fliptrace::kNoEntry;
using IOReturn = int;
constexpr int THREAD_UNINT = 0, THREAD_TIMED_OUT = 1;
constexpr uint32_t kMillisecondScale = 1000;
void absolutetime_to_nanoseconds(uint64_t us, uint64_t *ns) { *ns = us * 1000; }
void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *out) { *out = clockUs + uint64_t(n) * scale; }
void IOFreeData(void *, uint64_t) { assert(false); }
uint64_t refreshAbsoluteTime(uint64_t ns) { return ns / 1000; }
NativeGopDisplay *replaying;
void IOLockSleep(IOLock *, void *, int) { replaying->idle(); }
int IOLockSleepDeadline(IOLock *, void *, uint64_t deadline, int)
{
  if (replaying->scene < replaying->script.size() || !replaying->fSlot.busy) {
    replaying->idle();
    return std::exchange(replaying->timeOut, false) ? THREAD_TIMED_OUT : 0;
  }
  replayAdvance(deadline);
  return THREAD_TIMED_OUT;
}
