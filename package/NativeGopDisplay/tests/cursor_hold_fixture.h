// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../GopDisplayHold.h"
#include "../GopLayerRoles.h"
#include "../GopModes.h"
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gopcompose;

struct IOSurfaceOriginAndExtents { uint32_t words[6] = {}; };

struct IOSurface {
  uint64_t width, height;
  int backing = 0;
  uint32_t seed = 1;
  IOSurfaceOriginAndExtents extents{};
};
static uint32_t ioSurfacePixelFormat(const IOSurface *) { return kFormatBGRA; }
static uint64_t ioSurfaceWidth(const IOSurface *s) { return s->width; }
static uint64_t ioSurfaceHeight(const IOSurface *s) { return s->height; }
static const void *ioSurfaceMemory(const IOSurface *s) { return &s->backing; }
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
namespace gophold {
static Verdict check(uint64_t submitted, Time time, uint64_t guard, uint32_t swapID = 0) { return holdTable.check(submitted, time, guard, swapID); }
}
static bool yuvEnabled() { return false; }
static bool gVideoRole = false;
static void iomfbUpdateSwapInfoState(void *, IOMFBSwapIORequest *, unsigned) {}

struct NativeGopDisplay {
  struct SwapDrain { uint64_t pacedWake = 0; bool waitingForTime = false, waitingForHold = false; };
  struct SwapState {
    struct {
      uint32_t swapID = 0;
      uint64_t deferrals = 0, deferredSwaps = 0, cursorBypasses = 0;
    } hold;
    CursorHoldImage cursorHoldImage;
    unsigned cursorBatches = 0;
  } state;
  SwapState *fSwapTimeline = &state;
  Pipeline fPipe;
  LayerRoles fRoles;
  Slot fSlot;
  Busy busy;
  uint64_t done = 0, waitSerial = 0;
  struct { uint32_t v_width = 3200, v_height = 2136; } fVideo;
  unsigned fMaxLayers = 2, fGpuFenceWaitMs = 20;
  bool fExternal = false, fPhysical = false, fFlipMode = true, fCursorMode = true;
  bool fModeActive = false, fModeClosing = false, fPowerPublished = true, fPowerPublishedOn = true;
  bool fTimedPresent = false;
  uint64_t fFrames = 0, fDropped = 0;
  gopmodes::PresentationPace fPresentationPace;
  IOLock lock;
  IOLock *fCopyLock = &lock;
  IOMFBSwapIORequest *current = nullptr, *queue = nullptr, **last = &queue;
  struct Present { Job job; uint64_t flushAt; uint32_t mask; };
  std::vector<Present> presents;
  uint64_t workerFreeAt = 0, fenceReadyAt = 0;
  uint32_t producerFence = 0;
  bool eagerWorker = true, fScaleTerminal = false, fShotEnabled = false;
  bool pendingRetry = false, retried = false, batchSleeping = false;
  unsigned sleepWake = 0;
  uint32_t lastCursorID = 0;
  bool hasCursorID = false;
  struct { void beginWrite() {} void finishWrite() {} } fCapture;

