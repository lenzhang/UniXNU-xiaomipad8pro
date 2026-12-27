// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopSwapAccounting.h"

#include "../GopDisplayHold.h"
#include "../GopFence.h"
#include "../GopLayerRoles.h"
#include "../GopModes.h"
#include "../GopRefresh.h"
#include "../GopShot.h"
#include "../GopTimedPresent.h"
#include "../../include/PianoDisplayProducer.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"
#include "iosurface_memory_fixture.h"
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gopcompose;

struct IOSurfaceOriginAndExtents { uint32_t words[6] = {}; };

struct IOSurface {
  uint64_t width, height;
  IOMemoryDescriptor backing{};
  uint32_t seed = 1;
  IOSurfaceOriginAndExtents extents{};
};
static uint32_t ioSurfacePixelFormat(const IOSurface *) { return kFormatBGRA; }
static uint64_t ioSurfaceWidth(const IOSurface *s) { return s->width; }
static uint64_t ioSurfaceHeight(const IOSurface *s) { return s->height; }
static IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *s) { return const_cast<IOMemoryDescriptor *>(&s->backing); }
static uint64_t ioSurfaceBaseOffset(const IOSurface *) { return 0; }
static uint32_t ioSurfaceUnlockSeed(const IOSurface *s) { return s->seed; }
static IOSurfaceOriginAndExtents ioSurfaceOriginAndExtents(const IOSurface *s) { return s->extents; }

struct IOMFBSwapIORequest {
  uint32_t id = 0, mask = 0, drops = 0, ready = 0;
  uint64_t submittedAt = 0;
  IOSurface *surface[kLayers] = {};
  Rect destination[kLayers] = {};
  IOMFBSwapIORequest *next = nullptr, **prev = nullptr;
};
using IOMFBSwapIORequestHeadName = IOMFBSwapIORequest *;
constexpr auto kSwapID = offsetof(IOMFBSwapIORequest, id);
constexpr auto kSwapLayers = offsetof(IOMFBSwapIORequest, mask);
constexpr auto kSwapDropReasons = offsetof(IOMFBSwapIORequest, drops);
constexpr auto kSwapFenceReady = offsetof(IOMFBSwapIORequest, ready);
constexpr auto kSwapSubmittedAt = offsetof(IOMFBSwapIORequest, submittedAt);
constexpr auto kSwapMainSurface = offsetof(IOMFBSwapIORequest, surface);
constexpr auto kSwapLayerDestRect = offsetof(IOMFBSwapIORequest, destination);
constexpr auto kSwapNext = offsetof(IOMFBSwapIORequest, next);
constexpr auto kSwapPrev = offsetof(IOMFBSwapIORequest, prev);
constexpr auto kSwapLayerCount = kLayers;

template<class T, class Object>
T &at(Object *obj, size_t offset)
{
  return *reinterpret_cast<T *>(reinterpret_cast<unsigned char *>(obj) + offset);
}

struct IOLock { bool held = false; unsigned wakes = 0; };
static void IOLockLock(IOLock *l) { assert(!l->held); l->held = true; }
static void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
static void IOLockWakeup(IOLock *l, void *, bool) { assert(l->held); ++l->wakes; }

static gophold::Table holdTable;
static gophold::Time now{0};
static uint64_t mach_continuous_time() { return now.continuous; }
static uint64_t mach_absolute_time() { return now.absolute; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns / 1000; }
static void absolutetime_to_nanoseconds(uint64_t time, uint64_t *out) { *out = time * 1000; }
static uint64_t refreshAbsoluteTime(uint64_t ns) { return ns / 1000; }
namespace gophold {
static Verdict check(uint64_t submitted, Time time, uint64_t guard, uint32_t swapID = 0) { return holdTable.check(submitted, time, guard, swapID); }
}
static bool yuvEnabled() { return false; }
static bool gVideoRole = false;
static uint64_t ticketNowUs() { return now.absolute; }
struct { uint32_t swapID = 0; } gFlipTraceJob;
static void iomfbUpdateSwapInfoState(void *, IOMFBSwapIORequest *, unsigned) {}

using event_t = void *;
constexpr IOReturn kIOReturnTimeout = 1;
constexpr int THREAD_UNINT = 0, TIMEOUT_URGENCY_SYS_CRITICAL = 1, TIMEOUT_URGENCY_LEEWAY = 2, THREAD_WAITING = 3;
constexpr auto THREAD_CONTINUE_NULL = nullptr;
static uint64_t gGpuWatchWakes, gGpuWatchTimeouts, gGpuFencePollTicks;
static void IOSleep(unsigned) { assert(false); }
static int assert_wait_timeout_with_leeway(event_t, int, int, uint32_t, int, int) { assert(false); return 0; }
static void thread_block(decltype(THREAD_CONTINUE_NULL)) { assert(false); }

struct OSSymbol {};
static const OSSymbol surfaceFenceName, *gSurfaceFenceSymbol = &surfaceFenceName;

// The GPU as the display worker sees it: the ring's 64-bit sequence and the
// record of the desktop page. Time passes only while the worker sleeps.
struct IOService {
  static constexpr uint64_t kProgram = 0x100000005, kWriter = 0x100000002, kLaterWriter = 0x100000004;
  enum class Page { pending, laterWriter, unknown };
  void *context;
  void (*advance)(void *, uint64_t);
  Page page = Page::pending;
  uint64_t writerDone = UINT64_MAX, programDone = UINT64_MAX, lostAt = UINT64_MAX;
  unsigned queries = 0;

