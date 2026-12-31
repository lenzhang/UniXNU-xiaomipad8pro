// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host doubles for the copy worker's cursor and direct presentation paths
// (test_gop_cursor_path.py). PianoDpu's tests exercise the actual MMIO engine.
#pragma once
#include "../GopSwapAccounting.h"
#include "../GopBootCover.h"
#include "../GopCompose.h"
#include "../GopScale.h"
#include <deque>
#include "../GopFrameInfo.h"
#include "../GopFence.h"
#include "../GopFrameTrace.h"
#include "../GopRefresh.h"
#include "../GopShot.h"
#include "../GopLayerRoles.h"
#include "../GopDesktopTiles.h"
#include "../GopDirectScanout.h"
#include "../GopDirectLeaseStats.h"
#include "../NativeGOPPresenter.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include "../../include/PianoGpuFrame.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"
#include "../../include/PianoTemporary.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <functional>
#include <string>
#include <utility>
#include <vector>

goptiles::Desktop goptiles::desktop;

using gopcompose::Rect;
template <class... Args> void gopLog(Args &&...) {}
#define GOPLOG(...) do { if constexpr (false) gopLog(__VA_ARGS__); } while (false)
template <class T> void OSSafeReleaseNULL(T *&object)
{
  if (object) object->release();
  object = nullptr;
}
class OSObject {
public:
  unsigned refs = 0;
  void retain() { ++refs; }
  void release() { assert(refs); --refs; }
};
// The driver's file-scope table (NativeGopDisplay.cpp, beside gCursorPlane): the route refusals by their named check.
constexpr unsigned kPlaneRouteRefusals = 8;
struct RouteRefusalCount {
  uint32_t reason = 0;
  uint32_t spare = 0;
  uint64_t count = 0;
};
RouteRefusalCount gPlaneRouteRefusals[kPlaneRouteRefusals];
constexpr unsigned kIOMapWriteCombineCache = 0x200;
void invalidateRows(const gopcompose::RowSource &, int64_t, int64_t, int64_t, int64_t) {}
constexpr int kIODirectionOut = 2;
constexpr unsigned kIOMapAnywhere = 1, kIOMapReadOnly = 2, kIOMapCacheMask = 0xf00, kIOMapCopybackCache = 0x300;
int kernel_task;
class IOMemoryMap;
class IOMemoryDescriptor : public OSObject {
public:
  uint64_t length;
  const uint8_t *bytes;
  IOMemoryDescriptor(uint64_t size = 0, const uint8_t *data = nullptr) : length(size), bytes(data) {}
  uint64_t getLength() const { return length; }
  void retain() {}
  void release() {}
  int prepare(int) { return 0; }
  void complete(int) {}
  IOMemoryMap *createMappingInTask(int, int, unsigned);
};
class IOMemoryMap {
public:
  const IOMemoryDescriptor &memory;
  bool owned = false;
  uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(memory.bytes); }
  size_t getLength() const { return memory.length; }
  unsigned getMapOptions() const { return 0; }
  void release() { if (owned) delete this; }
};
IOMemoryMap *IOMemoryDescriptor::createMappingInTask(int, int, unsigned) { return new IOMemoryMap{*this, true}; }
struct IOSurface : OSObject {
  uint32_t format = 'BGRA';
  uint64_t width = 128, height = 128, rowBytes = 512;
  uint32_t seed = 1;
  IOMemoryDescriptor memory;
  uint64_t offset = 0, element = 4;
  uint32_t planes = 0, compression = 0, compression1 = 0;
  bool tiled = false;
  uint32_t cacheMode = 0x400;
  bool ubwcInitialized = true;
  mutable OSObject ubwcValue{1};
  struct Plane { uint64_t width, height, offset, rowBytes, element; } plane{};
  OSObject lease{};
};
uint32_t ioSurfacePlaneCount(const IOSurface *s) { return s->planes; }
uint32_t ioSurfacePixelFormat(const IOSurface *s) { return s->format; }
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *s) { return const_cast<IOMemoryDescriptor *>(&s->memory); }
uint64_t ioSurfacePlaneOffset(const IOSurface *s, unsigned n) { assert(n == 0 && s->planes); return s->plane.offset; }
uint64_t ioSurfaceBaseOffset(const IOSurface *s) { return s->offset; }
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *s, unsigned n) { assert(n == 0 && s->planes); return s->plane.rowBytes; }
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *s, unsigned n) { assert(n == 0 && s->planes); return s->plane.element; }
uint64_t ioSurfacePlaneWidth(const IOSurface *s, unsigned n) { assert(n == 0 && s->planes); return s->plane.width; }
uint64_t ioSurfacePlaneHeight(const IOSurface *s, unsigned n) { assert(n == 0 && s->planes); return s->plane.height; }
uint64_t ioSurfaceBytesPerElement(const IOSurface *s) { return s->element; }
uint64_t ioSurfaceBytesPerRow(const IOSurface *s) { return s->rowBytes; }
bool ioSurfaceIsTiled(IOSurface *s) { return s->tiled; }
uint32_t ioSurfaceCacheMode(const IOSurface *s) { return s->cacheMode; }
OSObject *ioSurfaceCopyValue(const IOSurface *s, const char *, uint32_t *)
{
  if (!s->ubwcInitialized) return nullptr;
  s->ubwcValue.retain();
  return &s->ubwcValue;
}
uint32_t ioSurfaceCompressionType(const IOSurface *s, uint32_t n)
{
  assert(n < s->planes && n <= 1);
  return n ? s->compression1 : s->compression;
}
// The room WindowServer's desktop comes with (Step 93's console: 27983872 bytes for 3200x2136), the descriptor's length here.
uint64_t ioSurfaceAllocSize(const IOSurface *s) { return s->memory.length; }
#ifndef GOP_FRAME_REPLAY
uint32_t ioSurfaceID(const IOSurface *) { return 1; }
#endif
uint64_t ioSurfaceWidth(const IOSurface *s) { return s->width; }
uint64_t ioSurfaceHeight(const IOSurface *s) { return s->height; }
uint32_t ioSurfaceUnlockSeed(const IOSurface *s) { return s->seed; }
struct IOLock {};
IOLock *gCursorPlaneLock;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
void IOLockWakeup(IOLock *, void *, bool) {}
bool gEnabled = true;
uint32_t gFlipLossless = 1;
uint64_t gFlipWithheldUncovered = 0;
bool cursorPlaneEnabled() { return gEnabled; }
uint64_t clockUs = 10000000;
uint64_t mach_absolute_time() { return clockUs; }
inline void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks * 1000; }   // a tick is a microsecond here
uint64_t mach_continuous_time() { return clockUs + 500; }
uint64_t ticketNowUs() { return clockUs; }
void invalidateForRead(const uint8_t *, uint64_t) {}
void *IOMallocData(size_t bytes) { return std::malloc(bytes); }
void IOFreeData(void *p, size_t) { std::free(p); }
constexpr int kIOReturnSuccess = 0, kIOReturnUnsupported = 1, kIOReturnOffline = 2;
using IOReturn = int;
class OSSymbol {};
// The GPU client behind the presenter: it is asked for rows and never for tiles.
struct GpuClient {
  unsigned offers = 0;
  IOSurface *rows = nullptr;   // null: no client answers
  void *decoded = nullptr;
  NGPImage tiles{};
} gGpu;
static OSObject *lookupProduct(uint32_t) { return nullptr; }
gopgpu::Result gopgpu::present(IOMemoryMap *, const Frame &frame)
{
  ++gGpu.offers;
  assert(frame.format == NGP_DECODE_BGRA && frame.product && frame.width == 3200 && frame.height == 2136);
  if (!gGpu.rows) return Result::noClient;
  gGpu.decoded = frame.surface;
  gGpu.tiles = frame.product->layout;
  gGpu.rows->retain();
  frame.product->surface = gGpu.rows;
  frame.product->layout = {0, 0, 12800, 27340800, 0, 0, 0};
  return Result::gpu;
}
struct IOService {
  unsigned acquisitions = 0;
  bool leaseValid = true;
  bool failPlatform = false, emptyLease = false;
  uint64_t blocker = 0;              // the refusal's job or fence, while refusals lasts
  unsigned refusals = UINT32_MAX, asked = 0;
  pianodisplay::LeaseDiagnostic refusal{};
  pianodisplay::LeaseFailure refused{};   // the last answer
  int callPlatformFunction(const char *name, bool, void *arg, void *output, void *waitsFor, void *)
  {
    assert(!std::strcmp(name, "native-adreno-display-lease"));
    ++asked;
    if (refusal.failure != pianodisplay::LeaseFailure::none && !refusals) refusal = {};
    auto &request = *static_cast<PianoDpuDirectRequest *>(arg);
    if (failPlatform)
      return kIOReturnUnsupported;
    auto diagnostic = refusal;
    const auto invalid = pianoDpuLeaseRequestFailure(request);
    if (invalid != pianodisplay::LeaseFailure::none)
      diagnostic = {invalid};
    *static_cast<pianodisplay::LeaseDiagnostic *>(output) = diagnostic;
    refused = diagnostic.failure;
    if (diagnostic.failure != pianodisplay::LeaseFailure::none) {
      if (refusals != UINT32_MAX) --refusals;
      if (waitsFor) *static_cast<uint64_t *>(waitsFor) = diagnostic.failure == refusal.failure ? blocker : 0;
      return kIOReturnUnsupported;
    }
    if (emptyLease)
      return kIOReturnSuccess;
    auto *base = static_cast<IOSurface *>(request.flip.surface);
    request.lease = &base->lease;
    base->lease.retain();
    ++acquisitions;
    return kIOReturnSuccess;
  }
};

