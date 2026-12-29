// SPDX-License-Identifier: MIT
// The driver's IOSurface import path (../../c179/direct/DirectSurface.inc) on real IOSurfaces: what it binds for WindowServer's desktop
// is, byte for byte, what the display hands to the DPU (package/NativeGopDisplay/GopDirectScanout.h) for the same surface. No GPU: the
// import into the A830's address space is a double. A host process cannot make a surface of Core Animation's compression type, so the
// type alone is a double too; every other number comes from IOSurface.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "GopDirectScanout.h"
#include "tex/DirectTextureDescriptors.hpp"
#include "tex/FormatCaps.hpp"

namespace tex = piano::a830::tex;
struct piano_render_buffer { void* address; size_t length; };
using BufferHandle = std::shared_ptr<piano_render_buffer>;

@interface NAMDirectBuffer : NSObject {
@public
    BufferHandle backing;
}
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic) MTLResourceOptions resourceOptions;
@property(nonatomic) NSUInteger length;
@property(nonatomic) IOSurfaceRef iosurface;
@end
@implementation NAMDirectBuffer
@end

struct DeviceState {
    std::mutex surfaceMutex, surfaceRefMutex;
    std::map<std::tuple<IOSurfaceID, uintptr_t, size_t>, std::weak_ptr<piano_render_buffer>> surfaceImports;
    std::map<IOSurfaceID, std::vector<IOSurfaceRef>> surfaceRefs;
    std::atomic<size_t> surfaceImportCount{0};
};
static DeviceState state, *gDirectDeviceState = &state;
static unsigned imports;
static BufferHandle tryImportMetal(void* address, size_t length, IOSurfaceID, std::shared_ptr<const void> owner, const char*&)
{
    ++imports;
    return BufferHandle(new piano_render_buffer{address, length}, [owner](piano_render_buffer* buffer) { delete buffer; });
}

static uint32_t compressionType;
static bool desktopTiles;   // the switch, the same for both ends (GopDesktopTiles.h)
static bool directDesktopTiles() { return desktopTiles; }
extern "C" uint32_t testCompressionType(IOSurfaceRef, size_t plane) { return plane ? 0 : compressionType; }
#define IOSurfaceGetCompressionTypeOfPlane testCompressionType
#include "../../c179/direct/DirectSurface.inc"

static unsigned checks, failures;
#define CHECK(...) do { ++checks; if (!(__VA_ARGS__)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #__VA_ARGS__); } } while (0)