  uint64_t retired() const
  {
    return now.absolute >= programDone ? kProgram : now.absolute >= writerDone ? kWriter : kWriter - 1;
  }
  bool answers() const { return now.absolute < lostAt; }
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *pa, void *out, void *, void *)
  {
    assert(name == &surfaceFenceName && !wait && *static_cast<uint64_t *>(pa) == 0x40001000);
    ++queries;
    if (!answers())
      return kIOReturnTimeout;
    const uint64_t writer = page == Page::laterWriter && now.absolute >= writerDone ? kLaterWriter : kWriter;
    *static_cast<NativeAdrenoSurfaceFenceReply *>(out) = {kProgram + 7, retired(), writer, writer, page != Page::unknown, 0};
    return kIOReturnSuccess;
  }
  IOReturn callPlatformFunction(const char *name, bool, void *arg1, void *arg2, void *arg3, void *)
  {
    if (std::strcmp(name, "native-adreno-fence-sequence") == 0) {
      if (!answers())
        return kIOReturnTimeout;
      *static_cast<uint64_t *>(arg1) = kProgram + 7;
      *static_cast<uint64_t *>(arg2) = retired();
      return kIOReturnSuccess;
    }
    assert(std::strcmp(name, "native-adreno-display-fence-watch") == 0);
    const uint64_t end = now.absolute + *static_cast<uint64_t *>(arg2) / 1000;
    uint64_t wake = end;
    for (const uint64_t event : {writerDone, programDone, lostAt})
      if (event > now.absolute && event < wake)
        wake = event;
    advance(context, wake);
    now = wake;
    *static_cast<pianodisplay::FenceWake *>(arg3) = pianodisplay::FenceWake::Event;
    return wake == end ? kIOReturnTimeout : kIOReturnSuccess;
  }
};

struct NativeGopDisplay {
  struct SwapDrain { uint64_t pacedWake = 0; bool waitingForTime = false, waitingForHold = false; };
  struct SwapState {
    gopaccount::Accounting accounting;
    struct {
      uint32_t swapID = 0;
      uint64_t deferrals = 0, deferredSwaps = 0, cursorBypasses = 0;
    } hold;
    CursorHoldImage cursorHoldImage;
    struct CursorCommit { uint64_t since = 0, deadline = 0; bool owed = false; } pendingCursor, activeCursor;
    struct { uint64_t opened = 0, cutoff = 0, period = 0; } cursorWait;
    struct { uint64_t early = 0, advanced = 0, unknown = 0, maxDist = 0, earlyPicked = 0, earlyWriter = 0, earlyGlobal = 0; uint32_t earlySwap = 0; } surfFenceCheck;
    struct { uint64_t hits = 0, misses = 0, kept = 0, saved = 0; } surfFencePick;
    uint64_t acquireWaitNs[unsigned(gopfence::Source::count)] = {}, acquireFallbacks = 0;
    uint64_t fenceObservedUs = 0, acquiredFence = 0, drawAt = 0;
    gopfence::Source acquireSource = gopfence::Source::none;
    bool drainingCursor = false;
    struct { const void *glyph = nullptr; int32_t x = 0, y = 0; bool pending = false; } fenceCursor;
    bool fenceCursorNeedsDrain = false;
    Job current;
    uint32_t lastCursorSwapID = 0, markedCursor = 0;
    bool hasCursorSwapID = false;
    void markCursorSwap(uint32_t id) { markedCursor = id; }
  } state;
  SwapState *fSwapTimeline = &state;
  Pipeline fPipe;
  LayerRoles fRoles;
  Slot fSlot;
  Busy busy;
  uint64_t done = 0, waitSerial = 0;
  struct { uint32_t v_width = 3200, v_height = 2136; } fVideo;
  unsigned fMaxLayers = 2, fGpuFenceWaitMs = 20;
  uint32_t fRefreshHz = 120;
  bool fExternal = false, fPhysical = false, fFlipMode = true, fCursorMode = true;
  bool fModeActive = false, fModeClosing = false, fPowerPublished = true, fPowerPublishedOn = true;
  bool fTimedPresent = false;
  bool fTimedEstimate = false;
  bool fVblankArmed = true;
  uint64_t fTimedVblankStamp = 0, fTimedEstimates = 0;
  uint64_t fTimedPeriod = 8333;
  goptimed::VblankPhase fTimedPhase;
  uint64_t fFrames = 0, fDropped = 0;
  gopcompose::PanelState fPanel;
  struct { void take(uint32_t) {} } fSubmitTimes;
  bool fDirectBarrier = false, fCopyStop = false, fCursorPlaneShown = true, fScaleTerminal = false, fShotEnabled = false;
  struct { bool canPresent() const { return true; } } fPanelPower;
  gopshot::CaptureState fCapture;
  struct {
    unsigned kicks = 0;
    bool pending = false;
    void interruptOccurred(void *, void *, int) { ++kicks; pending = true; }
  } jobDone, *fJobDone = &jobDone;
  enum class NativeRecovery { none, pending };
  NativeRecovery fNativeRecovery = NativeRecovery::none;
  bool fDpCursorYield = false;
  int scaleRecovery(PianoDpuScaleRecovery) { return kIOReturnTimeout; }
  IOService *fGpu = nullptr;
  uint32_t fGpuFencePollMode = gopfence::Deadline;
  const char *fGpuFenceSymbol = "fences", *fGpuFenceEventSymbol = nullptr;
  bool fLateBoostRegistered = false;
  struct FencePollTiming { uint64_t waits = 0, sleeps = 0, sleepNs = 0, lateSleeps = 0; } fFencePollTiming[2];
  uint64_t fGpuWaits = 0, fGpuTimeouts = 0, fGpuEventWakes = 0, fGpuSliceWakes = 0, fGpuWaitNs = 0, fGpuWaitMaxNs = 0;
  gopmodes::PresentationPace fPresentationPace;
  IOLock lock;
  IOLock *fCopyLock = &lock;
  IOMFBSwapIORequest *current = nullptr, *queue = nullptr, **last = &queue;
  struct Present { Job job; uint64_t flushAt; uint32_t mask; };
  std::vector<Present> presents;
  std::vector<uint32_t> completedCursors;
  uint64_t workerFreeAt = 0, fenceReadyAt = 0;
  uint32_t producerFence = 0;
  bool eagerWorker = true;
  bool pendingRetry = false, retried = false, batchSleeping = false;
  unsigned sleepWake = 0;
  bool cursorHoldIndependent(IOMFBSwapIORequest *, bool fenceLane = false);
  IOMFBSwapIORequest *unlinkQueuedSwap_gated(IOMFBSwapIORequest *);
  void drainFenceCursor_gated();
  void noteIdleSwap(bool) {}
  bool cursorVblankEligible() const { return !fExternal && !fPhysical; }
  bool hasQueuedBase(IOMFBSwapIORequest *) const;
  uint64_t cursorCommitDeadline(IOMFBSwapIORequest *);
  void observeVblankStamp_gated();
  void invalidateCursorHoldImage();
  bool cursorCanOutliveBase(const Job &);
  void openFenceCursor(const Job &);
  uint64_t serviceFenceCursor();
  void closeFenceCursor(bool retired);
  void takeFenceCursor(bool close);
  void releaseHeldCursor();
  uint64_t nextFenceCursorCutoff(uint64_t, uint64_t) const;
  bool waitGpuFence(uint64_t, bool *, uint64_t, bool);
  bool readGpuFenceSequence(uint64_t *, uint64_t *);
  uint32_t querySurfaceFence(const IOSurface *, NativeAdrenoSurfaceFenceReply &);
  uint64_t pickSurfaceFence(const Job &);
  bool checkSurfaceFence(const Job &, uint32_t, uint64_t, uint64_t &);
  gopfence::Acquire waitDirectFallback(const Job &);
  gopfence::Acquire waitJobFence(const Job &, bool, uint64_t started = mach_absolute_time());
  gopfence::Acquire waitProducerFence(const Job &, bool, uint64_t);
  gopfence::WorkerAcquire acquireWorkerFence(const Job &, gopfence::Route);
  bool presentationOnline() const { return true; }
  void lateBoost(IOService *, uint64_t, bool) {}
  bool runCursorPosition(const Job &job)
  {
    assert(!lock.held && fCursorPlaneShown && job.onlyCursorPosition() && job.overlay == state.cursorHoldImage.surface);
    assert(!fShotEnabled || (fCapture.epoch & 1));   // a shot never reads the plane while it moves
    presents.push_back({job, now.absolute, 0x2000});
    return true;
  }
  void completeDisplaySwap_gated(IOMFBSwapIORequest *swap)
  {
    assert(!lock.held && swap == current && swap->id == state.markedCursor);
    completedCursors.push_back(swap->id);
    current = nullptr;
  }
  gophold::Verdict holdDefers(IOMFBSwapIORequest *);
  SwapDrain drainSwaps_gated(uint64_t);
  bool clean_queue_gated() const { return !current && queue; }
  bool deferTimedPresent(IOMFBSwapIORequest *) const { return false; }
  static bool cursorPlaneEnabled() { return true; }
  void dropSwap_gated(IOMFBSwapIORequest *swap, bool) { assert(current == swap); current = nullptr; }
  void dropHeldSwap_gated(IOMFBSwapIORequest *swap, IOMFBSwapIORequestHeadName *)
  {
    assert(swap == queue);
    queue = swap->next;
    if (queue)
      queue->prev = &queue;
    else
      last = &queue;
    ++fDropped;
  }
  void submit(IOMFBSwapIORequest &swap, bool cursor)
  {
    swap.submittedAt = now.continuous;
    swap.prev = cursor ? &queue : last;
    swap.next = *swap.prev;
    *swap.prev = &swap;
    if (swap.next)
      swap.next->prev = &swap.next;
    else
      last = &swap.next;
  }
  void worker();
  void program_hardware_gated(bool cursorPositionOnly);
  void edge(uint64_t vblank)
  {
    assert(waitSerial && !fSlot.busy && busy.serial && !presents.empty() && presents.back().flushAt < vblank);
    assert(finishJob(busy, &done, waitSerial));
    waitSerial = 0;
    current = nullptr;
  }
};