struct sysctl_oid {};
struct sysctl_req { void *newptr = nullptr; std::string row; };
int SYSCTL_OUT(sysctl_req *request, const char *row, size_t length)
{
  request->row.assign(row, length);
  return 0;
}

#ifdef GOP_FRAME_REPLAY
#include "frame_replay.h"
#endif
struct DpuModel {   // PianoDpu's DMA4 answer: a flush per shown request, a move when the origin changes, a new surface/seed
  std::vector<PianoDpuCursorRequest> calls;
  const void *surface = nullptr;
  uint32_t seed = 0;
  int32_t x = 0, y = 0;
  bool visible = false;
  bool refuseNext = false;   // one DPU route refusal: NativeGopDisplay must compose the cursor into the desktop
  uint32_t refuseReason = 0; // that refusal's named check (PianoDpu's cursorRoute), as the request carries it
  void *base = nullptr;
  OSObject *lease = nullptr;
  unsigned directFrames = 0, shadowFrames = 0;
  unsigned keptFrames = 0;     // leases ended with their frame left on the panel
  bool uncertain = false;      // a direct flush had no answer: only the shadow settles it
  bool holdDirect = false, stallShadow = false;
  uint32_t refuseDirect = 0;   // PianoDpu's answer to the next direct frame
  unsigned scanoutReads = 0, bootFlips = 0;
#ifdef GOP_FRAME_REPLAY
#include "frame_replay_dpu.inc"
#endif
  // What the pipes fetch, whichever call put it there: the surface, its backing and the plane. No modifier: rows.
  struct Fetch { const void *surface = nullptr, *memory = nullptr; uint64_t offset = 0, rowBytes = 0; uint32_t format = 0, planes = 0;
                 pianodpu::flip::UbwcFrame plane{}; } scanned;
  unsigned compressedFrames = 0;
  bool staleNext = false;      // the surface was drawn again before the latch
  void scan(const PianoDpuFlipRequest &r, const pianodpu::flip::UbwcFrame &plane)
  {
    scanned = {r.surface, r.memory, r.offset, r.rowBytes, r.format, r.planes, plane};
    base = r.surface;
  }
  int callPlatformFunction(const void *, bool, pianodpu::flip::UbwcRequest *u, void *selector, PianoDpuCursorRequest *cursor, void *)
  {
    assert(reinterpret_cast<uintptr_t>(selector) == pianodpu::flip::kPianoDpuFlipUbwc && u->producerComplete);
    assert(u->flip.size == sizeof *u && u->flip.version == pianodpu::flip::kUbwcVersion && u->plane.modifier);
    u->flip.result = kPianoDpuFlipCursorRefused;
    if (staleNext) {
      staleNext = false;
      u->flip.result = kPianoDpuFlipStale;
      return kIOReturnSuccess;
    }
    if (cursor && !(*cursorCall)(*cursor)) return kIOReturnSuccess;
    u->flip.result = kPianoDpuFlipShown;
    u->flip.flushMask = 1;
    ++compressedFrames;
    scan(u->flip, u->plane);
    return kIOReturnSuccess;
  }
  std::function<bool(PianoDpuCursorRequest &)> *cursorCall = nullptr;
  int keepFrame(PianoDpuDirectRequest &request, void *selector, void *info)
  {
    assert(reinterpret_cast<uintptr_t>(selector) == kPianoDpuFlipDirect && !request.flip.surface && !request.lease);
    assert(reinterpret_cast<uintptr_t>(info) == kPianoDpuFlipKeepFrame);
    request.flip.result = kPianoDpuFlipOff;
    if (!lease || uncertain) return kIOReturnSuccess;
    ++keptFrames;
    OSSafeReleaseNULL(lease);   // the scan and the pointer's plane stay
    request.flip.result = kPianoDpuFlipShown;
    return kIOReturnSuccess;
  }
#ifndef GOP_FRAME_REPLAY
  int callPlatformFunction(const void *, bool, PianoDpuDirectRequest *request, void *selector, void *, void *info)
  {
    return keepFrame(*request, selector, info);
  }
#endif
  int callPlatformFunction(const char *, bool, PianoDpuScanoutRequest *request, void *, void *, void *)
  {
    ++scanoutReads;
    const auto *surface = static_cast<const IOSurface *>(base);
    assert(!lease);
    if (!surface) {   // the boot framebuffer itself is scanned
      request->error = request->read(request->context, nullptr, nullptr, 0, 12800);
      return kIOReturnSuccess;
    }
    if (scanned.plane.modifier) {
      const auto &p = scanned.plane;
      auto *object = const_cast<IOSurface *>(surface);
      request->error = request->decode(request->context, object, &object->memory,
          {uint32_t(surface->width), uint32_t(surface->height), p.seed, uint32_t(scanned.offset), uint32_t(scanned.rowBytes),
           uint32_t(p.dataBytes), uint32_t(p.metaOffset), uint32_t(p.metaStride), uint32_t(p.metaBytes)});
      return kIOReturnSuccess;
    }
    IOMemoryMap map{surface->memory};
    request->error = request->read(request->context, surface, &map, surface->offset, surface->rowBytes);
    return kIOReturnSuccess;
  }
};

