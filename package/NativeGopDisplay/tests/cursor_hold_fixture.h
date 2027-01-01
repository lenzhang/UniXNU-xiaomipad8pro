// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopSwapAccounting.h"

#include "../GopDisplayHold.h"
#include "../GopFence.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"
#include "../GopLayerRoles.h"
#include "../GopModes.h"
#include "../GopRefresh.h"
#include "../GopShot.h"
#include "../GopTimedPresent.h"
#include "../../include/PianoDisplayProducer.h"
#include "../../include/PianoGpuFrame.h"
#include "../GopInFlight.h"
#include "../GopFrameInfo.h"
#include "../SwapChainTimeline.h"
#include "iosurface_memory_fixture.h"
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gopcompose;
namespace gopcompose::fliptrace { constexpr uint64_t kNoEntry = ~0ull; }
template<class T, class Object>
T &at(Object *obj, T Object::*field) { return obj->*field; }

struct IOSurfaceOriginAndExtents { uint32_t words[6] = {}; };

class OSObject {
public:
  void retain() const {}
  void release() const {}
};
struct IOSurface : OSObject {
  IOSurface(uint64_t w, uint64_t h) : width(w), height(h) {}
  uint64_t width, height;
  IOMemoryDescriptor backing{};
  uint32_t seed = 1;
  IOSurfaceOriginAndExtents extents{};
};
static uint32_t ioSurfacePixelFormat(const IOSurface *) { return kFormatBGRA; }
static uint64_t ioSurfaceWidth(const IOSurface *s) { return s->width; }
static uint64_t ioSurfaceHeight(const IOSurface *s) { return s->height; }
static IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *s) { return const_cast<IOMemoryDescriptor *>(&s->backing); }
static uint32_t ioSurfaceUnlockSeed(const IOSurface *s) { return s->seed; }
static IOSurfaceOriginAndExtents ioSurfaceOriginAndExtents(const IOSurface *s) { return s->extents; }

struct IOMFBSwapIORequest {
  uint32_t id = 0, mask = 0, drops = 0, ready = 0;
  uint64_t submittedAt = 0;
  IOSurface *surface[kLayers] = {};
  Rect destination[kLayers] = {};
  Rect source[kLayers] = {};
  IOMFBSwapIORequest *next = nullptr, **prev = nullptr;
};
using IOMFBSwapIORequestHeadName = IOMFBSwapIORequest *;
constexpr auto kSwapID = offsetof(IOMFBSwapIORequest, id);
constexpr auto kSwapLayers = offsetof(IOMFBSwapIORequest, mask);
constexpr auto kSwapDropReasons = offsetof(IOMFBSwapIORequest, drops);
constexpr auto kSwapFenceReady = offsetof(IOMFBSwapIORequest, ready);
constexpr auto kSwapSubmittedAt = offsetof(IOMFBSwapIORequest, submittedAt);
constexpr auto kSwapMainSurface = offsetof(IOMFBSwapIORequest, surface);
constexpr auto kSwapLayerSourceRect = offsetof(IOMFBSwapIORequest, source);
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
namespace gophold {
static Verdict check(uint64_t submitted, Time time, uint64_t guard, uint32_t swapID = 0) { return holdTable.check(submitted, time, guard, swapID); }
}
static void iomfbUpdateSwapInfoState(void *, IOMFBSwapIORequest *, unsigned) {}
struct IOService { void callPlatformFunction(void *, bool, void *, void *, void *, void *) {} };
static void admitScanout(IOService *, bool, const Job &, const LayerChange &) {}
static void vc_progress_set(bool, int) {}
static void PE_initialize_console(void *, int) {}
constexpr bool FALSE = false;
constexpr int kPEDisableScreen = 0;
#define GOPLOG(...) ((void)0)

