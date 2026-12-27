// SPDX-License-Identifier: GPL-2.0-or-later
// No Metal device, IOKit connection, IOSurface allocation or display. The
// frontend functions in methods.inc are extracted after exact series replay.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <memory>
#include <vector>
#include "bridge/NativeMetalObjects.h"
#include "scanout/GopFramebuffer/NativeGOPWire.h"
#include "package/NativeGopDisplay/GopCompose.h"

struct Plane {
    uint8_t *base;
    size_t bytes, offset, pitch, planes;
};
#define IOSurfaceRef Plane *
#define IOSurfaceGetPixelFormat(s) ((s)->planes == 2 ? 0x62336138 : 0)
#define IOSurfaceGetWidth(s) 32u
#define IOSurfaceGetHeight(s) 32u
#define GLOG(...)
static unsigned gSurfaceB3a8;
#define IOSurfaceGetPlaneCount(s) ((s)->planes)
#define IOSurfaceGetBaseAddress(s) ((s)->base)
#define IOSurfaceGetBaseAddressOfPlane(s, p) ((s)->base + (s)->offset)
#define IOSurfaceGetBytesPerRow(s) ((s)->pitch)
#define IOSurfaceGetBytesPerRowOfPlane(s, p) ((s)->pitch)
#define IOSurfaceGetAllocSize(s) ((s)->bytes)

