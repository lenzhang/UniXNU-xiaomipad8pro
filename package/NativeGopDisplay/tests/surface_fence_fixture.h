// SPDX-License-Identifier: GPL-2.0-or-later
// Host doubles for NativeGopDisplay::pickSurfaceFence, which test_gop_surface_fence.py extracts from the production source.
#include "../GopCompose.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using IOReturn = int;
using IOByteCount = uint64_t;
using IOOptionBits = uint32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNotReady = 1, kIOReturnUnsupported = 2;
constexpr IOOptionBits kIOMemoryMapperNone = 0x800;
struct OSSymbol { const char *name; };

struct IOMemoryDescriptor {
    uint64_t pa = 0;
    uint64_t lastOffset = ~0ull;
    unsigned calls = 0;
    uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options)
    {
        if (options != kIOMemoryMapperNone) { std::fprintf(stderr, "FAIL: physical segment asked through a mapper\n"); std::exit(1); }
        ++calls;
        lastOffset = offset;
        *length = 4096;
        return pa;
    }
};
struct IOSurface { IOMemoryDescriptor memory; uint64_t baseOffset = 0; };
static IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *s) { return s ? const_cast<IOMemoryDescriptor *>(&s->memory) : nullptr; }
static uint64_t ioSurfaceBaseOffset(const IOSurface *s) { return s->baseOffset; }

struct IOService {
    IOReturn status = kIOReturnSuccess;
    NativeAdrenoSurfaceFenceReply reply{};
    unsigned calls = 0;
    const OSSymbol *lastName = nullptr;
    bool lastWait = true;
    uint64_t lastPa = 0;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d)
    {
        ++calls;
        lastName = name;
        lastWait = wait;
        if (c || d) { std::fprintf(stderr, "FAIL: unexpected third/fourth argument\n"); std::exit(1); }
        lastPa = *static_cast<uint64_t *>(a);
        if (status == kIOReturnSuccess) *static_cast<NativeAdrenoSurfaceFenceReply *>(b) = reply;
        return status;
    }
};

struct NativeGopDisplay {
    IOService *fGpu = nullptr;
    const OSSymbol *fSurfaceFenceSymbol = nullptr;
    uint64_t fSurfFenceHits = 0, fSurfFenceMisses = 0, fSurfFenceKept = 0, fSurfFenceSaved = 0;
    void pickSurfaceFence(const gopcompose::SwapLayers &layers, bool &fenced, uint32_t &fence);
};

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main()
{
    OSSymbol symbol{"native-adreno-surface-fences"};
    IOService gpu;
    NativeGopDisplay d;
    d.fGpu = &gpu;
    d.fSurfaceFenceSymbol = &symbol;
    IOSurface surface;
    surface.memory.pa = 0x40001000;
    gopcompose::SwapLayers layers;
    layers.mask = 1;
    layers.surface[0] = &surface;
    const auto pick = [&](bool fenced, uint32_t fence, bool *outFenced, uint32_t *outFence) {
        bool f = fenced;
        uint32_t n = fence;
        d.pickSurfaceFence(layers, f, n);
        *outFenced = f;
        *outFence = n;
    };
    bool f;
    uint32_t n;

    // A matched answer: the surface's own fence, asked by the first byte's physical address, through the named function, not waiting.
    gpu.reply = {1000, 900, 901, 1, 0, {}};
    surface.baseOffset = 0;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 901 && d.fSurfFenceHits == 1 && d.fSurfFenceSaved == 99 && d.fSurfFenceMisses == 0 && d.fSurfFenceKept == 0);
    CHECK(gpu.calls == 1 && gpu.lastName == &symbol && !gpu.lastWait && gpu.lastPa == 0x40001000 && surface.memory.lastOffset == 0);
    // The surface starts inside its descriptor: that offset is asked.
    surface.baseOffset = 0x4000;
    pick(true, 1000, &f, &n);
    CHECK(n == 901 && surface.memory.lastOffset == 0x4000);
    surface.baseOffset = 0;
    // Not matched: today's fence exactly.
    gpu.reply = {1000, 900, 1000, 0, 0, {}};
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && d.fSurfFenceMisses == 1 && d.fSurfFenceHits == 2);
    // The switch off (Unsupported) and the GPU not ready: unchanged, counted as kept.
    gpu.status = kIOReturnUnsupported;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && d.fSurfFenceKept == 1);
    gpu.status = kIOReturnNotReady;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && d.fSurfFenceKept == 2);
    gpu.status = kIOReturnSuccess;
    // No fence to begin with: unchanged.
    gpu.reply = {1000, 900, 901, 1, 0, {}};
    pick(false, 0, &f, &n);
    CHECK(!f && n == 0 && d.fSurfFenceKept == 3);
    // No surface page: the GPU is not asked.
    const unsigned calls = gpu.calls;
    surface.memory.pa = 0;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls && d.fSurfFenceKept == 4);
    surface.memory.pa = 0x40001000;
    layers.mask = 0;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls && d.fSurfFenceKept == 5);
    layers.mask = 1;
    layers.surface[0] = nullptr;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls);
    layers.surface[0] = &surface;
    // No provider yet (the lookup has not found PianoA830), or no symbol: unchanged.
    d.fGpu = nullptr;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls);
    d.fGpu = &gpu;
    d.fSurfaceFenceSymbol = nullptr;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls);
    // A ticket older than the surface's own fence: the surface's need wins (it was written after the ticket was taken).
    d.fSurfaceFenceSymbol = &symbol;
    gpu.reply = {1000, 900, 901, 1, 0, {}};
    pick(true, 880, &f, &n);
    CHECK(f && n == 901);
    std::puts("GOP surface fence pick (production method): 9 cases passed");
    return 0;
}