static IOSurfaceRef makeSurface(uint32_t code, size_t width, size_t height, size_t pitch, size_t allocation, size_t offset = 0)
{
    NSDictionary* plane = @{(id)kIOSurfacePlaneWidth: @(width), (id)kIOSurfacePlaneHeight: @(height), (id)kIOSurfacePlaneOffset: @(offset),
        (id)kIOSurfacePlaneBytesPerRow: @(pitch), (id)kIOSurfacePlaneSize: @(pitch * height), (id)kIOSurfacePlaneBytesPerElement: @4};
    auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfacePixelFormat: @(code), (id)kIOSurfaceAllocSize: @(allocation), (id)kIOSurfacePlaneInfo: @[plane]});
    if (!surface) throw std::runtime_error("IOSurfaceCreate");
    return surface;
}
static MTLTextureDescriptor* describe(size_t width, size_t height, MTLPixelFormat format = MTLPixelFormatBGRA8Unorm)
{
    return [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
}
// NativeGopDisplay's ioSurfacePackedRgb over the same surface, in the kernel's order.
static gopdirect::Surface displayed(IOSurfaceRef surface)
{
    gopdirect::Surface s;
    s.fourcc = IOSurfaceGetPixelFormat(surface);
    s.width = uint32_t(IOSurfaceGetWidth(surface));
    s.height = uint32_t(IOSurfaceGetHeight(surface));
    s.planes = uint32_t(IOSurfaceGetPlaneCount(surface));
    s.offset = uintptr_t(IOSurfaceGetBaseAddressOfPlane(surface, 0)) - uintptr_t(IOSurfaceGetBaseAddress(surface));
    s.rowBytes = IOSurfaceGetBytesPerRowOfPlane(surface, 0);
    s.bytesPerElement = uint32_t(IOSurfaceGetBytesPerElementOfPlane(surface, 0));
    s.allocation = IOSurfaceGetAllocSize(surface);
    s.layout = gopdirect::storageLayout(false, compressionType);
    gopdirect::placeLossless(s, compressionType, IOSurfaceGetAllocSize(surface), desktopTiles);
    s.layout = gopdirect::packedRgbLayout(s.layout, s);
    return s;
}

static void desktop()
{
    // Step 93's console: WindowServer's desktop is '&BGA' 3200x2136, one plane at 0, rows of 12800, 27983872 bytes.
    auto surface = makeSurface('&BGA', 3200, 2136, 12800, 27983872);
    // The switch off: the same surface is rows to both.
    compressionType = 2;
    const auto plain = planeSpan(surface, 0, describe(3200, 2136));
    const auto linear = displayed(surface);
    CHECK(!plain.error && !plain.offset && plain.pitch == 12800 && plain.length == 12800 * 2136 && !directSurfacePixels(surface).compressed());
    CHECK(linear.layout == gopdirect::Layout::linear && !linear.offset && linear.rowBytes == 12800 && !gopdirect::compressedPlane(linear, 1).modifier);
    desktopTiles = true;
    for (uint32_t type : {1u, 2u}) {
        compressionType = type;
        for (auto format : {MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm_sRGB}) {
            const auto span = planeSpan(surface, 0, describe(3200, 2136, format));
            CHECK(!span.error && !span.offset && span.length == 27582464 && span.width == 3200 && span.height == 2136 && span.pitch == 12800);
            tex::TextureSpec spec{};
            spec.format = *tex::metalKey(uint32_t(format));
            spec.width = 3200;
            spec.height = 2136;
            spec.linear_import = tex::LinearImport{span.pitch, span.offset, IOSurfaceGetPixelFormat(surface), 0, false, true};
            const auto image = directSurfaceTiles(spec, directSurfacePixels(surface));
            const auto& m = image.mips().front();
            CHECK(m.mode == tex::LayoutMode::ubwc && image.size_bytes() == span.length && image.size_bytes() <= IOSurfaceGetAllocSize(surface));
            // The display's request for this very surface, whose numbers PianoDpu programs.
            const auto shown = displayed(surface);
            const auto plane = gopdirect::compressedPlane(shown, 1);
            CHECK(plane.modifier == 0x0500000000000001ull && shown.offset == m.offset && shown.rowBytes == m.row_pitch);
            CHECK(plane.metaOffset == m.flag_offset && plane.metaStride == m.flag_pitch && plane.metaBytes == m.flag_slice_bytes &&
                  plane.dataBytes == m.slice_bytes);
        }
        // Another format or a part of the frame would write blocks the display's decoder cannot read.
        for (auto format : {MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Uint, MTLPixelFormatRGB10A2Unorm})
            CHECK(planeSpan(surface, 0, describe(3200, 2136, format)).error);
        CHECK(planeSpan(surface, 0, describe(3200, 2135)).error && planeSpan(surface, 0, describe(1600, 2136)).error);
        auto* mipped = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:3200 height:2136 mipmapped:YES];
        CHECK(planeSpan(surface, 0, mipped).error);
    }
    // One storage: every import of the desktop is the surface's own pages, once.
    const char* error = nullptr;
    imports = 0;
    auto* first = importSurface(nil, surface, error);
    auto* second = importSurface(nil, surface, error);
    CHECK(first && second && imports == 1 && first->backing == second->backing);
    const void* marked = IOSurfaceCopyValue(surface, CFSTR(SurfaceUbwcValueKeyLiteral));
    CHECK(marked != nullptr);
    if (marked) CFRelease(marked);
    CHECK(first->backing->address == IOSurfaceGetBaseAddress(surface) && first.iosurface == surface &&
          first->backing->length == IOSurfaceGetAllocSize(surface));
    compressionType = 0;
    const auto rows = planeSpan(surface, 0, describe(3200, 2136));
    CHECK(!rows.error && rows.pitch == 12800 && rows.length == 27340800 && displayed(surface).layout == gopdirect::Layout::linear);
    CFRelease(surface);
}

static void rows()   // whatever else carries a compression type keeps its rows, at both ends
{
    compressionType = 2;
    struct Case { uint32_t code; size_t width, height, pitch, allocation, offset; };
    for (const Case& c : {Case{'&BGA', 128, 128, 512, 131072, 0}, {'&BGA', 2560, 1709, 10240, 17825792, 0}, {'&BGA', 3840, 2160, 15360, 33554432, 0},
                          {'&BGA', 3200, 2136, 12800, 27983872 + 16384, 16384}, {'&BGA', 3200, 2136, 12800, 27360000, 0},
                          {'BGRA', 3200, 2136, 12800, 27983872, 0}}) {
        auto surface = makeSurface(c.code, c.width, c.height, c.pitch, c.allocation, c.offset);
        const auto span = planeSpan(surface, 0, describe(c.width, c.height));
        CHECK(!directSurfacePixels(surface).compressed() && !displayed(surface).ubwc.compressed());
        CHECK(!span.error && span.offset == c.offset && span.pitch == c.pitch && span.length == c.offset + c.pitch * c.height);
        CFRelease(surface);
    }
}

int main()
{
    @autoreleasepool {
        desktop();
        rows();
        std::printf("direct IOSurface: %s: %u checks, %u failed\n", failures ? "FAIL" : "PASS", checks, failures);
    }
    return failures != 0;
}
