// SPDX-License-Identifier: GPL-2.0-or-later
// Script the real hand-off entry points on the host with task/map/IOLock doubles.
#define GOP_GPU_PRESENTER_HOST 1
#include "../NativeGOPPresenter.cpp"

#include <cstddef>
#include <future>

using namespace gopgpu;
using namespace std::chrono_literals;

static_assert(NGP_VERSION == 1 && NGP_BGRX8888 == 1 && NGP_RGBA16F_LINEAR == 2 && NGP_RGBA16F_ENCODED == 3);
static_assert(NGP_METHOD_MODE == 0 && NGP_METHOD_WAIT_SWAP == 2 &&
              NGP_METHOD_COMPLETE_SWAP == 3 && NGP_METHOD_HOLD == 6 && NGP_MEMORY_SCANOUT_RW == 1);
static_assert(sizeof(NGPHold) == 8 && offsetof(NGPHold, ticket) == 0);
static_assert(offsetof(NGPMode, version) == 0 && offsetof(NGPMode, format) == 4 && offsetof(NGPMode, width) == 8 &&
              offsetof(NGPMode, height) == 16 && offsetof(NGPMode, stride) == 24 && offsetof(NGPMode, bytes) == 32);
static_assert(offsetof(NGPTransfer, sequence) == 0 && offsetof(NGPTransfer, bytes) == 8);
static_assert(offsetof(NGPWait, timeout_ms) == 0);
static_assert(offsetof(NGPSwap, sequence) == 0 && offsetof(NGPSwap, address) == 8 && offsetof(NGPSwap, bytes) == 16 &&
              offsetof(NGPSwap, stride) == 24 && offsetof(NGPSwap, width) == 32 && offsetof(NGPSwap, height) == 36 &&
              offsetof(NGPSwap, format) == 40 && offsetof(NGPSwap, reserved) == 44);
static_assert(offsetof(NGPComplete, sequence) == 0 && offsetof(NGPComplete, status) == 8 && offsetof(NGPComplete, reserved) == 12);

