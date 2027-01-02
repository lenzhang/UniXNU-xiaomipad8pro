// SPDX-License-Identifier: GPL-2.0-or-later
// Host doubles for the physical display's own functions (test_gop_external.py, which puts the driver's text after this header): the
// family's swap queue, WindowServer's surfaces, the DP head and the DPU's external output. A flip request is held to the checks the
// output itself makes (PianoDpu/DpuExternal.h).
#pragma once
#include "../../PianoDpu/DpuExternal.h"
#include "../../include/PianoDpDisplay.h"
#include "../GopCompose.h"
#include "../GopDesktopTiles.h"
#include "../GopDirectScanout.h"
#include "../GopDpHead.h"
#include "../GopFence.h"
#include "../GopFrameInfo.h"
#include "../GopLayerRoles.h"
#include "../GopSwapAccounting.h"
#include "../GopTimedPresent.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

goptiles::Desktop goptiles::desktop;

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::fprintf(stderr, "FAIL external_fixture:%d: %s\n", __LINE__, #x); } } while (0)
#define REQUIRE(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "FAIL external_fixture:%d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnOffline = -1, kIOReturnNotReady = -2, kIOReturnBusy = -3, kIOReturnAborted = -4,
                   kIOReturnNoResources = -5, kIOReturnBadArgument = -6;
static uint64_t nowAbs = 1000000000;
static uint64_t mach_absolute_time() { return nowAbs; }
constexpr uint64_t kAsleepAbs = 5000;   // the continuous clock is ahead by the time asleep
static uint64_t mach_continuous_time() { return nowAbs + kAsleepAbs; }
static void nanoseconds_to_absolutetime(uint64_t n, uint64_t *v) { *v = n; }
static uint64_t refreshAbsoluteTime(uint64_t n) { return n; }
namespace goprefresh { static uint64_t periodNs(unsigned hz) { return 1000000000u / hz; } }
#define GOPLOG(...) do { if (false) std::printf(__VA_ARGS__); } while (0)
#define IOLog(...) do { if (false) std::printf(__VA_ARGS__); } while (0)

class OSObject {
 public:
  mutable int refs = 1;
  virtual ~OSObject() = default;
  void retain() const { ++refs; }
  void release() const { REQUIRE(--refs >= 0); }
};
template <class T> void OSSafeReleaseNULL(T *&p) { if (p) p->release(); p = nullptr; }
struct OSSymbol : OSObject {
  const char *name;
  explicit OSSymbol(const char *n) : name(n) {}
  static const OSSymbol *withCStringNoCopy(const char *n) { return new OSSymbol(n); }   // leaked: a boot has one
};
struct IOLock { bool held = false; };
static void IOLockLock(IOLock *l) { REQUIRE(!l->held); l->held = true; }
static void IOLockUnlock(IOLock *l) { REQUIRE(l->held); l->held = false; }
static void IOLockWakeup(IOLock *l, void *, bool) { REQUIRE(l->held); }

struct IOMemoryDescriptor : OSObject {
  uint64_t length;
  explicit IOMemoryDescriptor(uint64_t n) : length(n) {}
  uint64_t getLength() const { return length; }
};
struct IOSurface : OSObject {
  uint64_t width, height, rowBytes;
  uint32_t format = 'BGRA', glyph[4] = {};
  uint32_t seed = 1;
  mutable IOMemoryDescriptor memory;
  IOSurface(uint64_t w, uint64_t h) : width(w), height(h), rowBytes((w * 4 + 255) & ~255ull), memory(rowBytes * h) {}
};
struct IOSurfaceOriginAndExtents { uint32_t words[6]; };
static uint32_t ioSurfacePlaneCount(const IOSurface *) { return 0; }
static uint32_t ioSurfacePixelFormat(const IOSurface *s) { return s->format; }
static IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *s) { return &s->memory; }
static uint64_t ioSurfaceAllocSize(const IOSurface *s) { return s->memory.getLength(); }
static uint32_t ioSurfaceUnlockSeed(const IOSurface *s) { return s->seed; }
static uint64_t ioSurfacePlaneOffset(const IOSurface *, unsigned) { return 0; }
static uint64_t ioSurfaceBaseOffset(const IOSurface *) { return 0; }
static uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, unsigned) { return 0; }
static uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, unsigned) { return 0; }
static uint64_t ioSurfacePlaneWidth(const IOSurface *, unsigned) { return 0; }
static uint64_t ioSurfacePlaneHeight(const IOSurface *, unsigned) { return 0; }
static uint64_t ioSurfaceBytesPerElement(const IOSurface *) { return 4; }
static uint64_t ioSurfaceBytesPerRow(const IOSurface *s) { return s->rowBytes; }
static bool ioSurfaceIsTiled(IOSurface *) { return false; }
static uint32_t ioSurfaceCompressionType(const IOSurface *, uint32_t) { return 0; }
static uint32_t ioSurfaceCacheMode(const IOSurface *) { return 0x400; }
static OSObject *ioSurfaceCopyValue(const IOSurface *, const char *, uint32_t *) { return nullptr; }
static uint64_t ioSurfaceWidth(const IOSurface *s) { return s->width; }
static uint64_t ioSurfaceHeight(const IOSurface *s) { return s->height; }