struct NativeGopDisplay {
  struct SwapState {
    pianodpu::flip::UbwcRequest compressed{};
    uint64_t compressedShown = 0;
    bool frameHeld = false;
    struct {
      const IOSurface *source = nullptr;
      const IOMemoryDescriptor *memory = nullptr;
      uint32_t seed = 0;
      OSObject *rows = nullptr;
      uint64_t offset = 0, stride = 0;
    } decoded;
    gopaccount::Accounting accounting;
    goptrace::Shown shown;
    gopdirect::LeaseStats leaseStats;
    gopdirect::LeaseWaits leaseWaits{};   // default off (limitNs == 0)
    PianoDpuCursorRequest planeCursor{}, directCursor{};
    gopcompose::CursorHoldImage cursorHoldImage;
    // Copy worker only. The DPU independently pins each submitted tile.
    gopcompose::CursorHoldImage tileImage{};
    OSObject *cursorTile = nullptr, *tileOwner = nullptr;
    IOMemoryDescriptor *tileBacking = nullptr;
    struct { const void *glyph = nullptr; } fenceCursor;
    bool fenceCursorNeedsDrain = false;
    gopdirect::Layer layer{};
    PianoDpuDirectRequest direct{};
    gopcompose::Job shadow{};
    gopcompose::ComposeCursor composeCursor{.enabled = true};
    gopcompose::Plan glyph;
    struct {
      gopcompose::Overlay overlay;
      gopcompose::Plan plan;
      Rect onPanel;
    } directShadow;
    gopbootcover::State bootCover;
    bool bootCoverInterrupted = false;
    bool needStrictFence = false;
    uint64_t acquiredFence = 0, needFence = 0, drawAt = 0;
    bool needFenceExact = false;
    uint64_t fenceObservedUs = 0, tracedPage = 0;
    gopfence::Source acquireSource = gopfence::Source::none;
    PianoDpuFlipRequest fallbackFlip{};
#ifdef GOP_FRAME_REPLAY
    gopcompose::fliptrace::JobTable trace;
    gopcompose::Job current, retry;
    uint64_t vsyncStamp = 0, acquireFlips[unsigned(gopfence::Source::count)] = {};
    gopcompose::InFlight<void, gopcompose::fliptrace::JobInfo> flight;
    bool draining = false;
#endif
  } scratch;
  SwapState *fSwapTimeline = &scratch;
  IOLock *fCopyLock = nullptr;
  gopcompose::Slot fSlot;
  using Job = gopcompose::Job;
  struct Mapped { IOMemoryDescriptor *memory; bool cached; };
  unsigned fCursorMode = 1;
  bool fCursorPlaneShown = false, fCursorDisplayOff = false, fRelbufInfo = false;
  bool fDirectEnabled = false;
  enum class NativeRecovery { none, pending, complete };
  NativeRecovery fNativeRecovery = NativeRecovery::none;
  bool fShotEnabled = false;
  gopshot::CaptureState fCapture;
  bool fScaleTerminal = false;
  uint32_t fSurfaceFormat = 0;
  uint64_t fScaledPixels = 0, fRelbufInfoLatch = 0, fLosslessFlips = 0, fCopies = 0, fCopyNs = 0;
  bool fLosslessLayoutLogged = false;
  uint64_t fPlaneSwaps = 0, fPlaneMoves = 0, fPlaneSurfaceChanges = 0, fPlaneSeedChanges = 0;
  uint32_t fPlaneCacheMode = 0;
  uint64_t fPlaneRefusals[unsigned(PianoDpuCursorResult::count)] = {};   // the driver's totals per result
  gopcompose::PanelState fPanel;
  DpuModel dpu, *fDpu = &dpu;
  std::function<bool(PianoDpuCursorRequest &)> combined = [this](PianoDpuCursorRequest &c) { return callCursor(c); };
  NativeGopDisplay() { dpu.cursorCall = &combined; }
  ~NativeGopDisplay()
  {
    dropDecoded();
    std::free(fDirectShadowPixels);
  }
#ifndef GOP_FRAME_REPLAY
  const OSSymbol *fDpuFlipSymbol = nullptr;
#endif
  IOMemoryMap *fScanoutMap = nullptr;
#ifndef GOP_FRAME_REPLAY
  void markScaleTerminal() { fScaleTerminal = true; }
  void traceFlip(const IOSurface *, const PianoDpuFlipRequest &, bool, bool) const {}
  void traceCursor(const PianoDpuCursorRequest &, bool, bool, uint32_t) const {}
#endif
  IOService gpu, *fGpu = &gpu;
  pianodisplay::Fence producer{2, 1ull << 63, 0, 1, 1};
  bool fDirectNeedsShadow = false, fDirectAwaitingBase = false;
  bool fDpuSwaps = false, fUnfinished = false;
  bool fNeedFenced = false, fFrameCovered = false;
  uint32_t issuedFence = 0;
  int32_t fCursorX = 0, fCursorY = 0;
  uint32_t fRefreshPolicy = gopcompose::kRefreshOff, fGpuFenceWaitMs = 0;
  uint64_t fRefreshSkipped = 0, fUnfinishedJobs = 0;
  static uint8_t *bootFramebuffer()
  {
    static std::vector<uint8_t> pixels(size_t(12800) * 2136);
    return pixels.data();
  }
  uint8_t *fScanout = bootFramebuffer();
  uint8_t *fDirectShadowPixels = nullptr;
  uint64_t fWriteNs = 0;
  uint64_t fDirectLastAttempt = 0, fDirectClosedThrough = 0, fDirectShadowSerial = 0, fDirectHits = 0, fDirectFallbacks = 0, fFlips = 0;
  uint64_t fDirectRefused[unsigned(gopdirect::Reason::count)] = {}, fDirectDpuRefused[kPianoDpuFlipResults] = {};
  struct { uint32_t v_width = 3200, v_height = 2136, v_rowBytes = 12800; } fVideo;
  uint64_t fVideoPhys = pianodpu::kSplash;
  OSObject *fDirectSurface = nullptr, *fDirectLease = nullptr;
  IOMemoryDescriptor *fDirectBacking = nullptr;
  struct SurfaceMap { IOSurface *surface = nullptr; } fSurfaceMaps[1];
  unsigned copies = 0, legacy = 0;
  enum class ScaledResult { fallback, retry, shown };
  // The packed copy of a scaled desktop, through the same scaler. Off: a scene without it.
  bool scalerTakes = false;
  unsigned packed = 0;
  ScaledResult runScaledJob(const Job &job)
  {
    if (!scalerTakes || !job.scaledWidth) return ScaledResult::fallback;
    if (!keepDirect()) return ScaledResult::retry;
    assert(!dpu.lease && !fCursorPlaneShown);
    ++packed;
    std::memset(fScanout, 0x5a, size_t(fVideo.v_rowBytes) * fVideo.v_height);
    fScaledPixels = true;
    dpu.base = nullptr;
    dpu.visible = false;
    OSSafeReleaseNULL(fDirectSurface);
    fDirectBacking = nullptr;
    fPanel = {};
    fUnfinished = false;
    return ScaledResult::shown;
  }
  int scaleRecovery(PianoDpuScaleRecovery what)
  {
    return what == PianoDpuScaleRecovery::status ? kIOReturnSuccess : kIOReturnUnsupported;
  }
  void testDeferredAcquire();
  void testLeaseWait();
  bool restoreScaled() { fScaledPixels = false; return true; }
  void dropSurfaceMap(SurfaceMap &entry) { entry = {}; }
  bool readDirectFence(pianodisplay::Fence &out) { out = producer; return true; }
  bool panelFenceReady();
  bool gpuAnswers = true;
  uint64_t sequenceRetired = UINT64_MAX;
  bool readGpuFenceSequence(uint64_t *issued, uint64_t *retired)
  {
    *issued = *retired = sequenceRetired;
    return gpuAnswers;
  }
  bool directLeaseCurrent() { return fDirectLease && gpu.leaseValid; }
  bool directProducerReady(const Job &);
  bool discarded = false;   // a recovery gave up the job that wrote the surface
  bool surfaceDiscarded(const Job &job) { return discarded && job.surfaceAcquire; }
  bool directSourcesCurrent(const Job &);
  void recordDirectLeaseFailure(pianodisplay::LeaseDiagnostic, IOSurface *, IOMemoryDescriptor *,
                                const gopdirect::Surface *);
  static int directStats(sysctl_oid *, void *, int, sysctl_req *);
  bool restoreDirect(bool keepCursor = false);
  bool endDirectLease();
  bool keepDirect(bool keepCursor = false);
  bool releasePanelSurface(bool keepCursor = false, bool dark = false);
  bool copyPanelPicture();
  bool fCopyAnyPicture = false, fBootPixels = true;
  void clearScanout();
  bool runDirectJob(const Job &, bool retired, bool covered, bool &flipped, bool *shown, bool deferFence = false);
  bool planDirectShadow(const Job &, IOSurface *cursor);
  bool composeDirect(const Job &, IOSurface *base, IOSurface *cursor, bool covered, bool *shown);
  void leaveUndrawn(const Job &);
  bool leaveDirectUndrawn(const Job &, bool covered);
  bool runOrdinaryFallback(const Job &, bool retired, bool covered, bool &flipped, bool *shown, bool deferFence);
  bool gpuRetired(uint32_t, bool = false) { return true; }
  gopfence::Acquire waitDirectFallback(const Job &);
  bool waitDirectLease(const Job &, uint64_t blocker, uint64_t started, bool alone);
  bool takeDirectLease(const Job &, IOService *, PianoDpuDirectRequest &, pianodisplay::LeaseDiagnostic &, bool &stale);
  // The fence passes gpuBusyUs from now, or not within the limit; what else happens meanwhile is the test's.
  uint64_t gpuBusyUs = 0;
  unsigned leaseWaits = 0;
  std::function<void()> duringWait;
  bool waitGpuFence(uint64_t fence, bool *answered, uint64_t started, bool exact, uint64_t limitNs, bool alone)
  {
    ++leaseWaits;
    assert(fence == gpu.blocker && !exact && limitNs == scratch.leaseWaits.limitNs);
    assert(alone == gopdirect::leaseBlockedByJob(gpu.refused));
    if (fShotEnabled) assert(fCapture.check(fCapture.epoch, true) == 0);   // a shot can be taken
    uint64_t spent = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - started, &spent);
    assert(spent < limitNs);
    const uint64_t left = (limitNs - spent) / 1000;
    clockUs += gpuBusyUs < left ? gpuBusyUs : left;
    if (duringWait) duringWait();
    *answered = gpuAnswers;
    return gpuAnswers && gpuBusyUs <= left;
  }
  gopfence::WorkerAcquire acquireWorkerFence(const Job &, gopfence::Route);
  unsigned ordinaryAcquires = 0, globalAcquires = 0;
  bool ordinaryReady = true;
  gopfence::Acquire waitJobFence(const Job &job, bool ordinary, uint64_t = 0)
  {
    if (fShotEnabled) assert(fCapture.check(fCapture.epoch, true) == 0);
#ifdef GOP_FRAME_REPLAY
    const uint32_t acquired = replayFence(job);
#else
    const uint32_t acquired = job.fence;
#endif
    clockUs += 10;
    if (ordinary) ++ordinaryAcquires;
    else ++globalAcquires;
    scratch.acquiredFence = acquired;
    return {ordinaryReady, ordinaryReady && job.fenced};
  }
  std::vector<uint32_t> frames;   // the producers the GPU was told about, one per frame shown
  PianoGpuFrame beginFrame() { return {}; }
  void endFrame(PianoGpuFrame &, uint32_t fence) { frames.push_back(fence); }
  bool presentationOnline() const { return true; }
  bool readGpuFences(uint32_t *submitted, uint32_t *retired)
  {
    *submitted = *retired = issuedFence;
    return issuedFence != 0;
  }
  bool findFlipService() { return true; }
  bool clearCursorPlane() { fCursorPlaneShown = false; return true; }
