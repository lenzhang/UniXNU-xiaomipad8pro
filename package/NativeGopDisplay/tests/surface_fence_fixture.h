// SPDX-License-Identifier: GPL-2.0-or-later
// Host doubles for NativeGopDisplay::pickSurfaceFence and checkSurfaceFence, which test_gop_surface_fence.py extracts from production.
#include "../GopCompose.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using gopcompose::Job;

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

static const OSSymbol *gSurfaceFenceSymbol = nullptr;   // production: a file-static interned once (NativeGopDisplay is at 16 KiB)

struct NativeGopDisplay {
    struct SwapState {
        struct SurfFenceCheck {
            uint64_t early = 0, advanced = 0, unknown = 0;
            uint32_t maxDist = 0;
            uint32_t earlySwap = 0, earlyPicked = 0, earlyWriter = 0, earlyGlobal = 0;
        } surfFenceCheck;
        struct SurfFencePick {
            uint64_t hits = 0, misses = 0, kept = 0, saved = 0;
        } surfFencePick;
    };
    SwapState swapState{};
    SwapState *fSwapTimeline = &swapState;
    IOService *fGpu = nullptr;
    void pickSurfaceFence(const gopcompose::SwapLayers &layers, bool &fenced, uint32_t &fence, uint32_t *globalAtProgram = nullptr);
    void checkSurfaceFence(const Job &job, uint32_t swapID);
};

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main()
{
    OSSymbol symbol{"native-adreno-surface-fences"};
    IOService gpu;
    NativeGopDisplay d;
    d.fGpu = &gpu;
    gSurfaceFenceSymbol = &symbol;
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
    CHECK(f && n == 901 && d.swapState.surfFencePick.hits == 1 && d.swapState.surfFencePick.saved == 99 && d.swapState.surfFencePick.misses == 0 && d.swapState.surfFencePick.kept == 0);
    CHECK(gpu.calls == 1 && gpu.lastName == &symbol && !gpu.lastWait && gpu.lastPa == 0x40001000 && surface.memory.lastOffset == 0);
    // The surface starts inside its descriptor: that offset is asked.
    surface.baseOffset = 0x4000;
    pick(true, 1000, &f, &n);
    CHECK(n == 901 && surface.memory.lastOffset == 0x4000);
    surface.baseOffset = 0;
    // Not matched: today's fence exactly.
    gpu.reply = {1000, 900, 1000, 0, 0, {}};
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && d.swapState.surfFencePick.misses == 1 && d.swapState.surfFencePick.hits == 2);
    // The switch off (Unsupported) and the GPU not ready: unchanged, counted as kept.
    gpu.status = kIOReturnUnsupported;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && d.swapState.surfFencePick.kept == 1);
    gpu.status = kIOReturnNotReady;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && d.swapState.surfFencePick.kept == 2);
    gpu.status = kIOReturnSuccess;
    // No fence to begin with: unchanged.
    gpu.reply = {1000, 900, 901, 1, 0, {}};
    pick(false, 0, &f, &n);
    CHECK(!f && n == 0 && d.swapState.surfFencePick.kept == 3);
    // No surface page: the GPU is not asked.
    const unsigned calls = gpu.calls;
    surface.memory.pa = 0;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls && d.swapState.surfFencePick.kept == 4);
    surface.memory.pa = 0x40001000;
    layers.mask = 0;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls && d.swapState.surfFencePick.kept == 5);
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
    gSurfaceFenceSymbol = nullptr;
    pick(true, 1000, &f, &n);
    CHECK(f && n == 1000 && gpu.calls == calls);
    // A ticket older than the surface's own fence: the surface's need wins (it was written after the ticket was taken).
    gSurfaceFenceSymbol = &symbol;
    gpu.reply = {1000, 900, 901, 1, 0, {}};
    pick(true, 880, &f, &n);
    CHECK(f && n == 901);

    // Program-time global fence is returned ONLY on a Hit (cleared to 0 on every non-Hit outcome).
    uint32_t globalAtProgram = 0xdeadbeefu;
    f = true; n = 1000;
    gpu.reply = {1010, 900, 905, 1, 0, {}};
    d.pickSurfaceFence(layers, f, n, &globalAtProgram);
    CHECK(f && n == 905 && globalAtProgram == 1010);
    // Miss clears globalAtProgram.
    gpu.reply = {1010, 900, 1010, 0, 0, {}};
    f = true; n = 1000;
    d.pickSurfaceFence(layers, f, n, &globalAtProgram);
    CHECK(f && n == 1000 && globalAtProgram == 0);
    // Off / NotReady / unfenced / NoPage all clear globalAtProgram.
    globalAtProgram = 99; gpu.status = kIOReturnUnsupported;
    f = true; n = 1000;
    d.pickSurfaceFence(layers, f, n, &globalAtProgram);
    CHECK(globalAtProgram == 0);
    globalAtProgram = 99; gpu.status = kIOReturnNotReady;
    f = true; n = 1000;
    d.pickSurfaceFence(layers, f, n, &globalAtProgram);
    CHECK(globalAtProgram == 0);
    gpu.status = kIOReturnSuccess;
    gpu.reply = {1010, 900, 905, 1, 0, {}};
    globalAtProgram = 99; f = false; n = 0;
    d.pickSurfaceFence(layers, f, n, &globalAtProgram);
    CHECK(globalAtProgram == 0);
    globalAtProgram = 99; surface.memory.pa = 0; f = true; n = 1000;
    d.pickSurfaceFence(layers, f, n, &globalAtProgram);
    CHECK(globalAtProgram == 0);
    surface.memory.pa = 0x40001000;

    // Flip-time checkSurfaceFence (production method):
    auto &c = d.swapState.surfFenceCheck;
    Job job{};
    job.base = &surface;
    job.fenced = true;
    job.fence = 901;
    // Non-Hit job (surfaceFenceGlobal == 0): provider is NOT queried, counters unchanged.
    const unsigned callsBeforeCheck = gpu.calls;
    d.checkSurfaceFence(job, 10);
    CHECK(gpu.calls == callsBeforeCheck && c.early == 0 && c.advanced == 0 && c.unknown == 0);

    // Advanced flip (with non-zero baseOffset): t2 == picked retired, globalAtProgram not retired.
    job.surfaceFenceGlobal = 1000;
    surface.baseOffset = 0x4000;
    gpu.reply = {1005, 905, 901, 1, 0, {}};
    d.checkSurfaceFence(job, 41);
    CHECK(gpu.calls == callsBeforeCheck + 1 && gpu.lastName == &symbol && !gpu.lastWait && gpu.lastPa == 0x40001000 &&
          surface.memory.lastOffset == 0x4000);
    CHECK(c.early == 0 && c.maxDist == 0 && c.advanced == 1 && c.unknown == 0);
    surface.baseOffset = 0;

    // Both retired (neither early nor advanced nor unknown).
    gpu.reply = {1005, 1000, 901, 1, 0, {}};
    d.checkSurfaceFence(job, 42);
    CHECK(c.early == 0 && c.maxDist == 0 && c.advanced == 1 && c.unknown == 0);

    // Early flip: later writer 910 <= global 1000 is not retired at flip time (retired 905).
    gpu.reply = {1005, 905, 910, 1, 0, {}};
    d.checkSurfaceFence(job, 77);
    CHECK(c.early == 1 && c.maxDist == 9 && c.advanced == 2 && c.unknown == 0);
    CHECK(c.earlySwap == 77 && c.earlyPicked == 901 && c.earlyWriter == 910 && c.earlyGlobal == 1000);

    // Second early flip with larger distance (30): maxDist grows, first early sample stays intact.
    job.fence = 920; job.surfaceFenceGlobal = 1020;
    gpu.reply = {1025, 920, 950, 1, 0, {}};
    d.checkSurfaceFence(job, 78);
    CHECK(c.early == 2 && c.maxDist == 30 && c.advanced == 3 && c.unknown == 0);
    CHECK(c.earlySwap == 77 && c.earlyPicked == 901 && c.earlyWriter == 910 && c.earlyGlobal == 1000);

    // Third early flip with smaller distance (2): maxDist stays 30.
    job.fence = 920; job.surfaceFenceGlobal = 1020;
    gpu.reply = {1025, 920, 922, 1, 0, {}};
    d.checkSurfaceFence(job, 79);
    CHECK(c.early == 3 && c.maxDist == 30 && c.advanced == 4 && c.unknown == 0);

    // Write after globalAtProgram (1021 > 1020): not early.
    gpu.reply = {1025, 920, 1021, 1, 0, {}};
    d.checkSurfaceFence(job, 80);
    CHECK(c.early == 3 && c.maxDist == 30 && c.advanced == 5 && c.unknown == 0);

    // Unmatched, Off, NotReady, zero PA and missing GPU each increment unknown.
    gpu.reply = {1025, 920, 1025, 0, 0, {}};
    d.checkSurfaceFence(job, 81);
    CHECK(c.unknown == 1);
    gpu.status = kIOReturnUnsupported;
    d.checkSurfaceFence(job, 82);
    CHECK(c.unknown == 2);
    gpu.status = kIOReturnNotReady;
    d.checkSurfaceFence(job, 83);
    CHECK(c.unknown == 3);
    gpu.status = kIOReturnSuccess;
    gpu.reply = {1025, 920, 920, 1, 0, {}};
    surface.memory.pa = 0;
    d.checkSurfaceFence(job, 84);
    CHECK(c.unknown == 4);
    surface.memory.pa = 0x40001000;
    d.fGpu = nullptr;
    d.checkSurfaceFence(job, 85);
    CHECK(c.unknown == 5);
    d.fGpu = &gpu;

    // Wrap-around early flip (0xfffffffe -> 2, distance 4; reset period first to verify fresh sample).
    c = {};
    job.fence = 0xfffffffeu; job.surfaceFenceGlobal = 5u;
    gpu.reply = {6u, 0xffffffffu, 2u, 1, 0, {}};
    d.checkSurfaceFence(job, 99);
    CHECK(c.early == 1 && c.maxDist == 4 && c.advanced == 1 && c.unknown == 0);
    CHECK(c.earlySwap == 99 && c.earlyPicked == 0xfffffffeu && c.earlyWriter == 2u && c.earlyGlobal == 5u);

    std::puts("GOP surface fence pick & check (production methods): 20 cases passed");
    return 0;
}