// The family's swap and its queue fields, by offset as the driver reads them.
struct IOMFBSwapIORequest : OSObject {
  gopcompose::SwapLayers layers;
  bool ready = true;
  uint32_t fence = 0, id = 0;
};
constexpr unsigned kCurrentSwap = 1, kSwapQueueFirst = 2, kSwapQueueLast = 3, kSwapNext = 4, kSwapPrev = 5, kSwapID = 6;
template <class T> T &at(const void *object, unsigned offset)
{
  static std::map<std::pair<const void *, unsigned>, uint64_t> words;
  static_assert(sizeof(T) <= 8);
  return reinterpret_cast<T &>(words[{object, offset}]);
}

struct IOInterruptEventSource : OSObject {};
struct IOTimerEventSource : OSObject {
  unsigned ms = 0;   // 0: not armed
  void setTimeoutMS(unsigned n) { ms = n; }
  void cancelTimeout() { ms = 0; }
};

struct NativeGopDisplay;
struct OSDictionary : OSObject { const char *name = nullptr; };
// The DPU (head, vsync client, external output) and the DP port.
struct IOService : OSObject {
  pianodpd::Head head;
  std::vector<pianodpd::HeadMode> modes;
  bool headBusy = false, watchRefused = false, vsyncLive = true, armed = false;
  std::vector<bool> powers;
  IOReturn powerStatus = kIOReturnSuccess;
  IOReturn (*setMode)(NativeGopDisplay &, pianodpd::Request &) = nullptr;   // PianoDp's answer to a mode

  std::vector<PianoDpuExternalRequest> frames;   // every request that reached the output
  std::vector<const void *> latched;             // each new picture
  const void *picture = nullptr, *glyph = nullptr;
  int32_t x = 0, y = 0;
  uint64_t latchAfter = 0;     // this long after the request the vsync takes it, and the worker hears of it 40 later
  bool sameRegisters = false;   // the output has the picture already: nothing is flushed
  uint64_t *vsyncStamp = nullptr;
  unsigned refuseFrames = 0;   // the next ones, as a full window table or a latch timeout does
  uint32_t refusal = kPianoDpuFlipSlots;
  void (*during)(NativeGopDisplay &) = nullptr;   // while the worker is inside the call
  NativeGopDisplay *display = nullptr;

  static OSDictionary *serviceMatching(const char *name) { auto *d = new OSDictionary; d->name = name; return d; }
  static IOService *copyMatchingService(OSDictionary *);

  // The link under it: down (the display sleeps, a retrain) and up again with a new generation, as PianoDpu's Session answers.
  void dark() { head.dark = true; picture = glyph = nullptr; }
  void lit() { head.dark = false; ++head.generation; head.frame = 0; picture = glyph = nullptr; }
  void gone() { head = {}; picture = glyph = nullptr; }