constexpr auto kCurrentSwap = offsetof(NativeGopDisplay, current);
constexpr auto kSwapQueueFirst = offsetof(NativeGopDisplay, queue);
constexpr auto kSwapQueueLast = offsetof(NativeGopDisplay, last);

inline void NativeGopDisplay::worker()
{
  if (fModeActive || !fPowerPublishedOn)
    return;
  if (state.drainingCursor) {
    if (!batchSleeping) {
      batchSleeping = true;
      sleepWake = lock.wakes;
    }
    return;
  }
  if (batchSleeping && lock.wakes == sleepWake)
    return;
  batchSleeping = false;
  if (pendingRetry) {
    pendingRetry = false;
    retried = true;
  }
  if (busy.serial)
    return;
  if (fSlot.job.onlyCursorPosition() && now.absolute < state.pendingCursor.deadline)
    return;
  Job job;
  if (!takeJob(fSlot, busy, &job))
    return;
  const auto cursor = state.pendingCursor;
  state.pendingCursor = {};
  // The host uses absolute microseconds. A separate position arm doesn't
  // occupy the worker through the vblank. The base waits only for its fence.
  const bool frame = job.kind == Job::kFull;
  uint64_t start = workerFreeAt > now.absolute ? workerFreeAt : now.absolute;
  const uint64_t cutoff = cursor.deadline > start ? cursor.deadline : start;
  const bool split = frame && job.cursorPositionOnly && job.fenced && fenceReadyAt > cutoff;
  if (split) {
    Job move = job;
    move.kind = Job::kCursor;
    start = cutoff + 45;
    presents.push_back({move, start, 0x2000u});
  }
  if (job.fenced && start < fenceReadyAt)
    start = fenceReadyAt;
  workerFreeAt = start + (frame ? 100 : job.onlyCursorPosition() ? 45 : 220);
  presents.push_back({job, workerFreeAt, frame ? (job.overlay && !split ? 0x2003u : 3u) : 0x2000u});
  if (!frame && !waitSerial)
    finishJob(busy, &done, 0);
}