#ifdef GOP_FRAME_REPLAY
#include "frame_replay_members.inc"
#else
  bool dpuFlip(IOSurface *surface, PianoDpuFlipRequest *, bool = false, bool *cursorVisible = nullptr)
  {
    assert(!dpu.lease);
    dpu.base = surface;
    if (!surface) {
      ++dpu.bootFlips;
      if (cursorVisible) *cursorVisible = dpu.visible;
      else dpu.visible = false;
    }
    return true;
  }
#endif
  void noteJobFence(const Job &, bool covered);
  bool runJob(const Job &, bool retired, bool covered, bool *flipped, bool *shown);
  bool coverBootSwap(const Job &, IOSurface *, bool covered);
  static int copyBootArtwork(void *, const OSObject *, IOMemoryMap *, uint64_t, uint32_t);
  static int decodeBootArtwork(void *, OSObject *, OSObject *, const PianoDpuCompressed &);
  int saveBootArtwork(IOMemoryMap *, uint64_t, uint32_t);
  int saveStretched(IOMemoryMap *, uint64_t, uint32_t, pianodpu::overlay::BaseSize);
  std::vector<uint32_t> line;
  uint32_t *fLine = nullptr;
  gopcompose::Tables tables, *fTables = &tables;
  bool ensureBuffers()
  {
    line.resize(fVideo.v_width);
    fLine = line.data();
    return true;
  }