  IOReturn callPlatformFunction(const char *name, bool, void *p1, void *p2, void *, void *)
  {
    if (!strcmp(name, pianodpd::kHeadWatchFunction)) return watchRefused ? kIOReturnNotReady : kIOReturnSuccess;
    auto &r = *static_cast<pianodpd::Request *>(p1);
    REQUIRE(pianodpd::valid(r));
    if (!strcmp(name, pianodpd::kHeadFunction)) {
      if (headBusy) return kIOReturnBusy;
      r.head = head;
      r.modes = {modes.data(), uint32_t(modes.size()), 0, uint16_t(head.mode.horizontal.active), uint16_t(head.mode.vertical.active)};
      if (auto *out = static_cast<pianodpd::HeadMode *>(p2)) {
        for (size_t i = 0; i < modes.size(); ++i) out[i] = modes[i];
        r.modes.list = out;
      }
      return kIOReturnSuccess;
    }
    REQUIRE(!strcmp(name, pianodpd::kSubmitFunction));
    if (r.action == pianodpd::Action::setMode) return changeMode(r);
    REQUIRE(r.action == pianodpd::Action::power);
    powers.push_back(r.on);
    return powerStatus;
  }
  IOReturn callPlatformFunction(const OSSymbol *name, bool, void *p1, void *p2, void *p3, void *)
  {
    if (!strcmp(name->name, kPianoDpuVblankFunction)) {
      auto &r = *static_cast<PianoDpuVblankRequest *>(p1);
      REQUIRE(r.size == sizeof r && r.version == kPianoDpuVblankVersion && r.mask == kPianoDpuVsyncIntf0);
      r.outLive = vsyncLive && head.generation && !head.dark;
      armed = r.arm && r.outLive;
      vsyncStamp = armed ? static_cast<uint64_t *>(p3) : nullptr;
      return kIOReturnSuccess;
    }
    REQUIRE(!strcmp(name->name, kPianoDpuFlipFunction) && reinterpret_cast<uintptr_t>(p2) == kPianoDpuFlipExternal);
    return flip(*static_cast<PianoDpuExternalRequest *>(p1));
  }
  IOReturn flip(PianoDpuExternalRequest &r);
  IOReturn changeMode(pianodpd::Request &r);
};

struct NativeGopDisplay : OSObject {
  using Job = gopcompose::Job;
  struct SwapDrain { uint64_t pacedWake = 0; bool waitingForTime = false, waitingForHold = false; };
  struct SwapState {
    gopaccount::Accounting accounting;
    PianoDpuExternalRequest external;
    unsigned dpQuiet = 0;
    uint64_t dpLatch = 0;
    pianodpd::Request dpHeadQuery, dpHeadConfirm;
    pianodpd::HeadMode dpHeadModes[pianodp::kMaxExternalTimingModes]{};
    struct { pianodpd::HeadMode list[pianodp::kMaxExternalTimingModes]{}; uint32_t count = 0, nativeIndex = 0; uint16_t nativeWidth = 0, nativeHeight = 0; } dpModes;
    Job queued, refresh;
    gopcompose::VideoInput underlay[gopcompose::kLayers];
    gopcompose::ScanoutSource sources[2];
    gopdp::RefusedModes dpRefused;
    unsigned outstandingCount = 0;
    struct { unsigned left = 0; } completionVbl;
    IOInterruptEventSource *dpHeadEvent = nullptr;
    bool dpHeadWatching = false, hasCursorSwapID = false;
    uint32_t lastCursorSwapID = 0;
    uint64_t acquiredFence = 0, needFence = 0;
    bool needFenceExact = false, needStrictFence = false;
  } state;
  SwapState *fSwapTimeline = &state;
  enum class NativeRecovery { idle, pending };
  NativeRecovery fNativeRecovery = NativeRecovery::idle;