inline void NativeGopDisplay::program_hardware_gated(bool cursorPositionOnly)
{
  SwapLayers raw{};
  raw.mask = uint8_t(current->mask);
  raw.geometryMask = raw.mask;
  SlotKind kinds[kLayers] = {};
  for (unsigned i = 0; i < kLayers; ++i) {
    raw.surface[i] = current->surface[i];
    raw.destination[i] = current->destination[i];
    auto *s = current->surface[i];
    if (s)
      kinds[i] = slotKind(i, ioSurfacePixelFormat(s), s->width, s->height, fVideo.v_width, fVideo.v_height);
  }
  auto layers = fMaxLayers > 1 ? fRoles.resolve(raw, kinds, &fPipe.layers) : raw;
  auto scanout = layers;
  dropStaleCursorMove(layers, scanout, fPipe.layers, current->id, state.lastCursorSwapID, state.hasCursorSwapID);
  LayerChange change;
  auto job = fPipe.swapJob(layers, !cursorPositionOnly, producerFence, fFlipMode, &change);
  job.cursorPositionOnly = cursorPositionOnly && job.kind == Job::kCursor;
  fFrames += change.base;
  const auto admitted = admitSwap(fSlot, busy, job, change, kDeferAlways);
  if (admitted.hadJob && !fSlot.job.cursorPositionOnly)
    state.pendingCursor = {};
  waitSerial = admitted.waitSerial;
  if (!waitSerial)
    current = nullptr;
  if (eagerWorker)
    worker();   // A worker scheduled between promotions still sees the open drain.
}

struct Scene {
  NativeGopDisplay d;
  IOSurface scanout{3200, 2136}, nextBase{3200, 2136}, glyph{64, 64};

  Scene()
  {
    holdTable = {};
    d.fRoles.kind[0] = SlotKind::base;
    d.fRoles.kind[3] = SlotKind::cursor;
    d.fPipe.layers.surface[0] = &scanout;
    d.fPipe.layers.surface[1] = d.fPipe.layers.surface[3] = &glyph;
    d.state.cursorHoldImage = {&glyph, &glyph.backing, glyph.seed, {0, 0, 64, 64}};
  }
  auto base(uint32_t id)
  {
    IOMFBSwapIORequest s{.id = id, .mask = 1, .ready = 1};
    s.surface[0] = &nextBase;
    return s;
  }
  auto move(uint32_t id, int x = 140)
  {
    IOMFBSwapIORequest s{.id = id, .mask = 8};
    s.surface[3] = &glyph;
    s.destination[3] = {x, 200, 64, 64};
    return s;
  }
  uint64_t take() { return holdTable.take(this, now); }
  void end(uint64_t hold)
  {
    ++d.producerFence;
    assert(holdTable.end(this, hold));
  }
  void balanced(uint64_t expected, unsigned dropped = 0)
  {
    const auto &stats = holdTable.stats;
    assert(stats.taken == expected && stats.ended == expected && !holdTable.outstanding());
    assert(!stats.expired && !stats.strays && !stats.failed && !stats.dropped && !stats.refused);
    assert(d.fDropped == dropped && !d.state.drainingCursor && d.queue == nullptr && d.last == &d.queue);
  }
};

static void lateRelease(bool holdCoversBase)
{
  Scene s;
  for (unsigned frame = 0; frame < 120; ++frame) {
    const uint64_t vblank = (frame + 1) * 1000000ull / 120;
    auto base = s.base(2 * frame + 1);
    base.ready = holdCoversBase ? 0 : 1;   // exercise GPU retirement and the family's ready bit
    auto move = s.move(2 * frame + 2, 140 + int(frame));
    now = vblank - 2400;
    const uint64_t early = holdCoversBase ? s.take() : 0;
    now = vblank - 2200;
    s.d.submit(base, false);
    now = vblank - 2000;
    const uint64_t hold = holdCoversBase ? early : s.take();
    now = vblank - 1800;
    s.d.submit(move, true);
    if (holdCoversBase) {
      // Both requests are queued as the preceding presentation finishes.
      // The producer and worker provide their events late in this interval.
      now = vblank - 180;
      s.end(hold);
    } else {
      // The cursor's timestamp is covered. The older base must still make
      // the edge even while the later producer hold remains outstanding.
      now = vblank - 180;
      assert(holdTable.check(move.submittedAt, now, 20000) == gophold::Verdict::wait);
    }
    const auto result = s.d.drainSwaps_gated(0);
    assert(!result.waitingForHold && !result.waitingForTime && s.d.presents.size() == frame);
    s.d.worker();
    assert(s.d.presents.size() == frame + 1);
    const auto &p = s.d.presents.back();
    assert(p.mask == 0x2003 && p.job.fenced && p.job.fence == s.d.producerFence &&
           p.job.x1 == 140 + int(frame) && p.job.cursorPositionOnly && !p.job.onlyCursorPosition());
    s.d.edge(vblank);
    if (!holdCoversBase) {
      now = vblank;
      s.end(hold);
    }
  }
  assert(s.d.fFrames == 120 && s.d.state.hold.cursorBypasses == 120 && !s.d.state.hold.deferredSwaps);
  s.balanced(120);
}