#ifndef GOP_FRAME_REPLAY
  bool drawJob(const Job &job, bool, bool *flipped, bool *shown)
  {
    ++legacy;
    dpu.base = const_cast<void *>(job.base);
    *flipped = fPanel.flipped = job.base != nullptr;
    if (shown) *shown = *flipped;
    fUnfinished = false;
    return true;
  }
#endif
  unsigned pointerCouldMove = 0, staleCopy = 0, abortCopy = 0;
  std::function<void()> moveDuringCopy, afterCopy;
  gopdirect::ShadowResult redrawMovedCursor(const Job &, IOSurface *base, IOSurface *cursor, gopcompose::Overlay &, gopcompose::Rect &onPanel);
  // Every byte of a composition's rectangles is its number: in the staged rows, or, published at once, in the boot framebuffer.
  bool compose(const gopcompose::Plan &plan, const Job &, IOSurface *base, IOSurface *, const gopcompose::Overlay &, const Rect &, bool *done,
               const void * = nullptr, bool = false, bool * = nullptr, bool = false, bool deferPublish = false)
  {
    ++copies;
    // The first composition is the frame's, and the pointer moves meanwhile. The next one is that of its new place.
    pointerCouldMove += scratch.composeCursor.active;
    if (scratch.composeCursor.active && moveDuringCopy) moveDuringCopy();
    // An import of these tiles is busy until the outstanding display lease ends.
    if (base && base->compression && dpu.lease == &base->lease) return true;
    const size_t stride = fVideo.v_rowBytes, bytes = stride * fVideo.v_height;
    if (deferPublish && !fDirectShadowPixels) {
      fDirectShadowPixels = static_cast<uint8_t *>(std::malloc(bytes));
      assert(fDirectShadowPixels);
    }
    const bool refused = copies == staleCopy || copies == abortCopy;
    if (deferPublish || !refused)
      for (unsigned i = 0; i < plan.count; ++i)
        for (int64_t y = plan.rect[i].y; y < plan.rect[i].bottom(); ++y)
          std::memset((deferPublish ? fDirectShadowPixels : fScanout) + size_t(y) * stride + size_t(plan.rect[i].x) * 4, int(copies),
                      size_t(plan.rect[i].w) * 4);
    *done = !refused;
    if (afterCopy) afterCopy();
    return copies == abortCopy;
  }
  bool overlayOf(IOSurface *glyph, int32_t x, int32_t y, gopcompose::Overlay *overlay, const gopcompose::CursorGeometry &geometry = {})
  {
    if (!glyph || glyph->format != gopcompose::kFormatBGRA) return false;
    *overlay = {.visible = true, .x = x, .y = y, .glyph = {0, 0, int32_t(glyph->width), int32_t(glyph->height)}};
    gopcompose::placeCursor(*overlay, geometry);
    return true;
  }
