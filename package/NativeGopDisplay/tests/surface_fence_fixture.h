// SPDX-License-Identifier: GPL-2.0-or-later
// Host doubles for the production acquire path extracted by test_gop_surface_fence.py.
#include "../GopCompose.h"
#include "../GopFence.h"
#include "iosurface_memory_fixture.h"
#include "../../PianoA830/adreno830/NativeAdrenoFenceSeq.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using gopcompose::Job;

constexpr IOReturn kIOReturnNotReady = 1, kIOReturnUnsupported = 2;
struct OSSymbol { const char *name; };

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
    std::vector<std::pair<const void *, uintptr_t>> scanout;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d)
    {
        ++calls;
        lastName = name;
        lastWait = wait;
        if (c || d) { std::fprintf(stderr, "FAIL: unexpected third/fourth argument\n"); std::exit(1); }
        if (!strcmp(name->name, "native-adreno-scanout")) {
            scanout.push_back({a, uintptr_t(b)});
            return status;
        }
        lastPa = *static_cast<uint64_t *>(a);
        if (status == kIOReturnSuccess) *static_cast<NativeAdrenoSurfaceFenceReply *>(b) = reply;
        return status;
    }
};

static struct { uint32_t swapID = 41; } gFlipTraceJob;
static uint64_t clockNs = 0;
static uint64_t mach_absolute_time() { return clockNs; }
static void absolutetime_to_nanoseconds(uint64_t elapsed, uint64_t *ns) { *ns = elapsed; }

static const OSSymbol *gSurfaceFenceSymbol = nullptr;   // production: a file-static interned once (NativeGopDisplay is at 16 KiB)
static const OSSymbol *gScanoutSymbol = nullptr;
static void scanoutEvent(IOService *gpu, bool external, unsigned role, const void *surface);
static void admitScanout(IOService *gpu, bool external, const gopcompose::Job &job, const gopcompose::LayerChange &change);
static void endScanout(IOService *gpu, bool external);

