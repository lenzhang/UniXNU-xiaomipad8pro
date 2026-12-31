// SPDX-License-Identifier: GPL-2.0-or-later
// Host doubles for test_gop_skipped_frame.py: a GPU fence counter, IOSurfaces in memory and the copy thread's state.
#pragma once
#include "../CopyRows.h"
#include "../GopBootCover.h"
#include "../GopCompose.h"
#include "../GopDirectScanout.h"
#include "../GopFrameTrace.h"
#include "../GopFence.h"
#include "../GopLayerRoles.h"
#include "../GopScale.h"
#include "../GopVideoPixels.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using gopcompose::Rect;
template <class... Args> void gopLog(Args &&...) {}
#define GOPLOG(...) do { if constexpr (false) gopLog(__VA_ARGS__); } while (false)
class OSObject {
public:
    mutable int refs = 0;
    void retain() const { ++refs; }
    void release() const { assert(refs > 0); --refs; }
};
struct IOMemoryDescriptor {
    std::vector<uint8_t> bytes;
    uint64_t getLength() const { return bytes.size(); }
};
constexpr int32_t kWidth = 32, kHeight = 16;
constexpr uint32_t kStride = kWidth * 4;
struct IOSurface : OSObject {
    uint32_t format = gopcompose::kFormatBGRA, seed = 1;
    uint64_t width = kWidth, height = kHeight;
    bool linear = true, readable = true;
    mutable IOMemoryDescriptor memory{std::vector<uint8_t>(kStride * kHeight)};
    void fill(uint32_t pixel)   // the app writes the whole surface again: a new revision
    {
        for (size_t i = 0; i < memory.bytes.size(); i += 4) std::memcpy(memory.bytes.data() + i, &pixel, 4);
        ++seed;
    }
    void luma(uint8_t value)    // an NV12 movie frame: grey
    {
        format = gopcompose::kFormat420v;
        width = 16, height = 8;
        memory.bytes.assign(16 * 8 + 16 * 4, 128);
        std::memset(memory.bytes.data(), value, 16 * 8);
        ++seed;
    }
    bool movie() const { return format == gopcompose::kFormat420v; }
};
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *s) { return &s->memory; }
uint32_t ioSurfaceUnlockSeed(const IOSurface *s) { return s->seed; }
uint32_t ioSurfacePixelFormat(const IOSurface *s) { return s->format; }
uint32_t ioSurfacePlaneCount(const IOSurface *s) { return s->movie() ? 2 : 0; }
uint64_t ioSurfaceWidth(const IOSurface *s) { return s->width; }
uint64_t ioSurfaceHeight(const IOSurface *s) { return s->height; }
uint64_t ioSurfacePlaneOffset(const IOSurface *, unsigned i) { return i ? 16 * 8 : 0; }
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, unsigned) { return 16; }
uint64_t ioSurfacePlaneWidth(const IOSurface *, unsigned i) { return i ? 8 : 16; }
uint64_t ioSurfacePlaneHeight(const IOSurface *, unsigned i) { return i ? 4 : 8; }
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, unsigned i) { return i ? 2 : 1; }
bool ioSurfaceLinear(const IOSurface *s, unsigned) { return s->linear; }
void invalidateForRead(const uint8_t *, uint64_t, bool = true) {}
void invalidateRows(const gopcompose::RowSource &, int64_t, int64_t, int64_t, int64_t) {}
uint64_t clockNow = 1000;
uint64_t mach_absolute_time() { return ++clockNow; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
struct IOLock {};
IOLock copyLock;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
void IOLockWakeup(IOLock *, void *, bool) {}
IOLock *IOLockAlloc() { return new IOLock; }
void IOLockFree(IOLock *lock) { delete lock; }
constexpr int THREAD_UNINT = 0, KERN_SUCCESS = 0;
void IOLockSleep(IOLock *, void *, int) { std::abort(); }
int IOLockSleepDeadline(IOLock *, void *, uint64_t, int) { std::abort(); }
using thread_t = void *;
template <class F> int kernel_thread_start(F, void *, thread_t *) { return 1; }
void thread_deallocate(thread_t) {}
void *IOMalloc(size_t bytes) { return std::malloc(bytes); }
void *IOMallocData(size_t bytes) { return std::malloc(bytes); }
void IOFree(void *p, size_t) { std::free(p); }
void IOFreeData(void *p, size_t) { std::free(p); }
void bzero(void *p, size_t n) { std::memset(p, 0, n); }
uint32_t gCopyThreads = 1;   // one band worker: the caller draws every row
constexpr unsigned kThumbCols = 4, kThumbRows = 4, kSampleStep = 8;
constexpr int kIOReturnSuccess = 0;

struct NativeGopDisplay {
    using Job = gopcompose::Job;
    struct Mapped { IOMemoryDescriptor *memory; bool cached; };
    struct ScaledCopy { struct { uint32_t width, height; } size; uint32_t stride; uint8_t *pixels; };
    enum class ScaledResult { fallback, shown, retry };
    enum class NativeRecovery { idle, pending };
    struct FrameStats { uint64_t samples, lit, raw, red, green, blue; uint32_t centre; };
    struct BandWork {
        NativeGopDisplay *owner;
        const gopcopy::Schedule &schedule;
        const gopcompose::RowSource *base, *cursor;
        const gopcompose::Overlay &overlay;
        const Rect &onPanel;
        const Job &job;
        uint8_t *destination;
        size_t lineBytes, workspaceBytes, stride;
        bool writeCombined, stretched;
        IOLock *doneLock;
        uint32_t *pending;
    };
    struct BandWorker {
        const BandWork *work;
        uint8_t *workspace = nullptr;
        uint64_t readNs = 0, convertNs = 0, writeNs = 0;
        gopcompose::ComposeCursor *pointer = nullptr;
        unsigned index;
        bool aborted = false;
    };
    bool tracedPanel() const { return true; }
    struct SwapState {
        goptrace::Shown shown;
        Job refresh, queued;
        gopcompose::ScanoutSource sources[2] = {};
        gopcompose::VideoInput underlay[gopcompose::kLayers];
        gopbootcover::State bootCover;
        struct { struct { void cursorPresented() {} } work; } accounting;
        uint64_t acquiredFence = 0, needFence = 0;
        bool needFenceExact = false, needStrictFence = false, frameHeld = false, conversionStale = false;   // conversionStale: --revision
        gopvideo::Image videoPixels;
        const uint8_t *videoBytes = nullptr;
        gopcompose::Plan plan;
        gopcompose::RowSource baseRows, cursorRows;
        Mapped baseMap, cursorMap;
        FrameStats stats;
        PianoDpuFlipRequest fallbackFlip{};
        gopcopy::Schedule schedule;
        BandWorker workers[gopcopy::kMaxWorkers];
        gopcompose::ComposeCursor composeCursor;
    } state, *fSwapTimeline = &state;

    // The GPU: what it handed out and what it retired. Not answering: a device loss.
    uint32_t issued = 1, retired = 1;
    bool gpuAnswers = true;
    pianodisplay::Fence direct() const { return {2, 1ull << 63, 0, issued, retired}; }
    bool gpuFence(uint32_t *fence, pianodisplay::Fence *producer = nullptr)
    {
        if (!gpuAnswers) return false;
        if (producer) *producer = direct();
        *fence = issued;
        return true;
    }
    bool readDirectFence(pianodisplay::Fence &fence) { fence = direct(); return gpuAnswers; }
    bool readGpuFenceSequence(uint64_t *, uint64_t *) { return false; }
    bool readGpuFences(uint32_t *submitted, uint32_t *completed)
    {
        *submitted = issued;
        *completed = retired;
        return gpuAnswers;
    }

    gopcompose::Pipeline fPipe;
    gopcompose::LayerRoles fRoles;
    gopcompose::PanelState fPanel;
    gopcompose::Slot fSlot;
    gopcompose::Busy fBusy;
    gopcompose::Tables tables{}, *fTables = &tables;
    IOLock *fCopyLock = &copyLock;
    struct { uint64_t v_width = kWidth, v_height = kHeight, v_rowBytes = kStride; } fVideo;
    std::vector<uint8_t> panel = std::vector<uint8_t>(kStride * kHeight);
    std::vector<uint32_t> rows = std::vector<uint32_t>(kWidth * 8);
    uint8_t *fScanout = panel.data(), *fRow = reinterpret_cast<uint8_t *>(rows.data()), *fDirectShadowPixels = nullptr,
            *fScaledStage = nullptr;
    uint32_t *fLine = rows.data() + kWidth * 2, *fOverlayRow = rows.data() + kWidth * 4;
    size_t fRowBytes = kWidth * 8, fScaledStageBytes = 0;
    bool fDirectEnabled = true, fDirectNeedsShadow = false, fDirectAwaitingBase = false, fScaleTerminal = false, fScaledPixels = false;
    bool fNeedFenced = false, fFrameCovered = false, fUnfinished = false, fVblIdle = false, fDpCursorYield = false;
    bool fCursorPlaneShown = false, fThumbRequested = false, fPhysical = false;
    NativeRecovery fNativeRecovery = NativeRecovery::idle;
    uint8_t fDirectSlots = 1, fDirectReadySlots = 1;
    uint32_t fRefreshPolicy = gopcompose::kRefreshUncovered, fGpuFenceWaitMs = 1000, fSurfaceFormat = 1;
    uint64_t fUnfinishedJobs = 0, fRetries = 0, fRefreshSkipped = 0, fAbortSerial = 0, fCopyRequestTime = 0;
    uint64_t fPrepareNs = 0, fReadNs = 0, fConvertNs = 0, fWriteNs = 0, fCopies = 0, fThumbNext = 0;
    uint32_t fThumbPeriod = 0, *fThumbLuma = nullptr, *fThumbCount = nullptr;
    struct Event {
        unsigned count = 0;
        void interruptOccurred(void *, void *, int) { ++count; }
    } event, *fJobDone = &event;
    unsigned composed = 0;
    bool heldFlip = false;   // the DPU finds the desktop drawn again under its offer
    bool readableTiles = true;   // the GPU client decodes the desktop for the CPU
    Job retryJob;
    unsigned held = 0;

    ~NativeGopDisplay() { std::free(fDirectShadowPixels); }
    void retainJob(const Job &job) { hold(job, true); }
    void releaseJob(const Job &job) { hold(job, false); }
    void hold(const Job &job, bool take)
    {
        for (const void *p : {job.base, job.overlay, job.underlay.surface})
            if (const auto *surface = static_cast<const IOSurface *>(p)) take ? surface->retain() : surface->release();
    }
    bool ensureBuffers() { return true; }
    bool restoreDirect() { fDirectNeedsShadow = false; return fDirectAwaitingBase = true; }
    bool keepDirect() { fDirectNeedsShadow = false; return true; }
    bool releasePanelSurface(bool = false) { return keepDirect(); }
    bool restoreScaled() { return true; }
    bool clearCursorPlane() { return true; }
    bool cursorPlaneEnabled() { return false; }
    bool cursorCanOutliveBase(const Job &) { return false; }
    bool runCursorPosition(const Job &) { std::abort(); }
    void invalidateCursorHoldImage() {}
    void cursorRefusal(PianoDpuCursorResult) {}
    unsigned fCursorMode = 1;
    ScaledResult runScaledJob(const Job &) { return ScaledResult::fallback; }
    bool coverBootSwap(const Job &, IOSurface *, bool) { return false; }
    bool directLeaseCurrent() { return true; }
    bool dpuFlip(IOSurface *, PianoDpuFlipRequest *, bool = false, bool * = nullptr) { return true; }
    bool overlayOf(IOSurface *glyph, int32_t x, int32_t y, gopcompose::Overlay *overlay, const gopcompose::CursorGeometry &geometry = {})
    {
        if (!glyph || !glyph->readable) return false;
        *overlay = {.visible = true, .x = x, .y = y, .glyph = {0, 0, 2, 2}};
        gopcompose::placeCursor(*overlay, geometry);
        return true;
    }
    bool openSource(IOSurface *surface, gopcompose::RowSource *source, Mapped *mapped, bool base)
    {
        if (base && !readableTiles) state.frameHeld = true;
        if (!surface->readable || (base && !readableTiles)) return false;
        *source = {surface->memory.bytes.data(), kStride, kWidth, kHeight, gopcompose::kFormatBGRA};
        *mapped = {&surface->memory, false};
        return true;
    }
    const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *memory, bool *cached)
    {
        *cached = true;
        return memory->bytes.data();
    }
    void sampleRow(const uint32_t *, const uint8_t *, unsigned, uint64_t, uint64_t, uint64_t, FrameStats &, bool) {}
    void auditDamage(const gopcompose::Plan &, const gopcompose::RowSource &, bool, const Rect &) {}
    bool copyStats(const gopcompose::Plan &, uint64_t, uint64_t, uint64_t, bool, bool, bool, bool) { ++composed; return false; }
    static void copyBandThreadMain(void *, int) {}

    void noteJobFence(const Job &, bool covered);
    bool panelFenceReady();
    bool gpuRetired(uint32_t fence, bool requireAnswer);
    bool runJob(const Job &, bool retired, bool covered, bool *flipped, bool *shown);
    bool drawJob(const Job &job, bool, bool *, bool *)   // the composition into the boot framebuffer
    {
        state.frameHeld = state.conversionStale = std::exchange(heldFlip, false);
        if (state.frameHeld) return HELD;
        auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
        const auto plan = gopcompose::fullCopyPlan(gopcompose::panelRect(kWidth, kHeight));
        assert(!compose(plan, job, base, nullptr, {}, {}));
        gopcompose::commitJob(fPanel, plan, false, {});
        fUnfinished = false;
        return true;
    }
    bool directProducerReady(const Job &);
    bool directSourcesCurrent(const Job &);
    bool skipChangedFrame();
    bool skipChangedFrame(const Job &);
    void leaveUndrawn(const Job &);
    void queueRetry();
    bool runVideoJob(const Job &, bool covered, bool &shown);
    bool openVideo(const Job &);
    void composeBands(BandWorker &);
    void pollComposeCursor() { std::abort(); }   // no direct frame here
    bool compose(const gopcompose::Plan &, const Job &, IOSurface *base, IOSurface *cursor, const gopcompose::Overlay &,
                 const Rect &onPanel, bool *complete = nullptr, const ScaledCopy *scaled = nullptr, bool recovering = false,
                 bool *frameCopied = nullptr, bool leasedShadow = false, bool deferPublish = false);
    void queueRefresh(const Job &, bool nativeRecovery = false);
    void drainFenceCursor_gated() {}
    void retryTick();
    void finish(bool signal);
    void jobDone(bool done);

    uint32_t pixel(int32_t x, int32_t y) const
    {
        uint32_t value;
        std::memcpy(&value, panel.data() + y * kStride + x * 4, 4);
        return value & 0xffffffu;
    }
    // program_hardware_gated's part: the swap's layers, their revisions and fence into a job for the copy thread.
    void swap(gopcompose::SwapLayers layers, bool movieReady = true, Rect source = {0, 0, 16, 8})
    {
        constexpr unsigned slot = gopcompose::kFirstPassThroughSlot;
        pianodisplay::Fence producer;
        uint32_t fence = 0;
        const bool fenced = gpuFence(&fence, &producer);
        for (unsigned i = 0; i < 2; ++i)
            if (const auto *s = layers.mask >> i & 1 ? static_cast<const IOSurface *>(layers.surface[i]) : nullptr)
                state.sources[i] = {producer, &s->memory, s->seed};
        if (layers.mask >> slot & 1) {
            const auto *s = static_cast<const IOSurface *>(layers.surface[slot]);
            fRoles.kind[slot] = gopcompose::SlotKind(uint8_t(gopcompose::SlotKind::video) |
                                                     (movieReady ? gopcompose::LayerRoles::kReady : 0));
            state.underlay[slot] = {s, &s->memory, source, {8, 4, 16, 8}, s->seed, false};
        }
        const bool movie = fRoles.role(slot) == gopcompose::SlotKind::video;
        state.underlay[slot].ready = (uint8_t(fRoles.kind[slot]) & gopcompose::LayerRoles::kReady) != 0;
        gopcompose::LayerChange change;
        auto job = fPipe.swapJob(layers, fenced, fence, true, &change, movie ? slot : gopcompose::kLayers, false);
        fPipe.refreshLeft = 0;   // the countdown is over: only a retry can draw again
        job.scanoutActive = fDirectSlots;
        job.scanoutFamilyReady = fDirectReadySlots == fDirectSlots;
        for (unsigned i = 0; i < 2; ++i) job.scanout[i] = state.sources[i];
        if (job.video) job.underlay = state.underlay[slot];
        retainJob(job);
        Job displaced;
        assert(gopcompose::offer(fSlot, job, &displaced) == gopcompose::Offer::Taken);
    }
    bool work(bool signal = true)   // the copy thread: one job. False: none was waiting
    {
        Job job = std::exchange(retryJob, {});
        if (!job.serial && !gopcompose::takeJob(fSlot, fBusy, &job)) return false;
        const bool passed = !job.fenced || (gpuAnswers && int32_t(retired - job.fence) >= 0);
        const bool covered = job.fenced && passed;
        state.acquiredFence = job.fence;
        bool shown = false, flipped = false;
        if (!(job.video ? runVideoJob(job, covered, shown) : runJob(job, passed || !gpuAnswers, covered, &flipped, &shown))) {
            assert(!shown && job.serial);
            ++held;
            retryJob = job;   // copyLoop's rule: the job keeps its surfaces and its serial, and runs again
            return true;
        }
        uint64_t serial = 0;
        gopcompose::finishJob(fBusy, &serial, 0);
        releaseJob(job);
        finish(signal && !job.refresh);
        return true;
    }
    void swap_begin_gated()   // the vsync tick: it stops once nothing needs it
    {
        retryTick();
        fVblIdle = gopcompose::vblIdleStops(true, fPipe.refreshLeft, fUnfinished, false, false);
    }
    // Vsyncs until the tick stops, at most LIMIT: each is a tick and the copy thread's work on what it queued.
    unsigned vsyncs(unsigned limit = 4)
    {
        unsigned n = 0;
        while (n < limit) {
            swap_begin_gated();
            if (fVblIdle) break;
            ++n;
            work();
        }
        return n;
    }
};
using Job = NativeGopDisplay::Job;