#ifndef GOP_FRAME_REPLAY
  uint32_t callDirect(PianoDpuDirectRequest &request, PianoDpuCursorRequest *cursor = nullptr, bool *cursorVisible = nullptr)
  {
    if (request.flip.surface) {
      assert(request.activeSlots == 1 || request.activeSlots == 3);
      assert((request.activeSlots == 3) == bool(cursor));
      const auto *frame = static_cast<const IOSurface *>(request.flip.surface);
      assert(request.flip.width == frame->width && request.flip.height == frame->height &&
             request.flip.format == (request.plane.modifier ? gopcompose::kFormatBGRALossless : gopcompose::kFormatBGRA));
      if (dpu.refuseDirect) return request.flip.result = std::exchange(dpu.refuseDirect, 0u);   // nothing on the panel changed
      if (cursor) {
        if (cursor->glyph.width > 512 || cursor->glyph.height > 512) {
          cursor->result = PianoDpuCursorResult::size;
          return kPianoDpuFlipCursorRefused;
        }
        assert(callCursor(*cursor));
      } else {
        dpu.visible = false;
      }
      request.flip.flushMask = 1;
      request.flip.latchTimeAbs = clockUs - 100;
      ++dpu.directFrames;
    } else {
      ++dpu.shadowFrames;
      if (dpu.stallShadow) return request.flip.result = kPianoDpuFlipIndeterminate;
      dpu.uncertain = false;
      if (cursorVisible) *cursorVisible = dpu.visible;
      else dpu.visible = false;
    }
    OSSafeReleaseNULL(dpu.lease);
    dpu.lease = static_cast<OSObject *>(request.lease);
    if (dpu.lease) dpu.lease->retain();
    dpu.scan(request.flip, request.plane);
    dpu.uncertain = request.flip.surface && dpu.holdDirect;
    return request.flip.result = dpu.uncertain ? kPianoDpuFlipIndeterminate : kPianoDpuFlipShown;
  }
