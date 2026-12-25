// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The Dpba attributes against the real CoreVideo of this Mac: the plist the endpoint sends goes into a pixel buffer pool, and
// the production planner (VideoDirect.h) judges the IOSurface that comes back. No VT session, codec execution or device.
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "../VideoDirect.h"
#include "../vt/PianoVideoVTContract.h"
using namespace pianovideo;
static unsigned failures = 0, planned = 0, partial = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %u: %s\n", __LINE__, #x); ++failures; } } while (0)

static codec::Config picture(uint32_t w, uint32_t h, uint32_t codedW, uint32_t codedH, uint32_t depth)
{
  codec::Config c;
  c.hevcMode = true; c.depth = depth;
  c.s.width = w; c.s.height = h; c.s.codedWidth = codedW; c.s.codedHeight = codedH;
  return c;
}
static CFDictionaryRef attributes(const codec::Config &c)
{
  vtwire::Plist p;
  uint8_t bytes[640];
  const uint32_t n = p.write(vtcontract::pixelBufferAttributes(p, c, true), bytes, sizeof bytes);
  CFDataRef data = CFDataCreate(nullptr, bytes, n);
  auto d = CFDictionaryRef(CFPropertyListCreateWithData(nullptr, data, kCFPropertyListImmutable, nullptr, nullptr));
  CFRelease(data);
  return d;
}
static CFNumberRef number(int64_t v) { return CFNumberCreate(nullptr, kCFNumberSInt64Type, &v); }
// What a client may ask for next to ours.
enum Client { None, EmptyProperties, Metal, OwnAllocSize };
static CFDictionaryRef client(Client kind)
{
  auto properties = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (kind == OwnAllocSize) { CFNumberRef n = number(400000); CFDictionarySetValue(properties, kIOSurfaceAllocSize, n); CFRelease(n); }
  auto d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(d, kCVPixelBufferIOSurfacePropertiesKey, properties);
  if (kind == Metal) CFDictionarySetValue(d, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);
  CFRelease(properties);
  return d;
}
static session::DirectPlan plan(uint32_t w, uint32_t h, uint32_t codedW, uint32_t codedH, uint32_t depth, Client kind = None,
                                uint64_t *size = nullptr)
{
  session::HevcGeometry g;   // stride, scanlines and RAW are the same rule for every codec (geometry_host.cpp)
  CHECK(g.pictureLayout(codedW, codedH, depth));
  CFDictionaryRef list[2] = {attributes(picture(w, h, codedW, codedH, depth)), client(kind)}, resolved = nullptr;
  CFArrayRef both = CFArrayCreate(nullptr, reinterpret_cast<const void **>(list), kind == None ? 1 : 2, &kCFTypeArrayCallBacks);
  CVPixelBufferPoolRef pool = nullptr;
  CVPixelBufferRef buffer = nullptr;
  session::DirectPlan result{0, 0, "no-buffer", CopyReason::Geometry};
  if (!CVPixelBufferCreateResolvedAttributesDictionary(nullptr, both, &resolved) &&
      !CVPixelBufferPoolCreate(nullptr, nullptr, resolved, &pool) && !CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &buffer)) {
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(buffer);
    // The picture stays the active one: the endpoint's surface() check compares these planes exactly.
    CHECK(CVPixelBufferGetWidth(buffer) == w && CVPixelBufferGetHeight(buffer) == h);
    CHECK(IOSurfaceGetWidthOfPlane(surface, 0) == w && IOSurfaceGetHeightOfPlane(surface, 0) == h);
    CHECK(IOSurfaceGetWidthOfPlane(surface, 1) == w / 2 && IOSurfaceGetHeightOfPlane(surface, 1) == h / 2);
    CHECK(!IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr));
    session::DirectSurface s;
    s.size = IOSurfaceGetAllocSize(surface);
    const auto base = uintptr_t(IOSurfaceGetBaseAddress(surface));
    for (unsigned p = 0; p < 2; ++p) {
      s.offset[p] = uintptr_t(IOSurfaceGetBaseAddressOfPlane(surface, p)) - base;
      s.stride[p] = IOSurfaceGetBytesPerRowOfPlane(surface, p);
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    if (size) *size = s.size;
    result = session::directPlan(s, g.stride, g.scanlines, g.raw);
    if (result.reason == CopyReason::None) CHECK(uint64_t(result.pages) * 4096 == g.raw);
  }
  if (buffer) CVPixelBufferRelease(buffer);
  if (pool) CVPixelBufferPoolRelease(pool);
  if (resolved) CFRelease(resolved);
  CFRelease(both); CFRelease(list[0]); CFRelease(list[1]);
  return result;
}
static void inPlace(uint32_t w, uint32_t h, uint32_t codedW, uint32_t codedH, uint32_t depth, Client kind = None)
{
  uint64_t size = 0;
  const auto p = plan(w, h, codedW, codedH, depth, kind, &size);
  ++planned;
  if (p.reason == CopyReason::None) return;
  std::printf("FAIL %ux%u coded %ux%u depth %u client %u: %s, surface %llu\n", w, h, codedW, codedH, depth, unsigned(kind), p.refused,
              (unsigned long long)size);
  ++failures;
}

