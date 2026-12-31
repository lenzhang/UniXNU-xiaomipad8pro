// SPDX-License-Identifier: BSD-2-Clause-Patent
uint32_t ioSurfaceID(const IOSurface *surface) { return uint32_t(reinterpret_cast<uintptr_t>(surface)); }
gopcompose::fliptrace::JobInfo gFlipTraceJob;
gopcompose::fliptrace::Ring gFlipTrace;
uint64_t gFlipTraceDoneEntry = gopcompose::fliptrace::kNoEntry;
using IOReturn = int;
constexpr int THREAD_UNINT = 0, THREAD_TIMED_OUT = 1;
constexpr uint32_t kMillisecondScale = 1000;
void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *out) { *out = clockUs + uint64_t(n) * scale; }
void IOFreeData(void *rows, uint64_t bytes) { assert(rows && bytes == 2136 * 12800); std::free(rows); }   // the staged rows alone
uint64_t refreshAbsoluteTime(uint64_t ns) { return ns / 1000; }
NativeGopDisplay *replaying;
void IOLockSleep(IOLock *, void *, int) { replaying->idle(); }
int IOLockSleepDeadline(IOLock *, void *, uint64_t deadline, int)
{
  if (replaying->scene < replaying->script.size() || !replaying->fSlot.busy) {
    replaying->idle();
    return 0;
  }
  replayAdvance(deadline);
  return THREAD_TIMED_OUT;
}