#endif
  bool fGpuPresenterActive = false;
  uint32_t callDirectFrame(PianoDpuDirectRequest &, const Job &, IOSurface *);
  bool compressedFlip(IOSurface *, PianoDpuFlipRequest &, const pianodpu::flip::UbwcFrame &, bool producerComplete,
                      PianoDpuCursorRequest * = nullptr);
  bool openSource(IOSurface *, gopcompose::RowSource *, Mapped *, bool base);
  bool openDecoded(IOSurface *, IOMemoryDescriptor *, gopcompose::RowSource *, Mapped *);
  void dropDecoded();
  const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *memory, bool *cached)
  {
    *cached = true;
    return memory->bytes;
  }
  IOMemoryDescriptor *fillFlip(IOSurface *, PianoDpuFlipRequest &, bool &lossless, pianodpu::flip::UbwcFrame &);
#ifndef GOP_FRAME_REPLAY
  bool callCursor(PianoDpuCursorRequest &c, bool positionOnly = false)
  {
    assert(!c.glyph.surface || (c.glyph.width <= 512 && c.glyph.height <= 512 && "a desktop is never sent as the DMA4 glyph"));
    if (positionOnly) {
      assert(c.op == PianoDpuCursorOp::update && !c.flipFrame && !c.imageChanged);
      if (!dpu.visible || c.glyph.surface != dpu.surface || c.glyphSeed != dpu.seed) {
        c.result = PianoDpuCursorResult::mapping;
        return false;
      }
    }
    dpu.calls.push_back(c);
    if (dpu.refuseNext) {
      dpu.refuseNext = false;
      c.result = PianoDpuCursorResult::route;
      c.routeReason = dpu.refuseReason;
      return false;
    }
    c.result = PianoDpuCursorResult::shown;
    c.flushed = true;
    c.frame.flushMask = kPianoDpuCursorPipeFlush;
    c.frame.latchTimeAbs = clockUs - 50;
    const bool show = c.glyph.surface != nullptr;
    c.newSurface = show && c.glyph.surface != dpu.surface;
    c.newSeed = show && !c.newSurface && c.glyphSeed != dpu.seed;
    c.moved = show && dpu.visible && !c.newSurface && !c.newSeed && (c.x != dpu.x || c.y != dpu.y);
    dpu.visible = show;
    if (show) {
      dpu.surface = c.glyph.surface;
      dpu.seed = c.glyphSeed;
      dpu.x = c.x;
      dpu.y = c.y;
    }
    return true;
  }