static bool fileOff, runtime;
#define access(path, mode) (fileOff ? 0 : -1)
static BOOL flagAnswer(id, SEL) { return runtime; }
static NmbDevice *gDevice;
struct NmbTexture { NmbTextureDescriptor descriptor; };
static bool rejectRead, rejectAll;
static unsigned attempts;
extern "C" NmbTexture *nmb_texture_new(NmbDevice *, const NmbTextureDescriptor *d) {
    ++attempts;
    if (rejectAll || (rejectRead && (d->usage & MTLTextureUsageShaderRead))) return nullptr;
    return new NmbTexture{*d};
}
#define NBLOG(...) ((void)0)
static bool textureDescriptor(const NmbTextureDescriptor *d, NmbTextureDescriptor *out) {
    if (!d) return false;
    *out = *d;
    return true;
}
extern "C" bool nmb_device_heap_texture_size_and_align(const NmbDevice *, const NmbTextureDescriptor *d, uint64_t out[2]) {
    assert((d->options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate);
    out[0] = 4096;
    out[1] = 256;
    return true;
}
#include "methods.inc"
#undef access

static void presentation() {
    assert(acceptsPacking(MTLPixelFormatBGRA8Unorm) && acceptsPacking(MTLPixelFormatRGBA16Float));
    assert(!acceptsPacking(MTLPixelFormatBGR10_XR) && !acceptsPacking(MTLPixelFormatBGRA10_XR));
    assert(sourcePacking('w40a') == MTLPixelFormatInvalid && sourcePacking('&w4a') == MTLPixelFormatInvalid);
    NSObject *display = [NSObject new], *app = [NSObject new];
    SEL sel = sel_registerName("supportsExtendedXR10Formats");
    for (bool file : {false, true}) {
        fileOff = file;
        unsetenv("NMB_CLIENT_XR10");
        assert(xr10Withheld() == file);
        setenv("NMB_CLIENT_XR10", "0", 1);
        assert(xr10Withheld());
        setenv("NMB_CLIENT_XR10", "1", 1);
        assert(!xr10Withheld());
    }
    for (bool supported : {false, true}) {
        runtime = supported;
        for (bool compatible : {false, true, false}) {
            NBBindPresentationFormats(display, compatible);
            assert(extendedXR10Answer(display, sel) == (supported && compatible));
            assert(extendedXR10Answer(app, sel) == supported);
        }
    }
}

// The two surface encodings carry the same biased B,G,R codes. Feed the
// decoded colour plane to Piano's b3a8 converter as a byte-order oracle.
// This does not imply either XR surface can be handed off as b3a8.
static void ramp(MTLPixelFormat format, unsigned pixel) {
    constexpr unsigned width = 32, height = 32;
    NmbTextureDescriptor d{};
    d.format = format;
    d.width = width;
    d.height = height;
    gopcompose::Tables table;
    table.init();
    NSUInteger offset = 0, row = 0;
    // Residency restore retains the same mapping and allocation size.
    std::vector<uint8_t> data(16384, 0xce);
    if (pixel == 4) {
        Plane split{data.data(), data.size(), 0, 0, 2};
        assert(xr10SurfaceRows(d, &split, 0, offset, row));
        assert(row == width * pixel && !offset);
    }
    for (unsigned wake : {0, 1}) {
        const size_t start = wake * 64, pitch = width * pixel + (wake + 1) * 64;
        const size_t bytes = start + (height - 1) * pitch + width * pixel;
        std::fill(data.begin(), data.end(), 0xce);
        Plane plane{data.data(), data.size(), start, pitch, wake};
        for (unsigned i = 0; i < width * height; ++i) {
            uint8_t *p = data.data() + start + (i / width) * pitch + i % width * pixel;
            const unsigned b = i, g = 1023 - i, r = (i + 331) % 1024;
            if (pixel == 4) {
                const uint32_t word = b | (g << 10) | (r << 20) | ((i & 3) << 30);
                memcpy(p, &word, 4);
            } else {
                uint16_t words[] = {uint16_t(b << 6), uint16_t(g << 6), uint16_t(r << 6), 0xaaaa};
                memcpy(p, words, 8);
            }
        }
        assert(xr10SurfaceRows(d, &plane, 0, offset, row));
        assert(row == pitch && offset == start);
        for (unsigned y = 0; y < height; ++y) {
            uint32_t line[width];
            for (unsigned x = 0; x < width; ++x) {
                const uint8_t *p = data.data() + offset + row * y + x * pixel;
                if (pixel == 4) memcpy(&line[x], p, 4);
                else {
                    uint16_t words[4];
                    memcpy(words, p, 8);
                    line[x] = (words[0] >> 6) | ((words[1] >> 6) << 10) | ((words[2] >> 6) << 20);
                }
            }
            gopcompose::convertSpan(gopcompose::kFormatB3A8, line, line, width, table);
            auto code = [](int n) -> unsigned { return std::clamp(n - 384, 0, 510) / 2; };
            for (unsigned x = 0; x < width; ++x) {
                const int i = y * width + x;
                assert(line[x] == (0xff000000u | (code((i + 331) % 1024) << 16) |
                                   (code(1023 - i) << 8) | code(i)));
            }
        }
        assert(data[bytes] == 0xce);
        plane.bytes = bytes;
        assert(xr10SurfaceRows(d, &plane, 0, offset, row));
        --plane.bytes;
        assert(!xr10SurfaceRows(d, &plane, 0, offset, row));
        ++plane.bytes;
        plane.pitch = width * pixel - 1;
        assert(!xr10SurfaceRows(d, &plane, 0, offset, row));
        plane.pitch = SIZE_MAX;
        assert(!xr10SurfaceRows(d, &plane, 0, offset, row));
        plane.pitch = pitch;
        assert(!xr10SurfaceRows(d, &plane, 1, offset, row));
    }
}

static void actions() {
    NmbTexture resolve{};
    for (auto load : {MTLLoadActionClear, MTLLoadActionDontCare, MTLLoadActionLoad})
        for (auto store : {MTLStoreActionDontCare, MTLStoreActionStore, MTLStoreActionUnknown,
                           MTLStoreActionMultisampleResolve, MTLStoreActionStoreAndMultisampleResolve}) {
            NmbPassAttachment a{};
            a.load = load;
            a.store = store;
            a.clear[1] = 0.25;
            a.resolve_texture = &resolve;
            transientActions(a);
            assert(a.clear[1] == 0.25 && a.resolve_texture == &resolve);
            assert(a.load == (load == MTLLoadActionClear ? MTLLoadActionClear : MTLLoadActionDontCare));
            auto expected = store == MTLStoreActionStoreAndMultisampleResolve ? MTLStoreActionMultisampleResolve :
                            store == MTLStoreActionStore ? MTLStoreActionDontCare : store;
            assert(a.store == expected);
#ifdef TEST_DEFERRED
            for (unsigned slot = 0; slot <= 9; ++slot) {
                assert(deferred(1u << slot, slot, store, false) == expected);
                assert(deferred(1u << slot, slot, store, true) == store);
                assert(deferred(0, slot, store, false) == store);
            }
#endif
        }
}

// Logical bytes in a deterministic bridge fixture, excluding driver padding.
// A reference held by a submitted command survives pool eviction.
static void lifetime() {
    NmbTextureDescriptor d{};
    d.width = 3200;
    d.height = 2136;
    d.format = MTLPixelFormatRGBA16Float;
    d.options = MTLResourceStorageModeMemoryless | MTLResourceHazardTrackingModeTracked;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    assert(!heapSize(nullptr).align);
    assert(heapSize(&d).size == 0 && heapSize(&d).align == 1);
    rejectRead = true;
    std::unique_ptr<NmbTexture> texture(newDeviceTexture(d));
    assert(texture && attempts == 2 && asksMemoryless(texture->descriptor));
    assert(texture->descriptor.options == d.options && texture->descriptor.usage == MTLTextureUsageRenderTarget);
    assert(d.usage & MTLTextureUsageShaderRead);
    rejectAll = true;
    assert(!newDeviceTexture(d));
    rejectAll = rejectRead = false;
    d.options = MTLResourceStorageModePrivate;
    assert(heapSize(&d).size == 4096 && heapSize(&d).align == 256);
    std::unique_ptr<NmbTexture> ordinary(newDeviceTexture(d));
    assert(ordinary && !asksMemoryless(ordinary->descriptor) && ordinary->descriptor.usage == d.usage);

    uint64_t live = 0, peak = 0, makes = 0;
    const uint64_t panel = d.width * d.height * 8;
    auto make = [&](uint64_t bytes) {
        ++makes;
        live += bytes;
        peak = std::max(peak, live);
        return std::shared_ptr<uint64_t>(new uint64_t(bytes), [&](uint64_t *p) { live -= *p; delete p; });
    };
    auto pool = make(panel);
    for (unsigned frame = 0; frame < 4; ++frame) {
        std::unique_ptr<NmbTexture> next(newDeviceTexture(texture->descriptor));
        assert(next && asksMemoryless(next->descriptor));
        auto command = pool;
        next.reset();
        assert(live == panel && makes == 1);
    }
    auto pending = pool;
    pool.reset();
    assert(live == panel);
    auto second = make(panel);
    pending.reset();
    assert(live == panel && peak == 2 * panel);
    second.reset();
    assert(!live);
    if (!strcmp(getprogname(), "RenamedRenderer"))
        printf("model 4 frames one backing %llu, overlap peak %llu, drained %llu bytes\n", panel, peak, live);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        assert(argc == 2 && !strcmp(getprogname(), argv[1]));
        presentation();
        for (auto f : {MTLPixelFormatBGR10_XR, MTLPixelFormatBGR10_XR_sRGB}) ramp(f, 4);
        for (auto f : {MTLPixelFormatBGRA10_XR, MTLPixelFormatBGRA10_XR_sRGB}) ramp(f, 8);
        actions();
        lifetime();
    }
}