static void moveDuringHold()
{
  Scene s;
  s.d.fGpuFenceWaitMs = 100;
  now = 1000;
  const auto hold = s.take();
  auto base = s.base(1);
  now = 2000;
  s.d.submit(base, false);
  assert(s.d.drainSwaps_gated(0).waitingForHold);
  for (unsigned i = 1; i <= 3; ++i) {
    const uint64_t edge = i * 8333;
    s.d.fTimedPhase.anchor = edge;
    auto move = s.move(i + 1, 140 + int(i));
    now = edge + 700;
    s.d.submit(move, true);
    assert(s.d.drainSwaps_gated(0).waitingForHold && s.d.queue == &base);
    s.d.worker();
    assert(s.d.presents.size() == i - 1);
    now = edge + 8333 - 500;
    s.d.worker();
    assert(s.d.presents.size() == i && s.d.presents.back().job.cursorPositionOnly &&
           s.d.presents.back().job.x1 == 140 + int(i) && s.d.presents.back().flushAt < edge + 8333 &&
           holdTable.outstanding() == 1);
  }
  now = 33500;
  s.end(hold);
  assert(!s.d.drainSwaps_gated(0).waitingForHold && s.d.presents.size() == 4);
  s.d.edge(41665);
  assert(s.d.state.hold.cursorBypasses == 3 && s.d.state.hold.deferredSwaps == 1);
  s.balanced(1);
}

static void measuredSequence(bool producerHeld)
{
  Scene s;
  s.d.fTimedPhase.observe(1, s.d.fTimedPeriod);
  for (unsigned frame = 1; frame <= 120; ++frame) {
    const uint64_t edge = frame * 1000000ull / 120;
    const uint64_t nextEdge = (frame + 1) * 1000000ull / 120;
    s.d.fTimedPhase.observe(edge, s.d.fTimedPeriod);
    now = edge + 600;
    const auto hold = producerHeld ? s.take() : 0;
    auto base = s.base(frame * 2);
    auto move = s.move(frame * 2 + 1, 140 + int(frame));
    s.d.submit(base, false);
    now = edge + 700;
    s.d.submit(move, true);
    s.d.fenceReadyAt = edge + 1100;
    const auto drain = s.d.drainSwaps_gated(0);
    assert(drain.waitingForHold == producerHeld && s.d.presents.size() == frame - 1);
    if (producerHeld) {
      s.d.worker();
      assert(s.d.presents.size() == frame - 1);
      now = edge + 1100;
      s.end(hold);
      assert(!s.d.drainSwaps_gated(0).waitingForHold);
    }
    s.d.worker();
    assert(s.d.presents.size() == frame);
    const auto &present = s.d.presents.back();
    assert(present.mask == 0x2003 && present.job.x1 == 140 + int(frame) && present.job.fenced &&
           present.flushAt >= edge + 1100 && present.flushAt < nextEdge);
    s.d.edge(nextEdge);
  }
  assert(s.d.fFrames == 120 && s.d.state.hold.cursorBypasses == 120);
  s.balanced(producerHeld ? 120 : 0);
}

static void unqualifiedPhase()
{
  Scene s;
  now = 8000;
  const auto hold = s.take();
  auto base = s.base(1);
  s.d.submit(base, false);
  // A delivered interrupt just after rearm can carry a pending status bit.
  // A single timestamp must not make the worker hold a cursor across an edge.
  s.d.fTimedPhase.observe(8333, s.d.fTimedPeriod);
  auto move = s.move(2);
  now = 9033;
  s.d.submit(move, true);
  assert(s.d.drainSwaps_gated(0).waitingForHold);
  s.d.worker();
  assert(s.d.presents.size() == 1 && s.d.presents.back().flushAt == 9078);
  now = 10000;
  s.end(hold);
  assert(!s.d.drainSwaps_gated(0).waitingForHold && s.d.presents.size() == 2);
  s.d.edge(16666);
  s.balanced(1);
}

static void drainBeforeVblankAction()
{
  Scene s;
  constexpr uint64_t period = 8333, edge = 3 * period;
  s.d.fTimedPhase.observe(edge - 2 * period, period);
  s.d.fTimedPhase.observe(edge - period, period);
  s.d.fTimedVblankStamp = edge;
  now = edge + 700;
  auto base = s.base(1);
  auto move = s.move(2);
  s.d.submit(base, false);
  s.d.submit(move, true);
  s.d.fenceReadyAt = edge + 1100;
  assert(!s.d.drainSwaps_gated(0).waitingForHold);
  assert(s.d.fTimedPhase.anchor == edge);
  s.d.worker();
  assert(s.d.presents.size() == 1 && s.d.presents.back().mask == 0x2003);
  s.d.observeVblankStamp_gated();
  assert(s.d.fTimedPhase.anchor == edge);
  s.d.edge(edge + period);
  s.balanced(0);
}

static void lateFence()
{
  Scene s;
  constexpr uint64_t edge = 8333, nextEdge = 16666;
  s.d.fTimedPhase.anchor = edge;
  auto base = s.base(1);
  auto move = s.move(2);
  now = edge + 700;
  s.d.submit(base, false);
  s.d.submit(move, true);
  s.d.fenceReadyAt = 26000;
  assert(!s.d.drainSwaps_gated(0).waitingForHold);
  s.d.worker();
  assert(s.d.presents.size() == 2);
  const auto &cursor = s.d.presents.front();
  const auto &frame = s.d.presents.back();
  assert(cursor.mask == 0x2000 && cursor.job.x1 == 140 && cursor.flushAt == nextEdge - 500 + 45);
  assert(frame.mask == 3 && frame.job.fence == s.d.producerFence && frame.flushAt >= s.d.fenceReadyAt);
  s.d.edge(33332);
  s.balanced(0);
}

constexpr uint64_t kPeriod = 8333, kFirst = 2 * kPeriod;

// The worker takes the waiting job, as copyLoop does.
static void takeForWorker(NativeGopDisplay &d)
{
  assert(takeJob(d.fSlot, d.busy, &d.state.current));
  d.state.activeCursor = d.state.pendingCursor;
  d.state.activeCursor.owed = d.state.current.kind == Job::kFull && d.state.current.cursorPositionOnly;
  d.state.pendingCursor = {};
}