unsigned checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { std::fprintf(stderr, "%s:%d failed: %s\n", __FILE__, __LINE__, #x); std::abort(); } \
} while (false)

struct Fixture {
    Task owner, stranger;
    IOMemoryDescriptor scanout, source;
    IOMemoryMap mapping{&scanout, 16384};
    IOInterruptEventSource repairs;
    OSObject surface;
    Frame frame{&surface, &source, 0, 16384, 128, 32, 16, NGP_BGRX8888};
    std::atomic<unsigned> cpuCopies{0}, latches{0}, retirements{0};

    IOReturn modeFor(task_t task, NGPMode &out)
    {
        return native_gop_handoff_call(NGP_METHOD_MODE, task, nullptr, 0, &out, sizeof(out));
    }
    IOReturn waitFor(task_t task, uint64_t timeout, NGPSwap &out)
    {
        const NGPWait wait{timeout};
        return native_gop_handoff_call(NGP_METHOD_WAIT_SWAP, task, &wait, sizeof(wait), &out, sizeof(out));
    }
    IOReturn complete(task_t task, uint64_t sequence, uint32_t status = 0)
    {
        const NGPComplete done{sequence, status, 0};
        return native_gop_handoff_call(NGP_METHOD_COMPLETE_SWAP, task, &done, sizeof(done), nullptr, 0);
    }
    void connect()
    {
        NGPMode out{};
        CHECK(modeFor(&owner, out) == kIOReturnSuccess);
        CHECK(out.version == NGP_VERSION && out.width == 32 && out.height == 16 && out.stride == 128 && out.bytes == 2048);
        NGPSwap swap{};
        CHECK(waitFor(&owner, 0, swap) == kIOReturnTimeout);
    }
    auto worker(bool bootBack = false)
    {
        return std::async(std::launch::async, [this, bootBack] {
            const Result outcome = present(&mapping, frame);
            if (outcome == Result::stopped)
                return outcome;
            if (outcome != Result::gpu) {
                ++cpuCopies;
                countFallback(&mapping, outcome);
            }
            if (bootBack) ++latches;
            ++retirements;
            return outcome;
        });
    }
    NGPSwap next()
    {
        NGPSwap swap{};
        CHECK(waitFor(&owner, 500, swap) == kIOReturnSuccess);
        CHECK(swap.address == 0x4000 && swap.bytes == 16384 && swap.stride == 128 && swap.width == 32 &&
              swap.height == 16 && swap.format == NGP_BGRX8888 && swap.sequence && swap.reserved);
        return swap;
    }
};

static IOReturn hold(task_t task, uint64_t in, uint64_t *out)
{
    const NGPHold request{in};
    NGPHold reply{~0ull};
    const IOReturn status = native_gop_handoff_call(NGP_METHOD_HOLD, task, &request, sizeof(request), &reply, sizeof(reply));
    if (out)
        *out = reply.ticket;
    return status;
}

// NGP_METHOD_HOLD (GopDisplayHold.h): take and end through the hand-off entry, owner-checked; a waiting swap's check arms the kick, the
// end fires every registered display's source once; the hand-off connection's close drops the task's holds; nothing fires an
// unregistered source.
static void testHolds(Fixture &f)
{
    IOInterruptEventSource panel, external;
    IOWorkLoop panelLoop, externalLoop;
    gophold::DisplayQueue panelQueue, externalQueue;
    auto drop = [](OSObject *, const gophold::Failure &) {};
    gophold::registerQueue(panelQueue, &panelLoop, &panel, &panel, drop);
    gophold::registerQueue(externalQueue, &externalLoop, &external, &external, drop);
    CHECK(panelQueue.serial && externalQueue.serial);
    uint64_t ticket = 0, echoed = 0;
    CHECK(native_gop_handoff_call(NGP_METHOD_HOLD, &f.owner, nullptr, 0, &ticket, sizeof(ticket)) == kIOReturnBadArgument);
    CHECK(hold(&f.owner, 0, &ticket) == kIOReturnSuccess && ticket);
    const uint64_t submitted = mach_continuous_time();
    CHECK(gophold::check(submitted, submitted, ~0ull) == gophold::Verdict::wait);
    CHECK(hold(&f.stranger, ticket, &echoed) == kIOReturnNotFound && panel.interrupts == 0);
    CHECK(hold(&f.owner, ticket, &echoed) == kIOReturnSuccess && echoed == ticket);
    CHECK(panel.interrupts == 1 && external.interrupts == 1);
    CHECK(gophold::check(submitted, mach_continuous_time(), ~0ull) == gophold::Verdict::go);
    CHECK(hold(&f.owner, ticket, &echoed) == kIOReturnNotFound);
    // An end while no swap waits fires nothing.
    CHECK(hold(&f.owner, 0, &ticket) == kIOReturnSuccess && hold(&f.owner, ticket, nullptr) == kIOReturnSuccess);
    CHECK(panel.interrupts == 1);
    // A full table refuses; the closed connection's drop ends the owner's holds and fires the waiting displays.
    for (unsigned i = 0; i < gophold::kSlots; ++i)
        CHECK(hold(&f.owner, 0, &ticket) == kIOReturnSuccess);
    CHECK(hold(&f.owner, 0, &ticket) == kIOReturnNoResources);
    CHECK(gophold::check(0, mach_continuous_time(), ~0ull) == gophold::Verdict::wait);
    gophold::unregisterQueue(externalQueue);
    // The frame timeline: every swap submitted by now waits up to the newest of them, and one end tells that all have gone.
    static uint64_t newest;
    static unsigned dropped;
    newest = gophold::newest();
    CHECK(newest);
    goptrace::sink = [](uint64_t, uint32_t kind, uint32_t a, uint32_t b, uint32_t c) {
        CHECK(kind == kPianoTraceHoldEnd && a == newest && b == 2 && !c);
        ++dropped;
    };
    native_gop_handoff_closed(&f.owner);
    goptrace::sink = nullptr;
    CHECK(dropped == 1 && !gophold::newest());
    CHECK(panel.interrupts == 2 && external.interrupts == 1);
    unsigned outstanding = 99;
    const gophold::Stats stats = gophold::snapshot(&outstanding);
    CHECK(outstanding == 0 && stats.taken == 2 + gophold::kSlots && stats.ended == 2 && stats.refused == 1 &&
          stats.strays == 2 && stats.dropped == gophold::kSlots);
    gophold::unregisterQueue(panelQueue);
}

static void testFailedHoldSweep(Fixture &f)
{
    struct Head : OSObject {
        uint64_t submitted = 0;
        unsigned dropped = 0;
    } panel, external;
    IOWorkLoop panelLoop, externalLoop;
    gophold::DisplayQueue panelQueue, externalQueue;
    auto drop = [](OSObject *owner, const gophold::Failure &failure) {
        auto &head = *static_cast<Head *>(owner);
        CHECK(failure.covers(head.submitted));
        CHECK(gophold::check(head.submitted, mach_continuous_time(), ~0ull) == gophold::Verdict::expired);
        ++head.dropped;
    };
    gophold::registerQueue(panelQueue, &panelLoop, &panel, nullptr, drop);
    gophold::registerQueue(externalQueue, &externalLoop, &external, nullptr, drop);
    uint64_t ticket = 0;
    CHECK(hold(&f.owner, 0, &ticket) == kIOReturnSuccess && ticket);
    panel.submitted = external.submitted = mach_continuous_time();
    CHECK(hold(&f.owner, ticket | gophold::kFailedEnd, nullptr) == kIOReturnSuccess);
    CHECK(panel.dropped == 1 && external.dropped == 1);
    CHECK(gophold::check(panel.submitted, mach_continuous_time(), ~0ull) == gophold::Verdict::go);
    CHECK(hold(&f.owner, ticket | gophold::kFailedEnd, nullptr) == kIOReturnNotFound);
    CHECK(panel.dropped == 1 && external.dropped == 1);
    gophold::unregisterQueue(externalQueue);
    gophold::unregisterQueue(panelQueue);
}

static void testHoldIncidents(Fixture &f)
{
    using gophold::Incident;
    using gophold::Verdict;
    constexpr uint64_t submitted = 160, guard = 100;
    constexpr uint32_t swapID = 17;
    constexpr gophold::Time taken{150, 100};
    const uint64_t ticket = gophold::table.take(&f.owner, taken);
    CHECK(ticket);
    // Sleep advances the submission clock. The guard still expires after 100 awake ticks.
    CHECK(gophold::check(149, {2000, 199}, guard, swapID) == Verdict::go);
    CHECK(gophold::check(submitted, {2000, 199}, guard, swapID) == Verdict::wait);
    CHECK(gophold::check(submitted, {2001, 200}, guard, swapID) == Verdict::expired);
    CHECK(gophold::check(submitted, {2002, 201}, guard, swapID + 1) == Verdict::expired);
    unsigned outstanding;
    CHECK(gophold::snapshot(&outstanding).expired == 1 && outstanding == 1);
    CHECK(hold(&f.owner, ticket, nullptr) == kIOReturnSuccess);
    CHECK(hold(&f.owner, ticket, nullptr) == kIOReturnNotFound);

    Incident recent[gophold::kRecentHolds];
    gophold::snapshot(nullptr, &recent);
    const auto &expired = recent[gophold::kRecentHolds - 2];
    const auto &stray = recent[gophold::kRecentHolds - 1];
    CHECK(expired.kind == Incident::Kind::expired && expired.ticket == ticket && expired.swapID == swapID &&
          expired.takenAt.continuous == 150 && expired.takenAt.absolute == 100 && expired.swapSubmittedAt == submitted &&
          expired.checkedAt.continuous == 2001 && expired.checkedAt.absolute == 200 && expired.guard == guard &&
          expired.endedAbsolute >= expired.checkedAt.absolute);
    CHECK(stray.kind == Incident::Kind::stray && stray.ticket == ticket && !stray.checkedAt.continuous &&
          stray.endedAbsolute >= expired.endedAbsolute);
    sysctl_req report;
    CHECK(registeredOid->oid_handler(registeredOid, nullptr, 0, &report) == 0);
    CHECK(report.value.find(" hold_check=" + std::to_string(ticket) + ",17,150,160,2001,100,200,100,100," +
          std::to_string(expired.endedAbsolute) + ",expired") != std::string::npos && report.value.ends_with(",stray"));

    const uint64_t failed = gophold::table.take(&f.owner, taken);
    CHECK(failed && gophold::check(submitted, {2001, 200}, guard, swapID) == Verdict::expired);
    CHECK(hold(&f.owner, failed | gophold::kFailedEnd, nullptr) == kIOReturnSuccess);
    CHECK(gophold::check(submitted, {2002, 201}, guard, swapID) == Verdict::go);
    gophold::snapshot(nullptr, &recent);
    CHECK(recent[gophold::kRecentHolds - 1].ticket == failed &&
          recent[gophold::kRecentHolds - 1].endedAbsolute >= 200);

    for (unsigned i = 0; i <= gophold::kRecentHolds; ++i)
        CHECK(hold(&f.owner, failed + i + 1, nullptr) == kIOReturnNotFound);
    gophold::snapshot(nullptr, &recent);
    for (unsigned i = 0; i < gophold::kRecentHolds; ++i)
        CHECK(recent[i].ticket == failed + i + 2 && recent[i].kind == Incident::Kind::stray);
}

static void testProducts()
{
    Fixture f;
    taskInCall = &f.owner;
    CHECK(activate(&f.mapping, {NGP_VERSION, NGP_BGRX8888, 32, 16, 128, 2048}, &f.repairs));
    f.connect();
    Product product{[](uint32_t id) -> OSObject * { return id == 73 ? new OSObject : nullptr; }};
    f.frame.product = &product;
    // The desktop's tiles go out and rows come back. A second head's worker has no scanout of its own here and may still ask.
    const NGPImage tiles{0x0500000000000001ull, 4096, 256, 4096, 0, 64, 4096};
    f.frame.format = NGP_DECODE_BGRA;
    Fixture otherHead;
    for (unsigned i = 0; i < 3; ++i) {
        const NGPWait wait{500};
        NGPSource swap{};
        product.layout = tiles;
        std::promise<Result> offered;
        auto task = offered.get_future();
        std::thread worker([&] { offered.set_value(present(i == 1 ? &otherHead.mapping : &f.mapping, f.frame)); });
        CHECK(native_gop_handoff_call(NGP_METHOD_WAIT_SWAP, &f.owner, &wait, sizeof wait, &swap, sizeof swap) == kIOReturnSuccess);
        CHECK(swap.frame.format == NGP_DECODE_BGRA && swap.frame.address == 0x4000);
        CHECK(!std::memcmp(&swap.layout, &tiles, sizeof tiles));
        NGPProduced out{{swap.frame.sequence, 0, 0}, NGPImage{0, 0, 128, 2048, 0, 0, 0}, i == 2 ? 74u : 73u, 0};
        auto send = [&](Task *who) {
            return native_gop_handoff_call(NGP_METHOD_COMPLETE_SWAP, who, &out, sizeof out, nullptr, 0);
        };
        CHECK(send(&f.stranger) == kIOReturnNotFound);
        ++out.done.sequence;
        CHECK(send(&f.owner) == kIOReturnNotFound && !product.surface);
        --out.done.sequence;
        CHECK(send(&f.owner) == kIOReturnSuccess);
        CHECK(task.get() == (i == 2 ? Result::clientError : Result::gpu));
        worker.join();
        CHECK(send(&f.owner) == kIOReturnNotFound);
        CHECK(bool(product.surface) == (i != 2));
        if (i != 2) CHECK(!std::memcmp(&out.layout, &product.layout, sizeof out.layout));
        OSSafeReleaseNULL(product.surface);
    }
    // A copy into the scanout still belongs to the head that owns it.
    f.frame.product = nullptr;
    f.frame.format = NGP_BGRX8888;
    CHECK(present(&otherHead.mapping, f.frame) == Result::inactive);
    deactivate(&f.mapping);
    CHECK(f.source.pins == 0 && f.owner.refs == 1 && f.surface.refs == 1);
}

// XNU's read-only prepare rule at the presenter's kept maps: a prepare of kIODirectionOut marks the surface "prepared read only"
// until its last complete, so a kept map that takes it locks out every later prepare that may write (the direct lease and the fence
// lookup's kIODirectionNone) with an "IOMemoryDescriptor ... prepared read only" report. The presenter prepares with the memory's own
// direction (InOut) and falls back to kIODirectionOut only when that is refused; complete() names the direction prepare() took.
static void testPreparedDirection()
{
    {   // a descriptor that cannot be wired for writing: an own-direction prepare fails (no report while unwired), Out succeeds
        IOMemoryDescriptor md;
        md.writable = false;
        for (IODirection d : {kIODirectionNone, kIODirectionIn, kIODirectionInOut})
            CHECK(md.prepare(d) == kIOReturnNotWritable && md.refusals == 0 && md.pins == 0);
        CHECK(md.prepare(kIODirectionOut) == kIOReturnSuccess && md.readOnly && md.preparesOut == 1);
        // Held read-only: every prepare that may write is refused with the report; the read direction is accepted.
        for (IODirection d : {kIODirectionNone, kIODirectionIn, kIODirectionInOut}) {
            const unsigned refusals = md.refusals;
            CHECK(md.prepare(d) == kIOReturnNotWritable && md.refusals == refusals + 1);
        }
        CHECK(md.prepare(kIODirectionOut) == kIOReturnSuccess && md.preparesOut == 2 && md.refusals == 3);
        md.complete(kIODirectionOut);
        md.complete(kIODirectionOut);
        CHECK(md.pins == 0 && !md.readOnly && md.mismatches == 0 && md.completesOut == 2);
    }
    Fixture f;
    taskInCall = &f.owner;
    CHECK(activate(&f.mapping, {NGP_VERSION, NGP_BGRX8888, 32, 16, 128, 2048}, &f.repairs));
    f.connect();
    auto gpu = f.worker();
    const auto first = f.next();
    CHECK(f.source.pins == 1 && !f.source.readOnly && f.source.preparesOut == 0);
    CHECK(f.source.prepared[kIODirectionInOut] == 1);
    // Another holder's own-direction prepare succeeds without the "prepared read only" report the old kept Out prepare caused.
    CHECK(f.source.prepare(kIODirectionNone) == kIOReturnSuccess && f.source.refusals == 0 && f.source.pins == 2);
    f.source.complete(kIODirectionNone);
    CHECK(f.complete(&f.owner, first.sequence) == kIOReturnSuccess && gpu.get() == Result::gpu);
    deactivate(&f.mapping);
    CHECK(f.source.pins == 0 && f.source.mismatches == 0 && f.source.completesOut == 0 &&
          f.source.completed[kIODirectionInOut] == 1);

    // A read-only surface maps through the fallback: the kept map holds Out and completes the same direction on release.
    Fixture ro;
    IOMemoryDescriptor readOnly;
    readOnly.writable = false;
    ro.frame.memory = &readOnly;
    taskInCall = &ro.owner;
    CHECK(activate(&ro.mapping, {NGP_VERSION, NGP_BGRX8888, 32, 16, 128, 2048}, &ro.repairs));
    ro.connect();
    auto roGpu = ro.worker();
    const auto roSwap = ro.next();
    CHECK(readOnly.pins == 1 && readOnly.readOnly && readOnly.preparesOut == 1 && readOnly.refusals == 0);
    CHECK(ro.complete(&ro.owner, roSwap.sequence) == kIOReturnSuccess && roGpu.get() == Result::gpu);
    deactivate(&ro.mapping);
    CHECK(readOnly.pins == 0 && !readOnly.readOnly && readOnly.mismatches == 0 && readOnly.completesOut == 1);
}

int main()
{
    Fixture f;
    CHECK(native_kext_start(nullptr, nullptr) == KERN_SUCCESS && registeredOid);
    testHolds(f);
    testFailedHoldSweep(f);
    NGPMode mode{};
    taskInCall = &f.owner;
    CHECK(f.modeFor(&f.owner, mode) == kIOReturnNotReady && !native_gop_handoff_memory());
    CHECK(activate(&f.mapping, {NGP_VERSION, NGP_BGRX8888, 32, 16, 128, 2048}, &f.repairs));
    CHECK(f.mapping.refs == 2 && f.repairs.refs == 2);
    CHECK(!native_gop_handoff_memory());
    CHECK(f.worker().get() == Result::noClient && f.cpuCopies == 1 && f.retirements == 1);
    CHECK(native_gop_handoff_call(NGP_METHOD_MODE, &f.owner, nullptr, 1, &mode, sizeof(mode)) == kIOReturnBadArgument);
    CHECK(native_gop_handoff_call(1, &f.owner, nullptr, 0, nullptr, 0) == kIOReturnUnsupported);
    NGPDesktopTiles desktop{77, 9};
    const auto ask = [&](size_t in, size_t out) {
        return native_gop_handoff_call(NGP_METHOD_DESKTOP_TILES, &f.owner, &desktop, in, &desktop, out);
    };
    CHECK(ask(sizeof(desktop) - 1, sizeof(desktop)) == kIOReturnBadArgument && ask(sizeof(desktop), 4) == kIOReturnBadArgument);
    CHECK(ask(sizeof(desktop), sizeof(desktop)) == kIOReturnSuccess && !desktop.tiles);
    goptiles::desktop.want(true);
    desktop = {77, 9};
    CHECK(ask(sizeof(desktop), sizeof(desktop)) == kIOReturnSuccess && !desktop.tiles);
    desktop = {78, 0};
    CHECK(ask(sizeof(desktop), sizeof(desktop)) == kIOReturnSuccess && desktop.tiles == 1 && desktop.window_server == 78);

    f.connect();
    CHECK(f.owner.refs == 2 && f.modeFor(&f.stranger, mode) == kIOReturnExclusiveAccess);
    auto *targetMemory = native_gop_handoff_memory();
    CHECK(targetMemory == &f.scanout && f.scanout.refs == 3);
    targetMemory->release();
    taskInCall = &f.stranger;
    CHECK(!native_gop_handoff_memory());
    NGPSwap rejected{};
    CHECK(f.waitFor(&f.stranger, 0, rejected) == kIOReturnNotReady);

    // A boot-buffer flip and the family's retirement follow completion.
    auto gpu = f.worker(true);
    const auto first = f.next();
    CHECK(f.source.pins == 1 && f.source.maps == 1 && f.surface.refs == 2);
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnBusy);
    CHECK(f.complete(&f.stranger, first.sequence) == kIOReturnNotFound);
    CHECK(f.complete(&f.owner, first.sequence + 1) == kIOReturnNotFound);
    CHECK(f.latches == 0 && f.retirements == 1 && gpu.wait_for(0ms) == std::future_status::timeout);
    CHECK(f.complete(&f.owner, first.sequence) == kIOReturnSuccess);
    CHECK(gpu.get() == Result::gpu && f.latches == 1 && f.retirements == 2 && f.cpuCopies == 1);
    CHECK(f.complete(&f.owner, first.sequence) == kIOReturnNotFound);

    auto error = f.worker(true);
    const auto second = f.next();
    CHECK(second.sequence > first.sequence && second.reserved == first.reserved && f.source.maps == 1);
    CHECK(f.complete(&f.owner, second.sequence, 123) == kIOReturnSuccess);
    CHECK(error.get() == Result::clientError && f.cpuCopies == 2 && f.latches == 2 && f.retirements == 3);

    auto timeout = f.worker(true);
    const auto third = f.next();
    CHECK(timeout.wait_for(500ms) == std::future_status::ready);
    CHECK(timeout.get() == Result::timeout && f.cpuCopies == 3 && f.latches == 3 && f.retirements == 4);
    CHECK(f.worker().get() == Result::quarantined && f.cpuCopies == 4);
    CHECK(f.complete(&f.owner, third.sequence) == kIOReturnNotFound && f.repairs.interrupts == 1);
    CHECK(needsRepair(&f.mapping, false) && needsRepair(&f.mapping, true) && !needsRepair(&f.mapping, false));
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    CHECK(f.worker().get() == Result::timeout && f.cpuCopies == 5);

    // Map failures and mappings that finish after expiry both fall back.
    IOMemoryDescriptor fresh;
    f.frame.memory = &fresh;
    fresh.rejectMap = true;
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    auto failedMap = f.worker();
    CHECK(f.waitFor(&f.owner, 500, rejected) == kIOReturnNoMemory);
    CHECK(failedMap.get() == Result::mapError && fresh.pins == 0 && fresh.refs == 1);
    CHECK(f.worker().get() == Result::noClient);
    fresh.rejectMap = false;
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    auto slowMap = f.worker();
    fresh.beforeMap = [&] { slowMap.wait(); };
    CHECK(f.waitFor(&f.owner, 500, rejected) == kIOReturnTimeout);
    CHECK(slowMap.get() == Result::timeout && fresh.pins == 0 && fresh.refs == 1);
    fresh.beforeMap = {};

    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    auto closed = f.worker();
    const auto disconnected = f.next();
    native_gop_handoff_closed(&f.owner);
    CHECK(closed.get() == Result::disconnected && f.owner.refs == 1 && f.source.pins == 0 && fresh.pins == 0);
    CHECK(f.complete(&f.owner, disconnected.sequence) == kIOReturnNotFound);

    f.connect();
    f.frame.memory = nullptr;
    CHECK(f.worker().get() == Result::incompatible);
    f.frame.memory = &fresh;
    auto stopping = f.worker();
    const auto last = f.next();
    const auto retired = f.retirements.load();
    deactivate(&f.mapping);
    CHECK(stopping.get() == Result::stopped && f.retirements == retired && f.latches == 3);
    CHECK(f.complete(&f.owner, last.sequence) == kIOReturnNotFound && f.modeFor(&f.owner, mode) == kIOReturnNotReady);
    CHECK(f.mapping.refs == 1 && f.repairs.refs == 1 && f.surface.refs == 1 &&
          f.owner.refs == 1 && f.source.pins == 0 && fresh.pins == 0);

    CHECK(mappedBytes(49152, 16384, 128, 128, 16, PAGE_MASK) == 32768);
    CHECK(mappedBytes(2048, 0, 128, 128, 16, PAGE_MASK) == 2048);
    CHECK(!mappedBytes(49152, 4, 128, 128, 16, PAGE_MASK));
    CHECK(!mappedBytes(16384, 0, 1024, 1024, 17, PAGE_MASK));
    CHECK(!mappedBytes(16384, 0, 127, 128, 16, PAGE_MASK));

    sysctl_req report;
    CHECK(registeredOid->oid_handler(registeredOid, nullptr, 0, &report) == 0);
    for (const char *field : {"offered=8", "gpu_frames=1", "cpu_fallbacks=10", "no_client=2", "incompatible=1", "map_error=1",
                              "client_error=1", "cpu_timeout=3", "disconnected=1", "quarantined=1",
                              "timeouts=3", "late=1", "completions=2", "mean_ms=", "max_ms=", "p50_ms=",
                              "holds_taken=11", "holds_ended=2", "holds_refused=1", "holds_strays=3", "holds_dropped=8",
                              "holds_expired=0", "holds_out=0", "holds_late=0", "holds_cleared=0", "holds_abandoned=0", "holds_failed=1"})
        CHECK(report.value.find(field) != std::string::npos);
    Stats latency;
    for (uint64_t i = 1; i <= 257; ++i)
        latency.completed(i, i % 2 == 0);
    CHECK(latency.completions == 257 && latency.gpuFrames == 128 && latency.totalNs == 33153 &&
          latency.maxNs == 257 && latency.p50() == 129);
    testHoldIncidents(f);
    testProducts();
    testPreparedDirection();
    CHECK(native_kext_stop(nullptr, nullptr) == KERN_SUCCESS && !registeredOid);
    std::printf("GOP GPU presenter: %u checks passed\n", checks);
}
