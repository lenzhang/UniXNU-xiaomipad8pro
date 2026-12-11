// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host doubles for NativeGopDisplay::runCursorJob (test_gop_cursor_path.py): the cursor swap path from the family's slots
// (GopLayerRoles.h) through the pipeline (GopCompose.h) to the DMA4 request and the plane_swaps/plane_moves counters.
#pragma once
#include "../GopCompose.h"
#include "../GopLayerRoles.h"
#include "../GopDirectScanout.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#define OSSafeReleaseNULL(p) ((p) = nullptr)
#define GOPLOG(...) ((void)0)
using gopcompose::Rect;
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
};
struct IOSurface {
  uint32_t format = 'BGRA';
  uint64_t width = 128, height = 128, rowBytes = 512;
  uint32_t seed = 1;
  IOMemoryDescriptor memory;
  uint64_t offset = 0, element = 4;
  uint32_t planes = 0, compression = 0, compression1 = 0;
  bool tiled = false;
  struct Plane { uint64_t width, height, offset, rowBytes, element; } plane{};
};
uint32_t ioSurfacePlaneCount(const IOSurface *s) { return s->planes; }
uint32_t ioSurfacePixelFormat(const IOSurface *s) { return s->format; }
IOMemoryDescriptor *ioSurfaceMemory(IOSurface *s) { return &s->memory; }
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
bool gEnabled = true;
uint32_t gFlipLossless = 1;
bool cursorPlaneEnabled() { return gEnabled; }
uint64_t mach_absolute_time() { return 1; }

struct DpuModel {   // PianoDpu's DMA4 answer: a flush per shown request, a move when the origin changes, a new surface/seed
  std::vector<PianoDpuCursorRequest> calls;
  const void *surface = nullptr;
  uint32_t seed = 0;
  int32_t x = 0, y = 0;
  bool visible = false;
  bool refuseNext = false;   // one DPU route refusal: NativeGopDisplay must compose the cursor into the desktop
  uint32_t refuseReason = 0; // that refusal's named check (PianoDpu's cursorRoute), as the request carries it
};

struct NativeGopDisplay {
  using Job = gopcompose::Job;
  struct Mapped { IOMemoryDescriptor *memory; bool cached; };
  unsigned fCursorMode = 1;
  bool fCursorPlaneShown = false, fCursorDisplayOff = false, fRelbufInfo = false;
  bool fDirectEnabled = false;
  uint32_t fSurfaceFormat = 0;
  uint64_t fScaledPixels = 0, fRelbufInfoLatch = 0, fLosslessFlips = 0, fCopies = 0, fCopyNs = 0;
  bool fLosslessLayoutLogged = false;
  uint64_t fPlaneSwaps = 0, fPlaneMoves = 0, fPlaneSurfaceChanges = 0, fPlaneSeedChanges = 0;
  uint32_t fPlaneCacheMode = 0;
  uint64_t fPlaneRefusals[unsigned(PianoDpuCursorResult::count)] = {};   // the driver's totals per result
  gopcompose::PanelState fPanel;
  DpuModel dpu;
  bool openSource(IOSurface *, gopcompose::RowSource *, Mapped *, bool base);
  const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *memory, bool *cached)
  {
    *cached = true;
    return memory->bytes;
  }
  IOMemoryDescriptor *fillFlip(IOSurface *, PianoDpuFlipRequest &, bool &normalized);
  bool callCursor(PianoDpuCursorRequest &c)
  {
    assert(!c.glyph.surface || (c.glyph.width <= 128 && c.glyph.height <= 128 && "a desktop is never sent as the DMA4 glyph"));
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
  bool runCursorJob(const Job &job, IOSurface *base, IOSurface *glyph, const gopcompose::Overlay &o, const Rect &onPanel,
                    bool covered, bool &flipped);
};