  IOService dpu, dp;   // the DP head's provider is PianoDpu too
  IOLock lock, *fCopyLock = &lock;
  IOTimerEventSource timer, *fVBL = &timer;
  IOInterruptEventSource vsync, watch, *fVblankIrq = &vsync;
  IOService *fDpu = nullptr, *fDpPort = nullptr, *fDpuVblank = nullptr;
  const OSSymbol *fDpuFlipSymbol = OSSymbol::withCStringNoCopy(kPianoDpuFlipFunction), *fDpuVblankSymbol = nullptr;
  gopcompose::Pipeline fPipe;
  gopcompose::Slot fSlot;
  gopcompose::PanelState fPanel;
  gopcompose::LayerRoles fRoles;
  gopdp::HeadState fDpState;
  goptimed::VblankPhase fTimedPhase;
  pianodpd::Head fDpMode;
  Job fBusy;
  IOMFBSwapIORequest *fWaitingSwap = nullptr;
  struct { unsigned long v_width = 0, v_height = 0, v_rowBytes = 0; } fVideo;
  bool fPhysical = true, fExternal = true, fPlugged = false, fDirectEnabled = false, fDpuPanel = false, fPowerPublished = false,
       fPowerPublishedOn = false, fPipeline = false, fVblStopped = false, fVblIdle = false, fVblankArmed = false, fVblankDead = false,
       fUnfinished = false, fNeedFenced = false, fFrameCovered = false, fTimedPresent = false;
  uint8_t fDirectSlots = 0, fDirectReadySlots = 0;
  unsigned fWidthMM = 0, fHeightMM = 0, fRefreshHz = 60, fDpPitch = 96, fVblankMisses = 0, fRefreshPolicy = gopcompose::kRefreshOff,
           fCursorMode = 1;
  uint64_t fDpGeneration = 0, fWaitSerial = 0, fDoneSerial = 0, fFrames = 0, fDropped = 0, fRetries = 0, fFlips = 0, fVBLDue = 0,
           fTimedVblankStamp = 0, fTimedPeriod = 0, fTimedHorizon = 0, fVblankIrqTicks = 0, fTickRuns = 0, fCopyRequestTime = 0;
  uint64_t gIdleVblankIrqs = 0;
  uint32_t fFrameInfoMode = gopframeinfo::kContinuous, fFrameInfoSend = 1;
  int32_t fFrameInfoPhaseUs = 0;
  uint64_t fFrameInfoFlipTime = 0, fRelbufInfoLatch = 0;
  bool fRelbufInfo = false;
  gopframeinfo::Pending fFrameInfoPending;
  gopframeinfo::Stats fFrameInfoStats;
  struct Told { uint32_t swap; uint64_t time, period; };
  std::vector<Told> told;   // what notify_swap_done_gated has for WindowServer, one for each swap completed
  void *fGpu = nullptr;
  struct { void clear() {} } fTickets;

  std::vector<unsigned> plugs;   // hotPlug_notify
  std::vector<IOMFBSwapIORequest *> completed, dropped;
  uint32_t gpuRetiredFence = UINT32_MAX;

  NativeGopDisplay() { dpu.display = this; state.dpHeadEvent = &watch; }

  IOService *getProvider() { return &dpu; }
  const char *logTag() const { return "-dp"; }
  bool presentationOnline() const { return true; }
  bool softwarePaced() const { return false; }
  bool timedVblankEligible() const { return false; }
  bool cursorVblankEligible() const { return false; }
  bool vblankReady() const { return !fVblankDead && fVblankIrq && !(fExternal && !fPhysical) && !softwarePaced(); }
  uint64_t dpGeneration() const { return __atomic_load_n(&fDpGeneration, __ATOMIC_ACQUIRE); }
  bool findFlipService() { fDpu = &dpu; return true; }
  void observeTickets() {}
  void releaseSurfaceMaps() {}
  void endScanout(void *, bool) {}
  // WindowServer has the modes of a plug until a mode is refused.
  std::vector<uint32_t> offered;
  void hotPlug_notify(unsigned on)
  {
    plugs.push_back(on);
    offered.clear();
    for (uint32_t i = 0; on && i < state.dpModes.count; ++i) offered.push_back(state.dpModes.list[i].id);
  }
  IOReturn choose(uint32_t id)
  {
    const IOReturn status = setDpMode(id);
    if (status != kIOReturnSuccess) offered.clear();
    return status;
  }
  bool fHardwareAttached = true, fModeClosing = false, workerStuck = false, paused = false;
  bool isInactive() const { return false; }
  bool pausePresentation(bool) { REQUIRE(!paused); return paused = !workerStuck; }
  void resumePresentation() { REQUIRE(paused); paused = false; }
  IOReturn publishInitialMode() { return kIOReturnSuccess; }   // test_gop_initial_start.py
  bool createDisplayAttributes() { return true; }
  bool readGpuFenceSequence(uint64_t *, uint64_t *) { return false; }
  bool gpuFence(uint32_t *fence, pianodisplay::Fence *producer = nullptr)
  {
    if (producer) *producer = {};
    if (fence) *fence = 0;
    return false;
  }
  bool gpuRetired(uint32_t fence, bool = false) { return int32_t(gpuRetiredFence - fence) >= 0; }
  bool overlayOf(IOSurface *s, int32_t x, int32_t y, gopcompose::Overlay *o)
  {
    *o = {};
    if (!s) return false;
    *o = {.visible = true, .x = x, .y = y, .glyph = {int32_t(s->glyph[0]), int32_t(s->glyph[1]), int32_t(s->glyph[2]), int32_t(s->glyph[3])}};
    return true;
  }