// The desktop as PROGRAM hands it over with the per-surface acquire.
static void programSurface(NativeGopDisplay &d)
{
  auto &job = d.fSlot.job;
  assert(d.fSlot.busy && job.kind == Job::kFull && job.fenced);
  job.surfaceAcquire = true;
  job.fenceSequence = IOService::kProgram;
  job.fence = uint32_t(IOService::kProgram);
}

// The two ways the worker reaches the wait: at once, or once the lease was
// refused inside runDirectJob, whose capture write is open by then.
static gopfence::Acquire acquire(NativeGopDisplay &d, gopfence::Route route)
{
  const auto worker = d.acquireWorkerFence(d.state.current, route);
  assert(worker.deferred == (route == gopfence::Route::tryLease));
  if (!worker.deferred)
    return worker.fence;
  assert(!d.state.fenceCursor.glyph);
  d.fCapture.beginWrite();
  const auto fence = d.waitDirectFallback(d.state.current);
  assert(d.fCapture.epoch & 1);
  d.fCapture.finishWrite();
  return fence;
}

// A window frame whose producer hangs, twice in a row. The surface acquire
// refuses to read it until the hang guard ends the wait, and the pointer takes
// every refresh throughout: before, across and after the first timeout.
static void stalledWindowFrames(bool merged, gopfence::Route route, IOService::Page page, bool recovery)
{
  Scene s;
  now = kFirst + 700;
  s.d.fTimedPhase.anchor = s.d.fTimedVblankStamp = kFirst;
  s.d.fGpuFenceWaitMs = 1000;
  s.d.eagerWorker = false;
  s.d.fShotEnabled = true;

  struct Timeline {
    NativeGopDisplay &d;
    Scene &s;
    uint64_t edge = kFirst;
    unsigned submitted = 0, latched = 0;
    bool submittedThisEdge = true;
    IOMFBSwapIORequest *base = nullptr;
    uint64_t serial = 0;

    void submitMoves()
    {
      // Head insertion can expose a stale position after the newest one.
      auto stale = s.move(4 * submitted + 6, 100);
      auto newest = s.move(4 * submitted + 7, 141 + int(submitted));
      d.submit(stale, true);
      d.submit(newest, true);
      assert(!d.drainSwaps_gated(0).waitingForHold);
      assert(d.current == base && d.waitSerial == serial && d.busy.serial == serial);
      assert(!d.queue && d.last == &d.queue);
      ++submitted;
      submittedThisEdge = true;
    }
    void latch()
    {
      edge += kPeriod;
      now = edge;
      assert(d.fCursorPlaneShown && d.presents.size() == latched + 1);
      const auto &cursor = d.presents[latched];
      assert(cursor.mask == 0x2000u && cursor.flushAt < edge && cursor.flushAt >= edge - kPeriod &&
             cursor.job.x1 == 141 + int(latched));
      ++latched;
      d.fTimedVblankStamp = d.fTimedPhase.anchor = edge;
      submittedThisEdge = false;
    }
    void advance(uint64_t target)
    {
      assert(!(d.fCapture.epoch & 1));   // shots stay available while the worker sleeps
      if (d.jobDone.pending) {   // the kick from the opened lane reaches the work loop
        d.jobDone.pending = false;
        d.drainFenceCursor_gated();
      }
      for (;;) {
        if (!submittedThisEdge && edge + 700 <= target) {
          now = edge + 700;
          submitMoves();
        }
        if (edge + kPeriod > target)
          return;
        latch();
      }
    }
  } timeline{s.d, s};
  IOService hung{&timeline, [](void *ctx, uint64_t target) { static_cast<Timeline *>(ctx)->advance(target); }};
  hung.page = page;
  s.d.fGpu = &hung;
  if (recovery)
    s.d.fNativeRecovery = NativeGopDisplay::NativeRecovery::pending;

  for (unsigned frame = 1; frame <= 2; ++frame) {
    const uint64_t started = now.absolute;
    const unsigned latchedBefore = timeline.latched;
    if (page == IOService::Page::laterWriter)
      hung.writerDone = started + 30 * kPeriod;
    auto base = s.base(4000 * frame + 1);
    auto firstMove = s.move(4 * timeline.submitted + 7, 141 + int(timeline.submitted));
    s.d.submit(base, false);
    if (merged)
      s.d.submit(firstMove, true);
    assert(!s.d.drainSwaps_gated(0).waitingForHold && s.d.current == &base);
    programSurface(s.d);
    assert(s.d.fSlot.job.cursorPositionOnly == merged);
    const uint64_t serial = s.d.waitSerial;
    takeForWorker(s.d);
    timeline.base = &base;
    timeline.serial = serial;
    if (!merged) {   // the move beats the worker to its wait
      s.d.submit(firstMove, true);
      s.d.drainSwaps_gated(0);
      assert(s.d.queue == &firstMove && s.d.state.fenceCursorNeedsDrain);
    }
    ++timeline.submitted;
    timeline.submittedThisEdge = true;

    const unsigned kicks = s.d.jobDone.kicks;
    const auto fence = acquire(s.d, route);
    assert(s.d.jobDone.kicks == kicks + !merged);
    // No early read: neither the flip nor the copy path may touch the frame.
    assert(!fence.retired && !fence.covered && !s.d.state.fenceObservedUs);
    assert(verdict(s.d.state.current, fence.retired, kRefreshAlways, false, false) == Verdict::Unfinished);
    assert(s.d.state.surfFenceCheck.early == (page == IOService::Page::laterWriter ? frame : 0) &&
           s.d.state.acquireFallbacks == (page == IOService::Page::pending ? 0 : frame));
    // One guard bounds the surface wait, its PROGRAM fallback and a recovery's second acquire.
    assert(now.absolute == started + 1000000 && s.d.fGpuTimeouts == frame * (recovery ? 2 : 1));
    assert(timeline.latched == latchedBefore + 120 && !s.d.state.fenceCursor.glyph && !s.d.state.cursorWait.cutoff);
    assert(s.d.fCursorPlaneShown && !s.d.state.activeCursor.owed && !(s.d.fCapture.epoch & 1));
    assert(s.d.current == &base && s.d.busy.serial == serial);
    assert(finishJob(s.d.busy, &s.d.done, serial));
    s.d.waitSerial = 0;
    s.d.current = nullptr;
    s.d.state.activeCursor = {};
    s.d.state.current = {};
    timeline.base = nullptr;
    timeline.serial = 0;

    // Past the timeout and before the next window frame, the ordinary cursor
    // job moves the pointer. The position that ended the wait is on its edge.
    timeline.latch();
    for (unsigned i = 0; i < 3; ++i) {
      now = timeline.edge + 700;
      timeline.submitMoves();
      s.d.worker();
      timeline.latch();
    }
    now = timeline.edge + 700;
  }
  assert(timeline.latched == 2 * (120 + 1 + 3));
  s.balanced(0);
}