int main()
{
  // Pictures that end inside a page: exactly plane 0's page and the RAW buffer.
  const struct { uint32_t w, h, codedW, codedH; uint64_t size; } partials[] = {
    {854, 480, 864, 480, 651264}, {640, 480, 640, 480, 466944}, {1600, 900, 1600, 912, 2322432}, {3440, 1440, 3456, 1440, 7471104}};
  for (const auto &c : partials)
    for (Client kind : {None, EmptyProperties, Metal}) {
      uint64_t size = 0;
      const auto p = plan(c.w, c.h, c.codedW, c.codedH, 8, kind, &size);
      std::printf("CoreVideo %ux%u client %u: surface %llu %s\n", c.w, c.h, unsigned(kind), (unsigned long long)size,
                  p.refused ? p.refused : "in place");
      CHECK(p.reason == CopyReason::None && size == c.size);
    }
  // Cropped coded pictures: rows and columns the VPU writes outside the active picture.
  inPlace(1280, 720, 1344, 768, 8); inPlace(1280, 720, 1344, 768, 8, Metal); inPlace(1278, 720, 1296, 720, 8);
  inPlace(1920, 1080, 1920, 1120, 10); inPlace(1900, 1000, 1984, 1088, 10);
  // Whole pages: a client with an IOSurfaceAllocSize of its own (CoreVideo refuses two different ones) still gets its pool.
  for (Client kind : {None, EmptyProperties, Metal, OwnAllocSize}) {
    inPlace(1280, 720, 1280, 720, 8, kind); inPlace(1920, 1080, 1920, 1088, 8, kind); inPlace(1920, 1080, 1920, 1088, 10, kind);
    inPlace(3840, 2160, 3840, 2160, 8, kind); inPlace(3840, 2160, 3840, 2160, 10, kind);
  }
  // Every parity of stride and scanlines, and every small tail CoreVideo may add.
  for (uint32_t depth : {8u, 10u})
    for (uint32_t w = 96; w <= 2048; w += 122)
      for (uint32_t h = 96; h <= 1200; h += 86) {
        const uint32_t codedW = (w + 15) & ~15u, codedH = (h + 15) & ~15u;
        partial += depth == 8 && (((codedW + 127) / 128) & 1) && (((codedH + 31) / 32) & 1);
        inPlace(w, h, codedW, codedH, depth);
      }
  if (failures) { std::printf("direct_corevideo_host: %u check(s) failed\n", failures); return 1; }
  std::printf("direct_corevideo_host PASS: %u layouts in place, %u of the sweep end inside a page\n", planned, partial);
  return 0;
}