  // The family.
  void unlink(IOMFBSwapIORequest *swap)
  {
    REQUIRE(at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) == swap);
    auto *next = at<IOMFBSwapIORequest *>(swap, kSwapNext);
    at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) = next;
    if (!next) at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = &at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
  }
  void dropSwap_gated(IOMFBSwapIORequest *swap, bool)
  {
    unlink(swap);
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) == swap) at<IOMFBSwapIORequest *>(this, kCurrentSwap) = nullptr;
    dropped.push_back(swap);
  }
  void swap_complete_gated()
  {
    auto *&current = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    REQUIRE(current);
    completed.push_back(current);
    uint64_t period = 0;
    const uint64_t time = fFrameInfoPending.take(current->id, nullptr, &period);
    told.push_back({current->id, time, period});
    current = nullptr;
  }
  void finishRequest(IOMFBSwapIORequest *swap, bool complete)
  {
    if (complete) {
      swap_complete_gated();
    } else {
      auto *&current = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
      if (current == swap) current = nullptr;
      dropped.push_back(swap);
    }
  }
  void discardInFlight() {}
  bool swapActive_gated() const { return true; }
  void swapChanged_gated(uint32_t = 0) {}
  void submit(IOMFBSwapIORequest &swap)
  {
    auto **first = &at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
    auto **&last = at<IOMFBSwapIORequest **>(this, kSwapQueueLast);
    if (!last) last = first;
    at<uint32_t>(&swap, kSwapID) = swap.id;
    at<IOMFBSwapIORequest *>(&swap, kSwapNext) = nullptr;
    *last = &swap;
    last = &at<IOMFBSwapIORequest *>(&swap, kSwapNext);
    swap_begin_gated();
  }
  // As drainSwaps_gated and prepareProgrammed do for this display: one swap at a time, each done once its job ran (kDeferAlways).
  SwapDrain drainSwaps_gated(uint64_t)
  {
    auto *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
    if (!swap || at<IOMFBSwapIORequest *>(this, kCurrentSwap)) return {};
    unlink(swap);
    at<IOMFBSwapIORequest *>(this, kCurrentSwap) = swap;
    ++fFrames;
    gopcompose::LayerChange change;
    Job job = fPipe.swapJob(swap->layers, swap->fence != 0, swap->fence, true, &change);
    for (const void *taken : change.taken)
      if (taken) static_cast<const OSObject *>(taken)->retain();
    for (const void *old : change.released)
      if (old) static_cast<const OSObject *>(old)->release();
    REQUIRE(job.kind != Job::kNone);
    job.scanoutFamilyReady = swap->ready;
    retainJob(job);
    Job displaced;
    fWaitingSwap = swap;
    fWaitSerial = job.serial;
    fPipe.pending = true;
    if (gopcompose::offer(fSlot, job, &displaced) == gopcompose::Offer::Merged) releaseJob(displaced);
    return {};
  }

  // One turn of copyLoop.
  bool work()
  {
    if (!fSlot.busy) return false;
    fBusy = fSlot.job;
    fSlot = {};
    const bool retired = !fBusy.fenced || gpuRetired(fBusy.fence);
    fFrameInfoFlipTime = 0;
    const bool flipped = runDpJob(fBusy, retired, fBusy.fenced && retired);
    if (fBusy.serial >= fWaitSerial) state.dpLatch = flipped ? fFrameInfoFlipTime : 0;
    fDoneSerial = fBusy.serial;
    releaseJob(fBusy);
    fBusy = {};
    jobDone();
    return true;
  }
  void jobDone()
  {
    if (fWaitingSwap && fDoneSerial >= fWaitSerial) {
      fWaitSerial = 0;
      jobDonePhysical(this);
    }
  }
  void settle() { for (unsigned i = 0; work(); ++i) REQUIRE(i < 8); }
  void frame() { if (dpu.head.generation && !dpu.head.dark) { ++dpu.head.frame; if (dpu.armed) vblankTick(true); } }
  void timerFires() { if (timer.ms) { timer.ms = 0; vblFired(this, &timer); } }
  void headEvent() { dpHeadChanged(this, &watch, 0); timerFires(); }

  // The driver's own, extracted.
  IOReturn queryDpHead(pianodpd::Request &, pianodpd::HeadMode * = nullptr);
  void finishWaitingSwap(bool);
  bool clearDpFrames();
  bool removeDpHead();
  void setDpGeometry(const pianodpd::Head &);
  bool installDpHead(const pianodpd::Head &, const pianodpd::HeadModes &);
  static void dpHeadChanged(OSObject *, IOInterruptEventSource *, int);
  bool pollDpHead();
  bool tickDp_gated(bool);
  IOService *dpPort();
  void powerDp(bool);
  IOReturn setDpMode(unsigned);
  IOReturn refuseDpMode(unsigned, IOReturn);
  bool runDpJob(const Job &, bool, bool);
  void vblankTick(bool);
  void traceVsync() {}   // the frame timeline: test_gop_frame_trace.py
  bool vblankArm(bool, bool = false);
  static void vblFired(OSObject *, IOTimerEventSource *);
  IOReturn swap_begin_gated();
  static void jobDonePhysical(NativeGopDisplay *);
  static void retainJob(const Job &);
  static void releaseJob(const Job &);
  void queueRefresh(const Job &, bool = false);
  void queueRetry();
  void noteJobFence(const Job &, bool);
  void recordLatch(const PianoDpuFlipRequest &, bool);
  uint64_t shownPeriodNs() const;
  void stageFrameInfo_gated(uint32_t, uint64_t, uint64_t);
  bool panelFenceReady();
};
static bool iomfbSetDisplayRefreshProperties(NativeGopDisplay *) { return true; }