static uint64_t refreshAbsoluteTime(uint64_t ns) { return ns / 1000; }
static uint32_t gFlipTraceJob;
static struct { uint64_t lastSwapEntry; } flipTraceRing, *gFlipTrace = &flipTraceRing;
struct NativeGopDisplay {
  struct SwapDrain { uint64_t pacedWake = 0; bool waitingForTime = false, waitingForHold = false; };
  struct SwapState : gopswap::SwapChainTimeline {
    gopaccount::Accounting accounting;
    struct {
      uint32_t swapID = 0;
      uint64_t deferrals = 0, deferredSwaps = 0, cursorBypasses = 0;
    } hold;
    CursorHoldImage cursorHoldImage;
    ComposeCursor composeCursor;
    BootHandoff bootHandoff;
    InFlight<IOMFBSwapIORequest> flight;
    bool draining = false, completingCursor = false;
    Job programmed, current, moving, removedMove;
    Admission admission;
    struct { uint32_t get(uint64_t serial) const { return uint32_t(serial); } } trace;
    uint32_t lastCursorSwapID = 0;
    bool hasCursorSwapID = false;
  } state;
  SwapState *fSwapTimeline = &state;
  Pipeline fPipe;
  LayerRoles fRoles;
  Slot fSlot;
  Busy fBusy;
  uint64_t fDoneSerial = 0, fWaitSerial = 0, fAbortSerial = 0, fCopyRequestTime = 0, fCopiesSkipped = 0;
  uint64_t fFirstFrameMs = 0, fLastFrameTime = 0, fSecondStart = 0, fSecondFrames = 0, fPeakFps = 0;
  uint64_t fDeferred = 0, fDeferNs = 0, fDeferMaxNs = 0;
  unsigned fDefer = kDeferAlways;
  IOService *fGpu = nullptr;
  bool fDpuSwaps = false, fLastFlipped = false, fFrameInfoMode = true, fRelbufInfo = true;
  unsigned fFrameInfoSend = 1;
  int32_t fFrameInfoPhaseUs = 0;
  gopframeinfo::Pending fFrameInfoPending;
  gopframeinfo::Stats fFrameInfoStats;
  void *fDpuSwapSymbol = nullptr;
  IOService *dpuService(bool) { return nullptr; }
  IOMFBSwapIORequest *fWaitingSwap = nullptr;
  static void retainJob(const Job &) {}
  static void releaseJob(const Job &) {}
  static void traceComplete(unsigned, uint64_t) {}
  void admitProgrammed(IOMFBSwapIORequest *, const LayerChange &);
  bool completeInFlight();
  struct { struct { uint32_t refresh16_16 = 0; } mode; } fDpMode;
  uint64_t shownPeriodNs() const;
  void stageFrameInfo_gated(uint32_t, uint64_t, uint64_t);
  void discardInFlight();
  void finishRequest(IOMFBSwapIORequest *, bool);
  void swap_complete_gated() { assert(false); }
  std::vector<uint32_t> completed, dropped;
  std::vector<uint64_t> stamps;
  void completeDisplaySwap_gated(IOMFBSwapIORequest *swap)
  {
    assert(!lock.held && swap == current && !state.flight.readers);
    completed.push_back(swap->id);
    stamps.push_back(fFrameInfoPending.absoluteLatch);
    if (state.completingCursor) state.noteFinished(swap->id);
    else state.noteComplete(swap->id);
    current = nullptr;
  }
  struct { uint32_t v_width = 3200, v_height = 2136; } fVideo;
  unsigned fMaxLayers = 2, fGpuFenceWaitMs = 20;
  uint32_t fRefreshHz = 120;
  bool fExternal = false, fPhysical = false, fFlipMode = true, fCursorMode = true;
  bool fModeActive = false, fModeClosing = false, fPowerPublished = true, fPowerPublishedOn = true;
  bool fTimedPresent = false;
  uint64_t fFrames = 0, fDropped = 0;
  gopmodes::PresentationPace fPresentationPace;
  IOLock lock;
  IOLock *fCopyLock = &lock;
  IOMFBSwapIORequest *current = nullptr, *queue = nullptr, **last = &queue;
  uint32_t producerFence = 0;
  bool fCopyStop = false, fDirectBarrier = false, fShotEnabled = true, fDirectNeedsShadow = false;
  bool fCursorPlaneShown = true, latch = true, readyGlyph = false;
  PanelState fPanel;
  struct { bool canPresent() { return true; } } fPanelPower;
  struct {
    bool active = false;
    void beginWrite() { assert(!active); active = true; }
    void finishWrite() { assert(active); active = false; }
  } fCapture;
  struct Event { void interruptOccurred(void *, void *, int) {} } event, *fJobDone = &event;
  uint64_t fRelbufInfoLatch = 0, fTimedVblankStamp = 0;
  int32_t fCursorX = 0, fCursorY = 0;
  void traceBegin(uint64_t serial) { gFlipTraceJob = uint32_t(serial); }
  bool directLeaseCurrent() { return true; }
  uint32_t querySurfaceFence(IOSurface *, NativeAdrenoSurfaceFenceReply &reply) {
    reply.matched = true;
    reply.target = 5;
    reply.retired = readyGlyph ? 5 : 4;
    return NativeAdrenoSurfaceFenceAnswerReply;
  }
  bool overlayOf(IOSurface *, int x, int y, Overlay *o, const CursorGeometry &g = {}) { *o = {true, x, y, {0,0,64,64}}; placeCursor(*o, g); return true; }
  unsigned presented = 0;
  bool runCursorJob(const Job &move, IOSurface *base, IOSurface *, const Overlay &, Rect, bool, bool &, bool) {
    assert(!base && !move.base && !lock.held && fCapture.active && move.kind == Job::kCursor);
    if (latch) { ++presented; fRelbufInfoLatch = now.absolute; }
    return latch;
  }
  uint64_t cursorWaitSlice(uint64_t &);
  void showWaitingCursor();
  bool cursorHoldIndependent(IOMFBSwapIORequest *);
  IOMFBSwapIORequest *unlinkQueuedSwap_gated(IOMFBSwapIORequest *);
  SwapDrain drainSwaps_gated(uint64_t);
  gophold::Verdict holdDefers(IOMFBSwapIORequest *);
  void program_hardware_gated(bool cursorPositionOnly);
  void retireBootDisplayedSurface() {}
  bool clean_queue_gated() const { return !current && queue; }
  PianoGpuFrame beginFrame() { return {}; }
  void endFrame(PianoGpuFrame &, uint32_t) {}
  bool deferTimedPresent(IOMFBSwapIORequest *) const { return false; }
  static bool cursorPlaneEnabled() { return true; }
  void dropSwap_gated(IOMFBSwapIORequest *swap, bool shown)
  {
    assert(!shown && !lock.held && !current && queue == swap && swap->prev == &queue);
    assert(swap->next ? swap->next->prev == &swap->next : last == &swap->next);
    unlinkQueuedSwap_gated(swap);
    dropped.push_back(swap->id);
    state.onAbortSwap(swap->id);
  }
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
    state.noteSubmit(swap.id);
    swap.submittedAt = now.continuous;
    swap.prev = cursor ? &queue : last;
    swap.next = *swap.prev;
    *swap.prev = &swap;
    if (swap.next)
      swap.next->prev = &swap.next;
    else
      last = &swap.next;
  }
};

constexpr auto kCurrentSwap = &NativeGopDisplay::current;
constexpr auto kSwapQueueFirst = &NativeGopDisplay::queue;
constexpr auto kSwapQueueLast = &NativeGopDisplay::last;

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
  if (layers.surface[1] && (layers.mask & 2)) {
    const unsigned slot = fRoles.cursorSlot();
    const auto *s = current->surface[slot];
    layers.cursor = cursorGeometry(current->source[slot], current->destination[slot], s->width, s->height);
  }
  auto scanout = layers;
  dropStaleCursorMove(layers, scanout, fPipe.layers, current->id, state.lastCursorSwapID, state.hasCursorSwapID);
  LayerChange change;
  auto job = fPipe.swapJob(layers, !cursorPositionOnly, producerFence, fFlipMode, &change);
  job.cursorPositionOnly = cursorPositionOnly && job.kind == Job::kCursor;
  assert(state.draining && !lock.held);
  state.accounting.cursorOnly = raw.mask == 8;
  if (state.accounting.cursorOnly) state.markCursorSwap(current->id);
  state.programmed = job;
  admitProgrammed(current, change);
  // A worker scheduled between promotions cannot split this batch.
  assert(state.draining && !current);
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
};

#include "full_cursor_gate.inc"