struct NativeGopDisplay {
    struct SwapState {
        struct SurfFenceCheck {
            uint64_t early = 0, advanced = 0, unknown = 0;
            uint64_t maxDist = 0, earlyPicked = 0, earlyWriter = 0, earlyGlobal = 0;
            uint32_t earlySwap = 0;
        } surfFenceCheck;
        struct SurfFencePick {
            uint64_t hits = 0, misses = 0, kept = 0, saved = 0;
        } surfFencePick;
        uint64_t acquireWaitNs[unsigned(gopfence::Source::count)] = {};
        uint64_t acquireFallbacks = 0, fenceObservedUs = 0;
        uint64_t acquiredFence = 0;
        gopfence::Source acquireSource = gopfence::Source::none;
    };
    SwapState swapState{};
    SwapState *fSwapTimeline = &swapState;
    IOService *fGpu = nullptr;
    std::vector<uint64_t> waits;
    std::vector<uint64_t> starts;
    uint64_t retireByGuard = 0, nextWriter = 0;
    IOReturn nextStatus = kIOReturnSuccess;
    bool evict = false;
    uint64_t nextOpaque = 0;
    uint64_t ticketNowUs() const { return 1 + clockNs / 1000; }
    uint32_t querySurfaceFence(const IOSurface *, NativeAdrenoSurfaceFenceReply &);
    uint64_t pickSurfaceFence(const Job &);
    bool checkSurfaceFence(const Job &, uint32_t, uint64_t, uint64_t &);
    gopfence::Acquire waitJobFence(const Job &, bool, uint64_t started = mach_absolute_time());
    gopfence::Acquire waitProducerFence(const Job &, bool, uint64_t started);
    // One cursor lane spans every wait of an acquire, and closes on its verdict.
    unsigned lanesOpened = 0, lanesClosed = 0;
    bool laneOpen = false, laneRetired = false;
    void openFenceCursor(const Job &)
    {
        if (laneOpen) std::abort();
        laneOpen = true;
        ++lanesOpened;
    }
    void closeFenceCursor(bool retired)
    {
        if (!laneOpen) std::abort();
        laneOpen = false;
        laneRetired = retired;
        ++lanesClosed;
    }
    bool waitGpuFence(uint64_t fence, bool *answered, uint64_t acquireStarted, bool exact)
    {
        if (!laneOpen || (fence > UINT32_MAX && !exact)) std::abort();
        waits.push_back(fence);
        starts.push_back(acquireStarted);
        *answered = fGpu != nullptr;
        if (!*answered) return false;
        auto &reply = fGpu->reply;
        if (nextWriter) {
            reply.target = reply.writer = nextWriter;
            reply.global = NativeAdrenoSurfaceFenceMax(reply.global, nextWriter);
            nextWriter = 0;
        }
        if (nextOpaque) {
            reply.target = nextOpaque;
            reply.global = NativeAdrenoSurfaceFenceMax(reply.global, nextOpaque);
            reply.unmanifested = 1;
            nextOpaque = 0;
        }
        if (evict) reply.matched = 0;
        fGpu->status = nextStatus;
        if (!NativeAdrenoSurfaceFenceRetired(fence, reply.retired)) {
            clockNs += 1000;
            if (!NativeAdrenoSurfaceFenceRetired(fence, retireByGuard)) return false;
            reply.retired = fence;
        }
        return true;
    }
};

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main()
{
    using S = gopfence::Source;
    OSSymbol symbol{"native-adreno-surface-fences-v2"};
    gSurfaceFenceSymbol = &symbol;
    IOService gpu;
    IOSurface surface;
    surface.baseOffset = 0x4000;
    Job job{};
    job.base = &surface;
    job.fenceSequence = job.fence = 1000;
    job.fenced = job.surfaceAcquire = true;
    job.kind = Job::kFull;
    NativeGopDisplay d;
    const auto reset = [&] {
        clockNs = 0;
        d = {};
        d.fSwapTimeline = &d.swapState;
        d.fGpu = &gpu;
        gpu = {};
        gpu.reply = {1000, 900, 901, 901, 1, 0};
    };
    const auto canLatch = [&](const gopfence::Acquire &a) {
        return a.covered && gopcompose::verdict(job, a.retired, 0, false, false) == gopcompose::Verdict::Draw;
    };
    auto &state = d.swapState;

    // W-220: the display's own surfaces are what a swap left on the desktop's and the cursor's layer once it was admitted.
    {
        using Events = std::vector<std::pair<const void *, uintptr_t>>;
        OSSymbol scanout{"native-adreno-scanout"};
        IOSurface desktop, cursor, video;
        gopcompose::Pipeline pipe;
        const auto swap = [&](bool external, uint8_t mask, const void *layer0, const void *layer1, const void *layer2 = nullptr,
                              bool cursorMoved = false) {
            gopcompose::SwapLayers layers;
            layers.mask = mask;
            layers.surface[0] = layer0;
            layers.surface[1] = layer1;
            layers.surface[2] = layer2;
            gopcompose::LayerChange change;
            auto admitted = pipe.swapJob(layers, false, 0, true, &change, layer2 ? 2 : gopcompose::kLayers);
            admitted.cursorPositionOnly = cursorMoved;
            gpu = {};
            admitScanout(&gpu, external, admitted, change);
            return gpu.scanout;
        };
        CHECK(swap(false, 1, &desktop, nullptr).empty());   // before the first start interned the symbol
        gScanoutSymbol = &scanout;
        admitScanout(nullptr, false, {}, {});
        CHECK((swap(false, 1, &desktop, nullptr) == Events{{&desktop, 0}}) && gpu.lastName == &scanout && !gpu.lastWait);
        CHECK((swap(false, 3, &desktop, &cursor) == Events{{&desktop, 0}, {&cursor, 1}}));
        CHECK((swap(true, 3, &desktop, &cursor) == Events{{&desktop, 2}, {&cursor, 3}}));
        // A layer the swap leaves alone is not shown again; a cursor that only moved, a hidden one and the video's layer are no event.
        CHECK((swap(false, 1, &desktop, nullptr) == Events{{&desktop, 0}}));
        CHECK((swap(false, 2, nullptr, &cursor) == Events{{&cursor, 1}}));
        CHECK(swap(false, 2, nullptr, &cursor, nullptr, true).empty());
        CHECK(swap(false, 2, nullptr, nullptr).empty() && swap(false, 1, nullptr, nullptr).empty() && swap(false, 0, nullptr, nullptr).empty());
        CHECK(swap(false, 4, nullptr, nullptr, &video).empty());
        gpu = {};
        endScanout(&gpu, false);
        endScanout(&gpu, true);
        CHECK((gpu.scanout == Events{{nullptr, 0}, {nullptr, 1}, {nullptr, 2}, {nullptr, 3}}));
    }

    // The writer is still pending and unrelated work is queued behind it.
    reset();
    d.retireByGuard = 901;
    CHECK(canLatch(d.waitJobFence(job, true)));
    CHECK(d.waits == std::vector<uint64_t>{901} && gpu.reply.retired == 901 && gpu.reply.global == 1000);
    CHECK(gpu.calls == 2 && gpu.lastName == &symbol && !gpu.lastWait && gpu.lastPa == 0x40001000 && surface.memory.lastOffset == 0x4000);
    CHECK(state.acquireSource == S::surface && state.acquireWaitNs[unsigned(S::surface)] == 1000 && !state.acquireFallbacks);
    CHECK(state.surfFenceCheck.advanced == 1 && state.surfFencePick.hits == 1 && state.surfFencePick.saved == 99);

    reset();
    d.retireByGuard = 900;
    CHECK(!canLatch(d.waitJobFence(job, true)) && d.waits == std::vector<uint64_t>{901});
    CHECK(gpu.calls == 1 && gpu.reply.retired == 900 && state.acquiredFence == 1000);

    // An ordinary miss, off, unavailable and no-page each keep and count the global wait.
    for (unsigned test = 0; test < 4; ++test) {
        reset();
        if (test == 0) gpu.reply.matched = 0;
        if (test == 1) gpu.status = kIOReturnUnsupported;
        if (test == 2) gpu.status = kIOReturnNotReady;
        if (test == 3) surface.memory.pa = 0;
        d.retireByGuard = 1000;
        CHECK(canLatch(d.waitJobFence(job, true)) && d.waits == std::vector<uint64_t>{1000});
        CHECK(state.acquireSource == S::global && state.acquireWaitNs[unsigned(S::global)] == 1000 && state.acquireFallbacks == 1);
        CHECK(state.surfFencePick.misses == unsigned(test == 0) && state.surfFencePick.kept == unsigned(test != 0));
        surface.memory.pa = 0x40001000;
    }

    // A later global snapshot does not change the fallback on either miss.
    // Opaque work after PROGRAM may hide old unknown writers, but cannot push
    // the fallback beyond PROGRAM unless a page writer was actually recorded.
    for (unsigned mode = 0; mode < 4; ++mode) {
        reset();
        gpu.reply.global = 1050;
        gpu.reply.matched = mode != 0;
        d.evict = mode == 1;
        d.nextOpaque = mode >= 2 ? 1005 : 0;
        if (mode == 3) d.nextWriter = 1001;
        d.retireByGuard = mode == 3 ? 1001 : 1000;
        CHECK(canLatch(d.waitJobFence(job, true)));
        CHECK(d.waits.back() == d.retireByGuard && gpu.reply.global == 1050);
        CHECK(state.acquireFallbacks == 1 && state.surfFenceCheck.unknown == unsigned(mode == 1));
        CHECK(!state.surfFenceCheck.early && !state.surfFenceCheck.advanced);
    }

    // A new writer discovered after the first acquire stays pending at its original latch point.
    reset();
    d.nextWriter = 910;
    d.retireByGuard = 901;
    CHECK(!canLatch(d.waitJobFence(job, true)) && (d.waits == std::vector<uint64_t>{901, 1000}));
    CHECK((d.starts == std::vector<uint64_t>{0, 0}));
    CHECK(d.lanesOpened == 1 && d.lanesClosed == 1 && !d.laneRetired);   // both waits served the same cursor lane
    CHECK(state.acquireFallbacks == 1 && state.surfFenceCheck.early == 1 && state.surfFenceCheck.maxDist == 9);
    CHECK(state.surfFenceCheck.earlySwap == 41 && state.surfFenceCheck.earlyWriter == 910);

    reset();
    d.nextWriter = 1001;
    d.retireByGuard = 1001;
    CHECK(canLatch(d.waitJobFence(job, true)) && (d.waits == std::vector<uint64_t>{901, 1001}));
    CHECK(state.acquireFallbacks == 1 && gpu.reply.retired == 1001 && !state.surfFenceCheck.early);

    reset();
    d.nextStatus = kIOReturnNotReady;
    d.retireByGuard = 1000;
    CHECK(canLatch(d.waitJobFence(job, true)) && (d.waits == std::vector<uint64_t>{901, 1000}));
    CHECK(state.acquireFallbacks == 1 && state.surfFenceCheck.unknown == 1);

    // A global route uses the producer watermark even when the surface has a known fence.
    reset();
    d.retireByGuard = 901;
    CHECK(!canLatch(d.waitJobFence(job, false)) && d.waits == std::vector<uint64_t>{1000});
    CHECK(!gpu.calls && !state.acquireFallbacks && state.acquireSource == S::global);

    // A missing provider cannot satisfy an already known ordinary acquire.
    reset();
    d.fGpu = nullptr;
    CHECK(!d.waitJobFence(job, true).retired && state.acquireFallbacks == 1 && d.lanesClosed == 1 && !d.laneRetired);
    job.fenced = job.surfaceAcquire = false;
    CHECK(d.waitJobFence(job, false).retired && state.acquireSource == S::none && d.waits.size() == 1);

    // An untouched page can outlive half a cycle and even complete cycles.
    // Also cross the CP's skipped zero while a new producer remains pending.
    job.fenced = job.surfaceAcquire = true;
    for (uint64_t writer : {UINT64_C(0x80000001), UINT64_C(0x100000001), UINT64_C(0x200000001)}) {
        reset();
        NativeAdrenoSurfaceFenceTable table{};
        table.record(&surface.memory.pa, 1, true, 1);
        table.record(&surface.memory.pa, 1, true, writer);
        job.fenceSequence = gpu.reply.global = writer;
        job.fence = uint32_t(writer);
        const uint32_t cp = job.fence == 1 ? UINT32_MAX : job.fence - 1;
        CHECK(NativeAdrenoCompletedSequence(writer, cp, gpu.reply.retired));
        CHECK(NativeAdrenoCompletedSequence(writer - 2, job.fence, d.retireByGuard) || job.fence != 1);
        if (job.fence == 1) CHECK(d.retireByGuard == writer - 2);
        d.retireByGuard = gpu.reply.retired;
        table.query(surface.memory.pa, writer, &gpu.reply);
        CHECK(!canLatch(d.waitJobFence(job, true)) && d.waits == std::vector<uint64_t>{writer});
        d.retireByGuard = writer;
        CHECK(canLatch(d.waitJobFence(job, true)) && gpu.reply.retired == writer);
    }

    // The worker's query can be the first to touch a new surface: nobody has wired it (C1, 2026-12-23: a panic on the first frame).
    // Every case above started and ended unwired. A holder's own wiring, of either kind, outlives both queries of an acquire.
    CHECK(surface.memory.lookups && surface.memory.prepares == surface.memory.completes && !surface.memory.wiring.wired);
    job.fenceSequence = job.fence = 1000;
    for (IODirection held : {kIODirectionNone, kIODirectionOut}) {
        reset();
        d.retireByGuard = 901;
        auto &memory = surface.memory;
        CHECK(memory.prepare(held) == kIOReturnSuccess);
        const unsigned prepares = memory.prepares, completes = memory.completes;
        CHECK(canLatch(d.waitJobFence(job, true)) && gpu.calls == 2 && state.surfFencePick.hits == 1);
        CHECK(memory.prepares == prepares + 2 && memory.completes == completes + 2);
        CHECK(memory.wiring.wired == 1 && memory.wiring.readOnly == (held == kIODirectionOut));
        memory.complete();
    }

    // A surface that can only be read is still asked for, and is not left marked read-only.
    reset();
    d.retireByGuard = 901;
    surface.memory.wiring.writable = false;
    CHECK(canLatch(d.waitJobFence(job, true)) && gpu.calls == 2 && state.surfFencePick.hits == 1);
    CHECK(!surface.memory.wiring.wired && !surface.memory.wiring.readOnly);
    surface.memory.wiring.writable = true;

    // Memory that cannot be wired has no page to ask by: no lookup, nothing to complete, and the job waits for the whole ring.
    reset();
    d.retireByGuard = 1000;
    surface.memory.wiring.broken = true;
    const unsigned lookups = surface.memory.lookups, completes = surface.memory.completes;
    CHECK(canLatch(d.waitJobFence(job, true)) && d.waits == std::vector<uint64_t>{1000} && !gpu.calls);
    CHECK(state.surfFencePick.kept == 1 && state.acquireFallbacks == 1 && state.acquireSource == S::global);
    CHECK(surface.memory.lookups == lookups && surface.memory.completes == completes);

    std::puts("GOP production surface acquire: 18 scenarios passed");
    return 0;
}