inline NativeGopDisplay *gDisplay;
inline IOService *IOService::copyMatchingService(OSDictionary *match)
{
  if (!strcmp(match->name, "PianoDp")) return &gDisplay->dp;
  REQUIRE(!strcmp(match->name, kPianoDpuServiceClass));
  return &gDisplay->dpu;
}

inline IOReturn IOService::changeMode(pianodpd::Request &r)
{
  REQUIRE(setMode && gDisplay->paused && !gDisplay->fVblankArmed && r.generation == gDisplay->dpGeneration());
  return setMode(*gDisplay, r);
}

inline IOReturn IOService::flip(PianoDpuExternalRequest &r)
{
  REQUIRE(r.flip.size == sizeof r && r.flip.version == kPianoDpuExternalVersion && !r.compressed);
  REQUIRE(!display->lock.held);
  if (during) std::exchange(during, nullptr)(*display);
  if (head.dark || r.generation != head.generation) {
    r.flip.result = kPianoDpuFlipPaused;
    return kIOReturnSuccess;
  }
  frames.push_back(r);
  if (refuseFrames) {
    --refuseFrames;
    r.flip.result = refusal;
    return kIOReturnSuccess;
  }
  if (!r.keepBase && r.flip.surface) {
    const auto need = pianodpu::flip::checkSurface(r.flip, kPianoDpuExternalVersion, nullptr,
        {head.mode.horizontal.active, head.mode.vertical.active, pianodpu::external::kSurfaces.slotBytes});
    CHECK(need.result == kPianoDpuFlipShown && static_cast<IOMemoryDescriptor *>(r.flip.memory)->refs > 1);
  }
  if (r.cursor.op == PianoDpuExternalCursorOp::show)
    CHECK(pianodpu::external::checkCursor(r.cursor).result == kPianoDpuFlipShown);
  if (latchAfter) {
    nowAbs += latchAfter;
    if (vsyncStamp) *vsyncStamp = nowAbs;
    nowAbs += 40;
  }
  if (!sameRegisters) r.flip.flushMask = r.keepBase ? kPianoDpuCursorPipeFlush : 1;
  if (!r.keepBase) {
    picture = r.flip.surface;
    latched.push_back(picture);
  }
  if (r.cursor.op != PianoDpuExternalCursorOp::keep) {
    glyph = r.cursor.op == PianoDpuExternalCursorOp::show ? r.cursor.surface : nullptr;
    x = r.cursor.x;
    y = r.cursor.y;
  }
  r.flip.result = kPianoDpuFlipShown;
  return kIOReturnSuccess;
}
