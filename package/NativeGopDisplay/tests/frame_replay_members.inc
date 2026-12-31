// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeGopDisplay's members of the copy loop itself, and the driver's own calls into PianoDpu in place of the fixture's.
bool dpuFlip(IOSurface *surface, PianoDpuFlipRequest *, bool producerComplete = false, bool *cursorVisible = nullptr);
bool callCursor(PianoDpuCursorRequest &, bool positionOnly = false);
uint32_t callDirect(PianoDpuDirectRequest &, PianoDpuCursorRequest *cursor = nullptr, bool *cursorVisible = nullptr);
void traceFlip(const IOSurface *, const PianoDpuFlipRequest &, bool, bool) const;
void traceCursor(const PianoDpuCursorRequest &, bool, bool, uint32_t) const;
void traceDirect(const PianoDpuDirectRequest &, const PianoDpuCursorRequest *, bool, uint32_t) const;
void traceRecord(gopcompose::fliptrace::Present &, const void *base = nullptr) const;
// The jobs that write a surface, by its first page: the newest of them.
static uint64_t surfacePage(const IOSurface *surface) { return reinterpret_cast<uintptr_t>(surface); }
std::vector<std::pair<uint64_t, uint64_t>> writers;
uint64_t surfaceWriter(uint64_t page) const
{
  uint64_t newest = 0;
  for (const auto &[at, fence] : writers)
    if (at == page) newest = std::max(newest, fence);
  return newest;
}
void traceBegin(uint64_t);
void traceVsync();
void copyLoop();
void markScaleTerminal() { assert(false); }
const char *fDpuFlipSymbol = "PianoDpuFlip";

// The ordinary path below its flip-or-copy choice: a covered frame is offered to the DPU, anything else is composed.
bool drawJob(const Job &job, bool covered, bool *flipped, bool *shown)
{
  auto &request = scratch.fallbackFlip;
  if (covered && dpuFlip(static_cast<IOSurface *>(const_cast<void *>(job.base)), &request, covered)) {
    *flipped = fPanel.flipped = true;
  } else {
    replayAdvance(clockUs + 900);   // the copy
    ++fCopies;
  }
  fUnfinished = false;
  if (shown) *shown = true;
  return true;
}

gopcompose::Busy fBusy;
gopcompose::PanelPower fPanelPower;
struct { unsigned kicks = 0; void interruptOccurred(void *, void *, int) { ++kicks; } } jobDone, *fJobDone = &jobDone;
bool fCopyStop = false, fDirectBarrier = false, fDirectBarrierDone = false, fDirectBarrierOK = false, fDirectBarrierDark = false, fPanelNeedsFull = false;
bool fWakeFrameSync = false, fCopyThreadDone = false, fPanelNeedsWake = false, fDpuPanel = false, fLastFlipped = false;
uint32_t fPanelSystem = 0, fPanelAPI = 0, *fDirectShadowPixels = nullptr;
OSObject *fPanelTouch = nullptr;
uint64_t fDoneSerial = 0, fWaitSerial = 0, fCopyRequestTime = 0, fWakeLate = 0, fWakeMaxNs = 0, fWakeFrameAt = 0;
uint64_t fTimedVblankStamp = 0, fVblankIrqTicks = 0;
bool fVblankArmed = true;
bool setPanelPower(bool, uint32_t, uint32_t) { assert(false); return false; }
bool runNativeRecovery(const Job &, bool) { assert(false); return false; }
bool runVideoJob(const Job &, bool, bool &) { assert(false); return false; }
bool runDpJob(const Job &, bool, bool) { assert(false); return false; }
static void releaseJob(const Job &) {}

// The family's gate offers the worker one job at a time; the copy loop sleeps here when it has none.
std::vector<void (*)(NativeGopDisplay &)> script;
size_t scene = 0;
bool timeOut = false;   // the sleep a script step stood in for ran to its deadline
void idle()
{
  // The gate completes each swap whose job is over, in order.
  for (decltype(scratch.flight)::Entry e; scratch.flight.popDone(e);) assert(e.serial <= fDoneSerial);
  if (scene < script.size()) script[scene++](*this);
  else fCopyStop = true;
}
