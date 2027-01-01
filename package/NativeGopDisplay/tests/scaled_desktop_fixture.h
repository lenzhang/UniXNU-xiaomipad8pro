// SPDX-License-Identifier: GPL-2.0-or-later
// Host doubles for test_gop_scaled_desktop.py: IOSurfaces in memory, the reserved framebuffer, and what the DPU scans out of it.
#pragma once
#include "../CopyRows.h"
#include "../GopBootCover.h"
#include "../GopCompose.h"
#include "../GopDirectScanout.h"
#include "../GopFrameTrace.h"
#include "../GopScale.h"
#include "../GopVideoPixels.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <strings.h>
#include <map>
#include <vector>

using gopcompose::Rect;
template <class... Args> void gopLog(Args &&...) {}
#define GOPLOG(...) do { if constexpr (false) gopLog(__VA_ARGS__); } while (false)
class IOMemoryMap {
public:
    uint8_t *bytes;
    uint64_t length;
    uint64_t getLength() const { return length; }
    uint64_t getVirtualAddress() const { return reinterpret_cast<uint64_t>(bytes); }
};
std::vector<uint8_t> splash(pianodpu::kSplashBytes);
constexpr int kIODirectionInOut = 0, kIOMapAnywhere = 0, kIOMapWriteCombineCache = 0;
constexpr void *kernel_task = nullptr;
class IOMemoryDescriptor {
public:
    std::vector<uint8_t> bytes;
    uint64_t getLength() const { return bytes.size(); }
    static IOMemoryDescriptor *withPhysicalAddress(uint64_t, uint64_t, int) { return new IOMemoryDescriptor; }
    IOMemoryMap *createMappingInTask(void *, uint64_t, int) { return new IOMemoryMap{splash.data(), splash.size()}; }
    void release() { delete this; }
};
constexpr int32_t kWidth = pianodpu::kPanelWidth, kHeight = pianodpu::kPanelHeight;
constexpr uint32_t kStride = pianodpu::kSplashStride;
class IOSurface {
public:
    uint32_t width, height, pitch;
    IOMemoryDescriptor memory;
    IOSurface(uint32_t w, uint32_t h) : width(w), height(h), pitch((w * 4 + 63) & ~63u), memory{std::vector<uint8_t>(size_t(pitch) * h)} {}
    uint32_t *row(uint32_t y) { return reinterpret_cast<uint32_t *>(memory.bytes.data() + size_t(y) * pitch); }
};
IOMemoryDescriptor *ioSurfaceMemory(IOSurface *s) { return &s->memory; }
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *s) { return &const_cast<IOSurface *>(s)->memory; }
uint32_t ioSurfaceUnlockSeed(const IOSurface *) { return 1; }
void invalidateRows(const gopcompose::RowSource &, int64_t, int64_t, int64_t, int64_t) {}
uint64_t clockNow = 1000;
uint64_t mach_absolute_time() { return ++clockNow; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
struct IOLock {};
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
void IOLockWakeup(IOLock *, void *, bool) {}
IOLock *IOLockAlloc() { return new IOLock; }
void IOLockFree(IOLock *lock) { delete lock; }
constexpr int THREAD_UNINT = 0, KERN_SUCCESS = 0, kIOReturnSuccess = 0, kIOReturnOffline = 1;
using thread_t = void *;
using wait_result_t = int;
// A band thread is done before kernel_thread_start returns, or with lateWakes only after the copy thread slept that often for it.
unsigned lateWakes = 0, timedSleeps = 0, plainSleeps = 0, threadsStarted = 0, refusedThreads = 0;
std::vector<std::function<void()>> lateBands;
void runLateBands()
{
    auto bands = std::move(lateBands);
    lateBands.clear();
    for (auto &band : bands) band();
}
void IOLockSleep(IOLock *, void *, int) { assert(!lateBands.empty()); ++plainSleeps; runLateBands(); }
constexpr int TIMEOUT_URGENCY_SYS_CRITICAL = 1, TIMEOUT_URGENCY_LEEWAY = 32;
constexpr void *THREAD_CONTINUE_NULL = nullptr;
uint32_t armedNs = 0;
int assert_wait_timeout_with_leeway(void *event, int, int urgency, uint32_t ns, uint32_t leeway, uint32_t scale)
{
    assert(event && urgency == (TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY) && ns && !leeway && scale == 1 && !armedNs);
    armedNs = ns;
    return 0;
}
void thread_block(void *)
{
    assert(armedNs && !lateBands.empty());
    clockNow += armedNs;
    armedNs = 0;
    if (++timedSleeps >= lateWakes) runLateBands();
}
template <class F> int kernel_thread_start(F run, void *arg, thread_t *)
{
    if (refusedThreads) return --refusedThreads, !KERN_SUCCESS;
    ++threadsStarted;
    if (lateWakes) lateBands.push_back([=] { run(arg, 0); });
    else run(arg, 0);
    return KERN_SUCCESS;
}
void thread_deallocate(thread_t) {}
thread_t current_thread() { return nullptr; }
void thread_terminate(thread_t) {}
std::map<void *, size_t> allocated;   // the kernel's free needs the size
void *IOMalloc(size_t bytes) { void *p = std::malloc(bytes); allocated[p] = bytes; return p; }
void *IOMallocData(size_t bytes) { return IOMalloc(bytes); }
void IOFree(void *p, size_t bytes) { assert(allocated.at(p) == bytes); allocated.erase(p); std::free(p); }
void IOFreeData(void *p, size_t bytes) { IOFree(p, bytes); }
template <class T> void OSSafeReleaseNULL(T *&object) { object = nullptr; }
uint32_t gCopyThreads = 3;
uint64_t gFlipWithheldUncovered = 0;
struct { uint32_t swapID = 0; } gFlipTraceJob;
uint64_t ticketNowUs() { return clockNow; }
constexpr unsigned kThumbCols = 4, kThumbRows = 4, kSampleStep = 8;
namespace gopgpu {
enum class Result { inactive, gpu, fallback, stopped };
struct Frame { IOSurface *surface = nullptr; };
Result present(IOMemoryMap *, const Frame &frame)   // a copy one to one, as the GPU's is
{
    if (!frame.surface) return Result::fallback;
    std::memset(splash.data(), 0x77, size_t(kStride) * kHeight);
    return Result::gpu;
}
void countFallback(IOMemoryMap *, Result) {}
}

struct NativeGopDisplay {
    using Job = gopcompose::Job;
    struct Mapped { IOMemoryDescriptor *memory; bool cached; };
    struct ScaledCopy { pianodpu::overlay::BaseSize size; uint32_t stride; uint8_t *pixels; };
    enum class ScaledResult { fallback, shown, retry };
    struct FrameStats { uint64_t samples, lit, raw, red, green, blue; uint32_t centre; };
    struct BandWork {
#include "band_work.inc"
    };
    struct BandWorker {
#include "band_worker.inc"
    };
    bool tracedPanel() const { return true; }
    struct SwapState {
        goptrace::Shown shown;
        struct { bool enabled = false; uint64_t coveredUs = 0; } bootCover;
        uint64_t acquiredFence = 0, needFence = 0, fenceObservedUs = 0;
        bool needFenceExact = false, needStrictFence = false, frameHeld = false;
        gopvideo::Image videoPixels;
        const uint8_t *videoBytes = nullptr;
        gopcompose::Plan plan;
        gopcompose::RowSource baseRows, cursorRows;
        gopcompose::Plan glyph;
        Mapped baseMap, cursorMap;
        FrameStats stats;
        PianoDpuFlipRequest flip{}, fallbackFlip{};
        gopcopy::Schedule schedule;
        BandWorker workers[gopcopy::kMaxWorkers];
        gopcompose::ComposeCursor composeCursor;
        struct { struct { void cursorPresented() {} } work; } accounting;
    } state, *fSwapTimeline = &state;

    // The DPU: the pipes on the reserved framebuffer, one to one or stretched from a packed desktop.
    struct { pianodpu::overlay::BaseSize size; uint32_t stride = 0; } scanned;
    bool scalerTakes = true;
    unsigned presented = 0;
    uint32_t callScaler(pianodpu::overlay::BaseSize size, uint32_t stride, uintptr_t kind)
    {
        if (!scalerTakes || !stride) return kPianoDpuFlipPlan;
        if (kind == kPianoDpuScalePresent) scanned = {size, stride}, ++presented;
        return kPianoDpuFlipShown;
    }
    bool pipeTakes = false;   // only the faulted frames' desktop is the panel's own size
    unsigned offers = 0;
    IOSurface *onPipe = nullptr;
    bool dpuFlip(IOSurface *surface, PianoDpuFlipRequest *request, bool = false, bool * = nullptr)
    {
        if (surface) {
            if (!pipeTakes) return false;
            ++offers;
            // Tiles a job still writes do not decode: PianoDpu puts the frame before it back.
            request->result = gpuDone < drawnBy || broken ? kPianoDpuFlipFault : kPianoDpuFlipShown;
            if (request->result != kPianoDpuFlipShown) return false;
            onPipe = surface;
            return true;
        }
        onPipe = nullptr;
        scanned = {};
        return true;
    }
    // The GPU: the jobs that draw the desktop, the last of them, and the last one done.
    uint64_t drawnBy = 0, gpuDone = 0;
    std::vector<uint64_t> later, waits;   // writers that come while a wait runs
    bool broken = false, hangs = false, discarded = false;
    uint32_t querySurfaceFence(const IOSurface *, NativeAdrenoSurfaceFenceReply &reply)
    {
        if (discarded) return NativeAdrenoSurfaceFenceAnswerDiscarded;
        reply = {drawnBy, gpuDone, drawnBy, drawnBy, 1, 0};
        return NativeAdrenoSurfaceFenceAnswerReply;
    }
    bool surfaceDiscarded(const Job &) { return discarded; }
    bool waitGpuFence(uint64_t fence, bool *answered, uint64_t, bool)
    {
        waits.push_back(fence);
        *answered = true;
        if (hangs) return false;
        gpuDone = fence;
        if (!later.empty()) drawnBy = later.back(), later.pop_back();
        return true;
    }
    uint32_t screen(int32_t x, int32_t y) const
    {
        const bool scaled = scanned.size.scaled();
        const uint64_t sx = scaled ? (uint64_t(x) * 2 + 1) * scanned.size.width / (2 * kWidth) : x;
        const uint64_t sy = scaled ? (uint64_t(y) * 2 + 1) * scanned.size.height / (2 * kHeight) : y;
        uint32_t value;
        std::memcpy(&value, splash.data() + sy * (scaled ? scanned.stride : kStride) + sx * 4, 4);
        return value & 0xffffffu;
    }

    gopcompose::PanelState fPanel;
    gopcompose::Tables *fTables = nullptr;
    IOMemoryDescriptor *fDirectSurface = nullptr, *fDirectBacking = nullptr;   // no lease here
    struct { uint64_t v_width = kWidth, v_height = kHeight, v_rowBytes = kStride; } fVideo;
    IOMemoryMap native{splash.data(), uint64_t(kStride) * kHeight}, *fScanoutMap = &native, *fScaledMap = nullptr;
    uint64_t fVideoPhys = pianodpu::kSplash;
    uint8_t *fScanout = splash.data(), *fRow = nullptr, *fDirectShadowPixels = nullptr, *fScaledStage = nullptr;
    uint32_t *fLine = nullptr, *fOverlayRow = nullptr;
    size_t fRowBytes = 0, fScaledStageBytes = 0;
    bool fScalerEnabled = true, fScalerRefusalLogged = false, fScaledPixels = false, fScaleTerminal = false;
    bool fDirectEnabled = false, fGpuPresenterActive = false;
    bool fNeedFenced = false, fFrameCovered = false, fUnfinished = false, fCursorPlaneShown = false, fThumbRequested = false;
    bool fDamageMode = true, fDamageAuditOff = false, fAuditFailedNow = false;
    int32_t fCursorX = 0, fCursorY = 0, fAuditX = 0, fAuditY = 0;
    uint32_t fAuditShown = 0, fAuditWanted = 0, fAuditBad = 0, fAuditCount = 0, fDamageFullS = 0;
    uint32_t fRefreshPolicy = gopcompose::kRefreshAlways, fGpuFenceWaitMs = 1000, fSurfaceFormat = 1, fCursorMode = 1;
    uint64_t fUnfinishedJobs = 0, fRefreshSkipped = 0, fAbortSerial = 0, fLastFullCompose = 0, fFlips = 0, fFlipCopies = 0;
    uint64_t fWholeNoRegion = 0, fWholeUncovered = 0, fWholePeriodic = 0, fWholeOther = 0, fDamageNothing = 0, fCursorForced = 0;
    uint64_t fPrepareNs = 0, fReadNs = 0, fConvertNs = 0, fWriteNs = 0, fCopies = 0, fThumbNext = 0, fRefreshAborts = 0;
    uint32_t fThumbPeriod = 0, *fThumbLuma = nullptr, *fThumbCount = nullptr;

    ~NativeGopDisplay()
    {
        if (fLine) {
            IOFree(fLine, kWidth * 4), IOFree(fOverlayRow, kWidth * 4), IOFree(fRow, fRowBytes);
            IOFree(fTables, sizeof *fTables);
        }
        if (fDirectShadowPixels) IOFree(fDirectShadowPixels, uint64_t(kStride) * kHeight);
        delete fScaledMap;
        assert(allocated.empty());
    }
    bool ensureBuffers()
    {
        if (fLine) return true;
        fRowBytes = kWidth * 8;
        fRow = static_cast<uint8_t *>(IOMalloc(fRowBytes));
        fLine = static_cast<uint32_t *>(IOMalloc(kWidth * 4));
        fOverlayRow = static_cast<uint32_t *>(IOMalloc(kWidth * 4));
        fTables = static_cast<gopcompose::Tables *>(IOMalloc(sizeof *fTables));
        fTables->init();
        return true;
    }
    bool restoreDirect() { return true; }
    bool keepDirect() { return true; }
    bool releasePanelSurface(bool = false) { return true; }
    bool clearCursorPlane() { return true; }
    bool cursorPlaneEnabled() { return false; }
    bool cursorCanOutliveBase(const Job &) { return false; }
    bool runCursorPosition(const Job &) { std::abort(); }   // no surface of a scaled desktop is on the pipes here
    void invalidateCursorHoldImage() {}
    void cursorRefusal(PianoDpuCursorResult) {}
    bool presentationOnline() const { return true; }
    void markScaleTerminal() { std::abort(); }
    int scaleRecovery(PianoDpuScaleRecovery) { scanned = {}; return kIOReturnSuccess; }
    bool coverBootSwap(const Job &, IOSurface *, bool) { return false; }
    bool directLeaseCurrent() { return true; }
    unsigned sourceChecks = 0;
    bool stale = false;   // the desktop was written again under the rows
    bool directSourcesCurrent(const Job &) { ++sourceChecks; return !stale; }
    // The pointer's plane while a frame is composed: how long a look takes, when the next is due, and how many there are until the plane
    // is gone. cursorWaitSlice itself is test_gop_cursor_holds.py's.
    unsigned looks = 0, planeLooks = UINT32_MAX;
    uint64_t lookTicks = 0;
    uint64_t cursorWaitSlice(uint64_t &deadline)
    {
        assert(state.composeCursor.active && !lateBands.empty());   // only while rows are copied
        clockNow += lookTicks;
        if (++looks > planeLooks) return UINT64_MAX;
        deadline = clockNow + 100;
        return 100;
    }
    void joinBands(IOLock *, uint32_t &pending);
    bool directProducerReady(const Job &) { return true; }
    bool panelFenceReady() { return true; }
    void noteJobFence(const Job &, bool covered) { fFrameCovered = covered; }
    bool skipChangedFrame(const Job &) { std::abort(); }
    void recordLatch(const PianoDpuFlipRequest &, bool) {}
    gopgpu::Frame gpuCopySource(IOSurface *surface) { return {surface}; }
    bool runCursorJob(const Job &, IOSurface *, IOSurface *, const gopcompose::Overlay &, const Rect &, bool, bool &, bool = false,
                      bool * = nullptr) { return false; }
    bool overlayOf(IOSurface *glyph, int32_t x, int32_t y, gopcompose::Overlay *overlay, const gopcompose::CursorGeometry &geometry = {})
    {
        if (!glyph) return false;
        *overlay = {.visible = true, .x = x, .y = y, .glyph = {0, 0, int32_t(glyph->width), int32_t(glyph->height)}, .hotX = 10, .hotY = 12};
        gopcompose::placeCursor(*overlay, geometry);
        return true;
    }
    bool held = false;   // the desktop's pixels cannot be had now
    bool openSource(IOSurface *surface, gopcompose::RowSource *source, Mapped *mapped, bool base)
    {
        if (base && held) {
            state.frameHeld = true;
            return false;
        }
        *source = {surface->memory.bytes.data(), surface->pitch, surface->width, surface->height, gopcompose::kFormatBGRA};
        *mapped = {&surface->memory, true};
        return true;
    }
    bool openVideo(const Job &) { std::abort(); }
    unsigned sampled = 0;   // rows that statistics and the thumbnail were taken of
    void sampleRow(const uint32_t *row, const uint8_t *, unsigned, uint64_t, uint64_t, uint64_t, FrameStats &, bool)
    {
        const auto *at = reinterpret_cast<const uint8_t *>(row);
        assert(!fDirectEnabled || (at >= fScanout && at < fScanout + size_t(kStride) * kHeight));   // of the picture that is shown
        ++sampled;
    }
    void auditDamage(const gopcompose::Plan &, const gopcompose::RowSource &, bool, const Rect &) {}
    bool copyStats(const gopcompose::Plan &, uint64_t, uint64_t, uint64_t, bool, bool, bool, bool) { ++fCopies; return false; }
    static void copyBandThreadMain(void *, wait_result_t);

    bool runJob(const Job &, bool retired, bool covered, bool *flipped, bool *shown);
    ScaledResult runScaledJob(const Job &);
    bool restoreScaled();
    bool drawJob(const Job &, bool covered, bool *flipped, bool *shown);
    bool flipOnceWhole(const Job &, IOSurface *, PianoDpuFlipRequest &);
    bool finishDraw(const Job &, bool *flipped, bool *shown, IOSurface *base, IOSurface *cursor, const gopcompose::Overlay &,
                    const Rect &onPanel, bool frameCovered, uint64_t jobStart);
    bool runNativeRecovery(const Job &, bool retired);
    void composeBands(BandWorker &);
    bool compose(const gopcompose::Plan &, const Job &, IOSurface *base, IOSurface *cursor, const gopcompose::Overlay &,
                 const Rect &onPanel, bool *complete = nullptr, const ScaledCopy *scaled = nullptr, bool recovering = false,
                 bool *frameCopied = nullptr, bool leasedShadow = false);
};