static void cursorMovesPastStalledWindowFrames()
{
  using Page = IOService::Page;
  using gopfence::Route;
  unsigned cases = 0;
  for (bool merged : {false, true})
    for (auto route : {Route::ordinary, Route::tryLease})
      for (auto page : {Page::pending, Page::laterWriter, Page::unknown}) {
        stalledWindowFrames(merged, route, page, false);
        ++cases;
      }
  for (bool merged : {false, true})   // a live lease and a recovery wait for the PROGRAM producer
    for (bool recovery : {false, true}) {
      stalledWindowFrames(merged, recovery ? Route::ordinary : Route::global, Page::pending, recovery);
      ++cases;
    }
  std::printf("cursor lane: %u stalled window frame cases, 248 refreshes each, one release per refresh and no early read\n", cases);
}

// Where the last position goes when the wait ends in the middle of a refresh.
static void laneClosesOnTheVerdict()
{
  constexpr uint64_t cutoff = kFirst + kPeriod - 500;
  enum class End { ready, early, atCutoff, late, lost, stopped };
  for (auto route : {gopfence::Route::ordinary, gopfence::Route::tryLease})
    for (auto end : {End::ready, End::early, End::atCutoff, End::late, End::lost, End::stopped}) {
      Scene s;
      s.d.eagerWorker = false;
      s.d.fShotEnabled = true;
      s.d.fTimedPhase.anchor = s.d.fTimedVblankStamp = kFirst;
      s.d.fGpuFenceWaitMs = 1000;
      now = kFirst + 700;
      auto base = s.base(1);
      auto move = s.move(2, 150);
      s.d.submit(base, false);
      s.d.submit(move, true);
      s.d.drainSwaps_gated(0);
      assert(s.d.state.pendingCursor.deadline == cutoff);
      programSurface(s.d);
      takeForWorker(s.d);
      IOService gpu{nullptr, [](void *, uint64_t) {}};
      s.d.fGpu = &gpu;
      if (end == End::ready) {   // the worker is late, but the frame needs no wait at all
        gpu.writerDone = 0;
        now = cutoff + 100;
      }
      if (end == End::early) gpu.writerDone = kFirst + 1100;
      if (end == End::atCutoff) gpu.writerDone = cutoff;
      if (end == End::late) gpu.writerDone = cutoff + 3000;
      if (end == End::lost) gpu.lostAt = kFirst + 2000;
      if (end == End::stopped) s.d.fCopyStop = true, gpu.lostAt = kFirst + 2000;
      const auto fence = acquire(s.d, route);
      const bool drawn = end != End::lost && end != End::stopped;
      assert(fence.retired == drawn && fence.covered == drawn);
      if (end == End::ready || end == End::early || end == End::stopped) {
        // The base takes the position along. A stopping worker writes nothing.
        assert(s.d.presents.empty() && s.d.state.activeCursor.owed);
      } else {
        // The frame is late, or a lost GPU means it is never drawn.
        assert(s.d.presents.size() == 1 && !s.d.state.activeCursor.owed);
        assert(s.d.presents[0].job.x1 == 150 && s.d.presents[0].flushAt == (end == End::lost ? kFirst + 2000 : cutoff));
      }
      assert(s.d.state.current.cursorPositionOnly && s.d.state.current.x1 == 150);
    }
}

static void cursorBatchTracksQueuedBase()
{
  for (bool dropBase : {false, true}) {
    Scene s;
    constexpr uint64_t edge = 8333, cutoff = 2 * edge - 500;
    s.d.fTimedPhase.anchor = edge;
    now = edge + 700;
    const auto hold = s.take();
    auto base = s.base(1);
    auto old = s.move(2, 140);
    auto latest = s.move(3, 150);
    old.drops = 2;
    s.d.submit(base, false);
    s.d.submit(old, true);
    s.d.submit(latest, true);
    // The flagged older move may itself be covered by the hold. The
    // deadline still comes from the live base farther down the queue.
    assert(s.d.drainSwaps_gated(0).waitingForHold);
    s.d.worker();
    assert(s.d.state.pendingCursor.deadline == cutoff && s.d.presents.empty());

    now = edge + 1100;
    if (dropBase)
      base.drops = 2;
    s.end(hold);
    assert(!s.d.drainSwaps_gated(0).waitingForHold);
    s.d.worker();
    assert(s.d.presents.size() == 1);
    const auto &present = s.d.presents.back();
    assert(present.job.x1 == 150 && present.flushAt < cutoff);
    assert(present.mask == (dropBase ? 0x2000u : 0x2003u));
    if (!dropBase)
      s.d.edge(2 * edge);
    s.balanced(1, dropBase ? 2 : 1);
  }
}