  bool cursorHoldIndependent(IOMFBSwapIORequest *);
  bool cursorBatchBaseReady(IOMFBSwapIORequest *);
  void runCursorBeforeFence(const Job &);
  gophold::Verdict holdDefers(IOMFBSwapIORequest *);
  SwapDrain drainSwaps_gated(uint64_t);
  bool gpuFence(uint32_t *sequence) const { *sequence = producerFence; return true; }
  bool gpuRetired(uint32_t sequence) const { return sequence != producerFence || now.absolute >= fenceReadyAt; }
  bool presentationOnline() const { return true; }
  void traceBegin(uint64_t) {}
  bool clean_queue_gated() const { return !current && queue; }
  bool deferTimedPresent(IOMFBSwapIORequest *) const { return false; }
  static bool cursorPlaneEnabled() { return true; }
  void dropSwap_gated(IOMFBSwapIORequest *, bool) { assert(false); }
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
  bool runCursorPosition(const Job &job)
  {
    assert(job.onlyCursorPosition());
    if (workerFreeAt < now.absolute)
      workerFreeAt = now.absolute;
    workerFreeAt += 45;
    presents.push_back({job, workerFreeAt, 0x2000u});
    return true;
  }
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
  if (state.cursorBatches) {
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
  Job job;
  if (!takeJob(fSlot, busy, &job))
    return;
  // The timing here is a model, in microseconds. An independent move dispatched
  // before the base is ready can finish by itself. A redundant legacy cursor
  // transaction started just before the edge would use the base's margin.
  const bool frame = job.kind == Job::kFull;
  runCursorBeforeFence(job);
  if (job.onlyCursorPosition()) {
    runCursorPosition(job);
  } else {
    auto start = workerFreeAt > now.absolute ? workerFreeAt : now.absolute;
    if (job.fenced && !gpuRetired(job.fence) && start < fenceReadyAt)
      start = fenceReadyAt;
    workerFreeAt = start + (frame ? 100 : 220);
    presents.push_back({job, workerFreeAt, frame ? (job.overlay ? 0x2003u : 3u) : 0x2000u});
  }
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
  dropStaleCursorMove(layers, scanout, fPipe.layers, current->id, lastCursorID, hasCursorID);
  LayerChange change;
  auto job = fPipe.swapJob(layers, !cursorPositionOnly, producerFence, fFlipMode, &change);
  job.cursorPositionOnly = cursorPositionOnly && job.kind == Job::kCursor;
  fFrames += change.base;
  const auto admitted = admitSwap(fSlot, busy, job, change, kDeferAlways);
  waitSerial = admitted.waitSerial;
  if (!waitSerial)
    current = nullptr;
  if (eagerWorker)
    worker();   // A worker scheduled between any two promotions still sees cursorBatches.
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
  void balanced(uint64_t expected)
  {
    const auto &stats = holdTable.stats;
    assert(stats.taken == expected && stats.ended == expected && !holdTable.outstanding());
    assert(!stats.expired && !stats.strays && !stats.failed && !stats.dropped && !stats.refused);
    assert(!d.fDropped && !d.state.cursorBatches && d.queue == nullptr && d.last == &d.queue);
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
  now = 1000;
  const auto hold = s.take();
  auto base = s.base(1);
  auto move = s.move(2);
  now = 2000;
  s.d.submit(base, false);
  assert(s.d.drainSwaps_gated(0).waitingForHold);
  now = 4000;
  s.d.submit(move, true);
  assert(s.d.drainSwaps_gated(0).waitingForHold && s.d.queue == &base);
  s.d.worker();
  assert(s.d.presents.size() == 1 && s.d.presents.back().job.cursorPositionOnly &&
         s.d.presents.back().flushAt < 8333 && holdTable.outstanding() == 1);
  now = 8150;
  s.end(hold);
  assert(!s.d.drainSwaps_gated(0).waitingForHold && s.d.presents.size() == 2);
  s.d.edge(8333);
  assert(s.d.state.hold.cursorBypasses == 1 && s.d.state.hold.deferredSwaps == 1);
  s.balanced(1);
}

static void moveBeforeFence(bool eagerWorker, bool familyReady)
{
  Scene s;
  constexpr uint64_t edge = 8333, nextEdge = 16666;
  auto base = s.base(1);
  auto move = s.move(2);
  base.ready = familyReady ? 1 : 0;
  now = 5800;
  const auto hold = s.take();
  now = 6000;
  s.d.submit(base, false);
  s.d.submit(move, true);
  now = edge - 180;
  s.end(hold);
  s.d.eagerWorker = eagerWorker;
  s.d.fenceReadyAt = edge + 100;
  assert(holdTable.check(base.submittedAt, now, 20000) == gophold::Verdict::go);
  assert(!s.d.drainSwaps_gated(0).waitingForHold);
  if (eagerWorker && !familyReady)
    assert(s.d.presents.size() == 2);  // the worker could take the cursor between promotions
  else
    assert(s.d.presents.empty());      // the base merged before the worker ran
  s.d.worker();
  assert(s.d.presents.size() == 2);
  const auto &cursor = s.d.presents.front();
  const auto &frame = s.d.presents.back();
  assert(cursor.mask == 0x2000 && cursor.job.x1 == 140 && cursor.flushAt < edge);
  assert(frame.mask == 0x2003 && frame.job.fence == s.d.producerFence && frame.flushAt >= s.d.fenceReadyAt);
  s.d.edge(nextEdge);
  s.balanced(1);
}

static void emptyBatchWakesRetry()
{
  Scene s;
  auto base = s.base(1);
  auto stale = s.move(2);
  s.d.lastCursorID = 3;
  s.d.hasCursorID = true;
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
  moveBeforeFence(true, false);
  moveBeforeFence(false, false);
  moveBeforeFence(true, true);
  emptyBatchWakesRetry();
  orderedCases();
  std::puts("cursor holds: two 120-frame streams, independent move, three late-fence schedules, empty batch wake, and nine guarded cases passed");
}
