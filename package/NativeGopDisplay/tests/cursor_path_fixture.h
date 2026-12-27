// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host doubles for the copy worker's cursor and direct presentation paths
// (test_gop_cursor_path.py). PianoDpu's tests exercise the actual MMIO engine.
#pragma once
#include "../GopBootCover.h"
#include "../GopCompose.h"
#include "../GopFence.h"
#include "../GopShot.h"
#include "../GopLayerRoles.h"
#include "../GopDirectScanout.h"
#include "../GopDirectLeaseStats.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include "../../include/PianoTemporary.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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
struct IOMemoryDescriptor {
  uint64_t length = 0;
  const uint8_t *bytes = nullptr;
  uint64_t getLength() const { return length; }
  void retain() {}
  void release() {}
};
class IOMemoryMap {
public:
  const IOMemoryDescriptor &memory;
  uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(memory.bytes); }
  size_t getLength() const { return memory.length; }
};
struct IOSurface : OSObject {
  uint32_t format = 'BGRA';
  uint64_t width = 128, height = 128, rowBytes = 512;
  uint32_t seed = 1;
  IOMemoryDescriptor memory;
  uint64_t offset = 0, element = 4;
  uint32_t planes = 0, compression = 0, compression1 = 0;
  bool tiled = false;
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
uint32_t ioSurfaceCompressionType(const IOSurface *s, uint32_t n)
{
  assert(n < s->planes && n <= 1);
  return n ? s->compression1 : s->compression;
}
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
uint64_t ticketNowUs() { return clockUs; }
void invalidateForRead(const uint8_t *, uint64_t) {}
constexpr int kIOReturnSuccess = 0, kIOReturnUnsupported = 1;
struct IOService {
  unsigned acquisitions = 0;
  bool leaseValid = true;
  bool failPlatform = false, emptyLease = false;
  pianodisplay::LeaseDiagnostic refusal{};
  int callPlatformFunction(const char *name, bool, void *arg, void *output, void *, void *)
  {
    assert(!std::strcmp(name, "native-adreno-display-lease"));
    auto &request = *static_cast<PianoDpuDirectRequest *>(arg);
    if (failPlatform)
      return kIOReturnUnsupported;
    auto diagnostic = refusal;
    const auto invalid = pianoDpuLeaseRequestFailure(request);
    if (invalid != pianodisplay::LeaseFailure::none)
      diagnostic = {invalid};
    *static_cast<pianodisplay::LeaseDiagnostic *>(output) = diagnostic;
    if (diagnostic.failure != pianodisplay::LeaseFailure::none)
      return kIOReturnUnsupported;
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
  unsigned scanoutReads = 0, bootFlips = 0;
  int callPlatformFunction(const char *, bool, PianoDpuScanoutRequest *request, void *, void *, void *)
  {
    ++scanoutReads;
    const auto *surface = static_cast<const IOSurface *>(base);
    assert(surface && !lease);
    IOMemoryMap map{surface->memory};
    request->error = request->read(request->context, surface, &map, surface->offset, surface->rowBytes);
    return kIOReturnSuccess;
  }
};

struct NativeGopDisplay {
  struct SwapState {
    bool conversionStale = false;
    gopdirect::LeaseStats leaseStats;
    PianoDpuCursorRequest planeCursor{}, directCursor{};
    gopcompose::CursorHoldImage cursorHoldImage;
    struct { uint64_t since = 0, deadline = 0; } pendingCursor;
    struct { bool owed = false; } activeCursor;
    struct { const void *glyph = nullptr; } fenceCursor;
    bool fenceCursorNeedsDrain = false;
    gopdirect::Layer layer{};
    PianoDpuDirectRequest direct{};
    gopcompose::Job shadow{};
    gopbootcover::State bootCover;
    bool bootCoverInterrupted = false;
    bool needStrictFence = false;
    uint64_t acquiredFence = 0, needFence = 0, drawAt = 0;
    bool needFenceExact = false;
    uint64_t fenceObservedUs = 0;
    gopfence::Source acquireSource = gopfence::Source::none;
    PianoDpuFlipRequest fallbackFlip{};
  } scratch;
  SwapState *fSwapTimeline = &scratch;
  IOLock *fCopyLock = nullptr;
  gopcompose::Slot fSlot;
  using Job = gopcompose::Job;
  struct Mapped { IOMemoryDescriptor *memory; bool cached; };
  unsigned fCursorMode = 1;
  bool fCursorPlaneShown = false, fCursorDisplayOff = false, fRelbufInfo = false;
  bool fDirectEnabled = false, fDpCursorYield = false;
  enum class NativeRecovery { none, pending };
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
  IOService gpu, *fGpu = &gpu;
  pianodisplay::Fence producer{2, 1ull << 63, 0, 1, 1};
  bool fDirectNeedsShadow = false, fDirectMayFetch = false, fDirectAwaitingBase = false;
  bool fDpuSwaps = false, fUnfinished = false;
  bool fNeedFenced = false, fFrameCovered = false;
  uint32_t issuedFence = 0;
  int32_t fCursorX = 0, fCursorY = 0;
  uint32_t fRefreshPolicy = gopcompose::kRefreshOff, fGpuFenceWaitMs = 0;
  uint64_t fRefreshSkipped = 0, fUnfinishedJobs = 0;
  uint8_t *fScanout = nullptr;
  uint64_t fDirectLastAttempt = 0, fDirectClosedThrough = 0, fDirectShadowSerial = 0, fDirectHits = 0, fDirectFallbacks = 0, fFlips = 0;
  uint64_t fDirectRefused[unsigned(gopdirect::Reason::count)] = {}, fDirectDpuRefused[kPianoDpuFlipResults] = {};
  struct { uint32_t v_width = 3200, v_height = 2136, v_rowBytes = 12800; } fVideo;
  uint64_t fVideoPhys = pianodpu::kSplash;
  OSObject *fDirectSurface = nullptr, *fDirectLease = nullptr;
  IOMemoryDescriptor *fDirectBacking = nullptr;
  struct SurfaceMap { IOSurface *surface = nullptr; } fSurfaceMaps[1];
  unsigned copies = 0, legacy = 0;
  enum class ScaledResult { fallback, retry, shown };
  ScaledResult runScaledJob(const Job &) { return ScaledResult::fallback; }
  bool cursorYieldAllowed = false;
  int scaleRecovery(PianoDpuScaleRecovery what)
  {
    return what == PianoDpuScaleRecovery::cursorYieldRequested && cursorYieldAllowed
        ? kIOReturnSuccess : kIOReturnUnsupported;
  }
  void testLateHandoff(bool eligible);
  bool yieldDirectToDp() { return false; }
  bool restoreScaled() { return true; }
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
  bool directSourcesCurrent(const Job &);
  void recordDirectLeaseFailure(pianodisplay::LeaseDiagnostic, IOSurface *, IOMemoryDescriptor *,
                                const gopdirect::Surface *);
  static int directStats(sysctl_oid *, void *, int, sysctl_req *);
  bool restoreDirect(bool keepCursor = false);
  bool runDirectJob(const Job &, bool retired, bool covered, bool &flipped, bool *shown, bool deferFence = false);
  bool runOrdinaryFallback(const Job &, bool retired, bool covered, bool &flipped, bool *shown, bool deferFence);
  bool runDpCursorShadow(const Job &, bool retired, bool covered);
  bool gpuRetired(uint32_t, bool = false) { return true; }
  gopfence::Acquire waitDirectFallback(const Job &);
  gopfence::WorkerAcquire acquireWorkerFence(const Job &, gopfence::Route);
  unsigned ordinaryAcquires = 0, globalAcquires = 0;
  bool ordinaryReady = true;
  gopfence::Acquire waitJobFence(const Job &job, bool ordinary, uint64_t = 0)
  {
    if (fShotEnabled) assert(fCapture.check(fCapture.epoch, true) == 0);
    clockUs += 10;
    if (ordinary) ++ordinaryAcquires;
    else ++globalAcquires;
    scratch.acquiredFence = job.fence;
    return {ordinaryReady, ordinaryReady && job.fenced};
  }
  bool presentationOnline() const { return true; }
  bool readGpuFences(uint32_t *submitted, uint32_t *retired)
  {
    *submitted = *retired = issuedFence;
    return issuedFence != 0;
  }
  bool findFlipService() { return true; }
  bool clearCursorPlane() { fCursorPlaneShown = false; return true; }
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
  void noteJobFence(const Job &, bool covered);
  bool runJob(const Job &, bool retired, bool covered, bool *flipped, bool *shown);
  bool coverBootSwap(const Job &, IOSurface *, bool covered);
  static int copyBootArtwork(void *, const OSObject *, IOMemoryMap *, uint64_t, uint32_t);
  bool drawJob(const Job &job, bool, bool *flipped, bool *shown)
  {
    ++legacy;
    dpu.base = const_cast<void *>(job.base);
    *flipped = fPanel.flipped = job.base != nullptr;
    if (shown) *shown = *flipped;
    fUnfinished = false;
    return true;
  }
  bool compose(const gopcompose::Plan &, const Job &, IOSurface *, IOSurface *, const gopcompose::Overlay &, const Rect &, bool *done)
  {
    ++copies;
    *done = true;
    return false;
  }
  bool overlayOf(IOSurface *glyph, int32_t x, int32_t y, gopcompose::Overlay *overlay)
  {
    if (!glyph || glyph->format != gopcompose::kFormatBGRA) return false;
    *overlay = {.visible = true, .x = x, .y = y, .glyph = {0, 0, int32_t(glyph->width), int32_t(glyph->height)}};
    return true;
  }
  uint32_t callDirect(PianoDpuDirectRequest &request, PianoDpuCursorRequest *cursor = nullptr, bool *cursorVisible = nullptr)
  {
    if (request.flip.surface) {
      assert(request.activeSlots == 1 || request.activeSlots == 3);
      assert((request.activeSlots == 3) == bool(cursor));
      assert(request.flip.width == 3200 && request.flip.height == 2136 && request.flip.format == gopcompose::kFormatBGRA);
      if (cursor) {
        if (cursor->glyph.width > 128 || cursor->glyph.height > 128) {
          cursor->result = PianoDpuCursorResult::size;
          return kPianoDpuFlipCursorRefused;
        }
        assert(callCursor(*cursor));
      } else {
        dpu.visible = false;
      }
      ++dpu.directFrames;
    } else {
      ++dpu.shadowFrames;
      if (cursorVisible) *cursorVisible = dpu.visible;
      else dpu.visible = false;
    }
    OSSafeReleaseNULL(dpu.lease);
    dpu.lease = static_cast<OSObject *>(request.lease);
    if (dpu.lease) dpu.lease->retain();
    dpu.base = request.flip.surface;
    return kPianoDpuFlipShown;
  }
  uint32_t callDirectFrame(PianoDpuDirectRequest &, const Job &, IOSurface *, bool &);
  bool fGpuPresenterActive = false, produced = false;
  unsigned conversions = 0;
  bool compressedFlip(IOSurface *base, PianoDpuFlipRequest &r, PianoDpuCursorRequest *cursor = nullptr)
  {
    assert(base->lease.refs && base->format == gopcompose::kFormatBGRALossless && r.memory == &base->memory);
    assert(!cursor || (cursor->flipFrame && cursor->producerComplete && cursor->frame.size == sizeof *cursor));
    ++conversions;
    return produced;
  }
  bool openSource(IOSurface *, gopcompose::RowSource *, Mapped *, bool base);
  const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *memory, bool *cached)
  {
    *cached = true;
    return memory->bytes;
  }
  IOMemoryDescriptor *fillFlip(IOSurface *, PianoDpuFlipRequest &, bool &normalized);
  bool callCursor(PianoDpuCursorRequest &c, bool positionOnly = false)
  {
    assert(!c.glyph.surface || (c.glyph.width <= 128 && c.glyph.height <= 128 && "a desktop is never sent as the DMA4 glyph"));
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
  // The driver's own cursorRefusal (extracted by test_gop_cursor_path.py): the total per result, the route's checks by name.
  void cursorRefusal(PianoDpuCursorResult r, uint32_t routeReason = 0);
  static IOMemoryDescriptor *fillCursorGlyph(PianoDpuCursorRequest &, IOSurface *, const gopcompose::Overlay &);
  void recordCursor(const PianoDpuCursorRequest &, bool);
  void invalidateCursorHoldImage();
  bool runCursorPosition(const Job &);
  void prepareCursorRetry(Job &);
  bool cursorCanOutliveBase(const Job &);
  bool runCursorJob(const Job &job, IOSurface *base, IOSurface *glyph, const gopcompose::Overlay &o, const Rect &onPanel,
                    bool covered, bool &flipped, bool leasedBase = false, bool *uncoveredFlip = nullptr);
};
struct { unsigned swapID = 0; } gFlipTraceJob;