#endif
  // The driver's own cursorRefusal (extracted by test_gop_cursor_path.py): the total per result, the route's checks by name.
  void cursorRefusal(PianoDpuCursorResult r, uint32_t routeReason = 0);
  bool scaleCursor(PianoDpuCursorRequest &, IOSurface *, const gopcompose::Overlay &, bool);
  std::deque<IOSurface> tiles;
  std::deque<std::vector<uint8_t>> storage;
  IOSurface *createBgraSurface(uint64_t w, uint64_t h, uint64_t stride)
  {
    storage.emplace_back(stride * h);
    auto &tile = tiles.emplace_back();
    tile.width = w;
    tile.height = h;
    tile.rowBytes = stride;
    tile.memory = {stride * h, storage.back().data()};
    tile.retain();
    return &tile;
  }
  static IOMemoryDescriptor *fillCursorGlyph(PianoDpuCursorRequest &, IOSurface *, const gopcompose::Overlay &);
  uint32_t fFrameInfoMode = gopframeinfo::kContinuous;
  uint64_t fFrameInfoFlipTime = 0;
  void recordLatch(const PianoDpuFlipRequest &, bool);
  void recordCursor(const PianoDpuCursorRequest &, bool);
  bool fExternal = false, fPhysical = false;
  uint32_t fRefreshHz = 120;
  bool tracedPanel() const { return !fExternal && !fPhysical; }
  uint64_t refreshAbsoluteTime(uint64_t ns) const { return ns * 24 / 1000; }
  std::map<std::string, uint64_t> properties;
  void setProperty(const char *name, uint64_t value, unsigned bits) { assert(bits == 64); properties[name] = value; }
  void traceFence(const Job &, const gopfence::Acquire &, uint64_t fence);
  void traceShown(uint32_t bits);
  void invalidateCursorHoldImage();
  bool runCursorPosition(const Job &);
  void prepareCursorRetry(Job &);
  bool cursorCanOutliveBase(const Job &);
  bool runCursorJob(const Job &job, IOSurface *base, IOSurface *glyph, const gopcompose::Overlay &o, const Rect &onPanel,
                    bool covered, bool &flipped, bool leasedBase = false, bool *uncoveredFlip = nullptr);
};
#ifdef GOP_FRAME_REPLAY
#include "frame_replay_after.inc"
#else
struct { unsigned swapID = 0; } gFlipTraceJob;
#endif