static void cursorOnlyCadence()
{
  Scene s;
  for (unsigned frame = 1; frame <= 120; ++frame) {
    const uint64_t edge = frame * 1000000ull / 120;
    s.d.fTimedPhase.anchor = edge;
    now = edge + 700;
    auto move = s.move(frame, 140 + int(frame));
    s.d.submit(move, true);
    assert(!s.d.drainSwaps_gated(0).waitingForHold);
    s.d.worker();
    assert(s.d.presents.size() == frame && s.d.presents.back().mask == 0x2000 &&
           s.d.presents.back().flushAt == edge + 745 && s.d.presents.back().job.x1 == 140 + int(frame));
  }
  assert(s.d.fFrames == 0);
  s.balanced(0);
}

static void transitionDuringHold(bool mode, bool sleep)
{
  Scene s;
  s.d.fTimedPhase.anchor = 8333;
  now = 8800;
  const auto hold = s.take();
  auto base = s.base(1);
  auto move = s.move(2);
  now = 9033;
  s.d.submit(base, false);
  s.d.submit(move, true);
  assert(s.d.drainSwaps_gated(0).waitingForHold);
  s.d.worker();
  assert(s.d.fSlot.job.onlyCursorPosition() && s.d.state.pendingCursor.deadline == 16166 && s.d.presents.empty());
  s.d.fModeActive = mode;
  s.d.fPowerPublishedOn = mode;
  s.d.invalidateCursorHoldImage();
  now = {sleep ? 5020000u : 20000u, 20000};
  s.d.worker();
  assert(s.d.presents.empty() && !s.d.state.pendingCursor.deadline && !s.d.state.cursorHoldImage.surface);
  s.d.fModeActive = false;
  s.d.fPowerPublishedOn = true;
  s.d.fTimedPhase.reset();
  s.end(hold);
  assert(!s.d.drainSwaps_gated(0).waitingForHold && s.d.presents.size() == 1);
  assert(s.d.presents.back().mask == 0x2003 && s.d.presents.back().flushAt > now.absolute);
  s.d.edge(33332);
  s.balanced(1);
}

static void emptyBatchWakesRetry()
{
  Scene s;
  auto base = s.base(1);
  auto stale = s.move(2);
  s.d.state.lastCursorSwapID = 3;
  s.d.state.hasCursorSwapID = true;
  s.d.pendingRetry = true;
  now = 1000;
  const auto hold = s.take();
  now = 2000;
  s.d.submit(base, false);
  s.d.submit(stale, true);
  assert(s.d.drainSwaps_gated(0).waitingForHold);
  assert(s.d.batchSleeping && s.d.pendingRetry && !s.d.fSlot.busy && s.d.presents.empty());
  s.d.worker();
  assert(s.d.retried && !s.d.batchSleeping && s.d.presents.empty());
  s.end(hold);
  assert(!s.d.drainSwaps_gated(0).waitingForHold);
  s.d.edge(8333);
  s.balanced(1);
}

static void orderedCases()
{
  for (unsigned test = 0; test < 9; ++test) {
    Scene s;
    IOSurface otherGlyph{64, 64};
    now = {1000, 1000};
    const auto hold = s.take();
    auto swap = s.move(1);
    switch (test) {
    case 0: swap.surface[3] = &otherGlyph; break;
    case 1: ++s.glyph.seed; break;
    case 2: s.d.fModeActive = true; break;
    case 3: s.d.fPowerPublishedOn = false; break;
    case 4:
      s.d.fExternal = true;
      s.d.fFlipMode = false;
      s.d.fMaxLayers = 1;
      s.d.fPipe.layers.surface[1] = s.d.fPipe.layers.surface[3] = nullptr;
      swap = s.base(1);
      break;
    case 5: swap.destination[3].x = -8; break;
    case 6: swap.surface[3] = nullptr; break;
    case 7:
      s.d.fSlot.busy = s.d.fPipe.forcedRefreshJob(&s.d.fSlot.job);
      assert(s.d.fSlot.busy);
      break;
    case 8: s.glyph.extents = {{0, 0, 24, 24}}; break;
    }
    now = {2000, 2000};
    s.d.submit(swap, test != 4);
    assert(s.d.drainSwaps_gated(0).waitingForHold && s.d.presents.empty() && !s.d.state.hold.cursorBypasses);
    // Continuous time advanced in sleep while the awake-time guard did not.
    if (test == 3)
      now = {5002000, 2100};
    if (test == 2 || test == 3) {
      s.d.state.cursorHoldImage = {};
      s.d.fModeActive = false;
      s.d.fPowerPublishedOn = true;
      assert(s.d.drainSwaps_gated(0).waitingForHold);
    }
    s.end(hold);
    assert(!s.d.drainSwaps_gated(0).waitingForHold && s.d.presents.size() == 1);
    assert(s.d.presents.back().job.fenced && !s.d.presents.back().job.cursorPositionOnly &&
           s.d.presents.back().job.fence == s.d.producerFence);
    if (test == 4)
      assert(s.d.presents.back().job.kind == Job::kFull && !s.d.presents.back().job.flip && s.d.presents.back().mask == 3 &&
             s.d.presents.back().job.base == &s.nextBase);
    assert(!s.d.state.hold.cursorBypasses && s.d.state.hold.deferredSwaps == 1);
    s.balanced(1);
  }
}

int main()
{
  lateRelease(true);
  lateRelease(false);
  moveDuringHold();
  measuredSequence(false);
  measuredSequence(true);
  unqualifiedPhase();
  drainBeforeVblankAction();
  cursorBatchTracksQueuedBase();
  lateFence();
  cursorMovesPastStalledWindowFrames();
  laneClosesOnTheVerdict();
  cursorOnlyCadence();
  transitionDuringHold(true, false);
  transitionDuringHold(false, true);
  transitionDuringHold(false, false);
  emptyBatchWakesRetry();
  orderedCases();
  std::puts("cursor latches: five 120-refresh streams, late hold and fence, three transitions, empty drain wake, and nine ordered cases passed");
}
