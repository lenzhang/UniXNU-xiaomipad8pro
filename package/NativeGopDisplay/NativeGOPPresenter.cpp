// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from GopFramebuffer's NativeGOPPresenter.cpp. See NOTICE.
#ifdef GOP_GPU_PRESENTER_HOST
#include "tests/gop_gpu_presenter_host_shim.h"
#else
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/kmod.h>
#include <sys/sysctl.h>
#endif

#include "GopFrameTrace.h"
#include "NativeGOPPresenter.h"
#include "GopDesktopTiles.h"
#include "../PianoDpu/PianoDpuFlipClient.h"
#include "../include/PianoTemporary.h"

SYSCTL_DECL(_machdep);

goptiles::Desktop goptiles::desktop;

namespace gopgpu {
namespace {

IOLock *presenterLock;
IOMemoryMap *target;
IOInterruptEventSource *repairEvent;
NGPMode mode;
Handoff handoff;
Frame offeredFrame;
task_t client;
uint64_t session;
bool waiting;
bool repairPending;
Stats stats;
struct sysctl_oid statsOid;

// The client caches up to four GPU source imports. Keep six user mappings with
// stable IDs so it can reuse these imports without wiring the same pages again.
struct Kept {
    Frame frame;
    IOMemoryMap *map;
    uint64_t used;
    uint32_t id;
    bool prepared;
    IODirection direction;
};
Kept kept[6];
uint32_t nextId;
uint64_t useCount;

void releaseMapping(Kept &entry)
{
    OSSafeReleaseNULL(entry.map);
    if (entry.prepared)
        entry.frame.memory->complete(entry.direction);
    OSSafeReleaseNULL(entry.frame.memory);
    OSSafeReleaseNULL(entry.frame.surface);
}

// Only the references cross the lock boundary on disconnect. Entries
// enter the cache only after both prepare and mapping succeeded.
struct Detached {
    IOMemoryMap *map;
    IOMemoryDescriptor *memory;
    OSObject *surface;
    bool prepared;
    IODirection direction;

    void release() {
        OSSafeReleaseNULL(map);
        if (prepared && memory)
            memory->complete(direction);
        OSSafeReleaseNULL(memory);
        OSSafeReleaseNULL(surface);
    }
};

void dropClient(Detached (&old)[6])
{
    ++session;
    waiting = false;
    for (unsigned i = 0; i < 6; ++i) {
        old[i] = {kept[i].map, kept[i].frame.memory, kept[i].frame.surface, kept[i].prepared, kept[i].direction};
        kept[i] = {};
    }
    IOLockWakeup(presenterLock, &handoff, false);
}

void requestRepair()
{
    repairPending = true;
    if (repairEvent)
        repairEvent->interruptOccurred(nullptr, nullptr, 0);
}

void expire(uint64_t now)
{
    if (handoff.expire(now)) {
        ++stats.timeouts;
        IOLockWakeup(presenterLock, &handoff, false);
    }
}

struct StatsOutput {
    char text[3072];
    gophold::Incident recent[gophold::kRecentHolds];
};

// The display holds' counters and incidents get their own frame: readStats is at the stack limit.
__attribute__((noinline)) int appendHolds(char *out, size_t size, gophold::Incident (&recent)[gophold::kRecentHolds])
{
    unsigned held = 0;
    const gophold::Stats holds = gophold::snapshot(&held, &recent);
    int length = snprintf(out, size, " holds_taken=%llu holds_ended=%llu holds_refused=%llu holds_strays=%llu holds_dropped=%llu "
        "holds_expired=%llu holds_out=%u holds_late=%llu holds_cleared=%llu holds_abandoned=%llu holds_failed=%llu", holds.taken,
        holds.ended, holds.refused, holds.strays, holds.dropped, holds.expired, held, holds.late, holds.cleared, holds.abandoned,
        holds.failed);
    if (length < 0 || size_t(length) >= size)
        return -1;
    for (const auto &incident : recent) {
        if (incident.kind == gophold::Incident::Kind::empty)
            continue;
        const auto age = incident.checkedAt.absolute >= incident.takenAt.absolute
            ? incident.checkedAt.absolute - incident.takenAt.absolute : 0;
        // Ticket, swap ID, continuous take/submit/check, awake take/check/age/guard/end, kind.
        const int n = snprintf(out + length, size - length, " hold_check=%llu,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%s",
            incident.ticket, incident.swapID, incident.takenAt.continuous, incident.swapSubmittedAt,
            incident.checkedAt.continuous, incident.takenAt.absolute, incident.checkedAt.absolute,
            age, incident.guard, incident.endedAbsolute,
            incident.kind == gophold::Incident::Kind::expired ? "expired" : "stray");
        if (n < 0 || size_t(n) >= size - size_t(length))
            return -1;
        length += n;
    }
    return length;
}

int readStats(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    PianoTemporary<Stats> snapshotStorage;
    if(!snapshotStorage)return ENOMEM;
    auto &snapshot=snapshotStorage.get();
    IOLockLock(presenterLock);
    snapshot = stats;
    IOLockUnlock(presenterLock);
    uint64_t fallbacks = 0;
    for (unsigned i = kFirstFallback; i < kResultCount; ++i)
        fallbacks += snapshot.fallbacks[i];
    const auto count = [&](Result r) { return snapshot.fallbacks[unsigned(r)]; };
    const auto mean = snapshot.completions ? snapshot.totalNs / snapshot.completions : 0;
    const auto median = snapshot.p50();
    PianoTemporary<StatsOutput> output;
    if (!output)
        return ENOMEM;
    auto &buf = output.get().text;
    int length = snprintf(buf, sizeof(buf),
        "offered=%llu gpu_frames=%llu cpu_fallbacks=%llu no_client=%llu incompatible=%llu "
        "map_error=%llu client_error=%llu cpu_timeout=%llu disconnected=%llu quarantined=%llu "
        "timeouts=%llu late=%llu completions=%llu mean_ms=%llu.%03llu max_ms=%llu.%03llu p50_ms=%llu.%03llu",
        snapshot.offered, snapshot.gpuFrames, fallbacks, count(Result::noClient), count(Result::incompatible),
        count(Result::mapError), count(Result::clientError), count(Result::timeout), count(Result::disconnected),
        count(Result::quarantined), snapshot.timeouts, snapshot.late, snapshot.completions,
        mean / 1000000ull, mean / 1000ull % 1000ull, snapshot.maxNs / 1000000ull, snapshot.maxNs / 1000ull % 1000ull,
        median / 1000000ull, median / 1000ull % 1000ull);
    if (length < 0 || size_t(length) >= sizeof(buf))
        return EINVAL;
    const int holdsLength = appendHolds(buf + length, sizeof(buf) - size_t(length), output.get().recent);
    if (holdsLength < 0)
        return EINVAL;
    return SYSCTL_OUT(req, buf, size_t(length + holdsLength) + 1);
}

void registerStats()
{
    statsOid.oid_parent = &sysctl__machdep_children;
    statsOid.oid_number = OID_AUTO;
    statsOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    statsOid.oid_name = "native_gop_gpu_presenter";
    statsOid.oid_handler = readStats;
    statsOid.oid_fmt = "A";
    statsOid.oid_descr = "NativeGopDisplay scanout GPU hand-off counters, offer-to-COMPLETE latency and display holds";
    statsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&statsOid);
}

IOReturn getMode(task_t task, void *out)
{
    IOLockLock(presenterLock);
    const IOReturn result = !target ? kIOReturnNotReady : client && client != task ? kIOReturnExclusiveAccess : kIOReturnSuccess;
    if (result == kIOReturnSuccess) {
        if (!client) {
            task_reference(task);
            client = task;
        }
        memcpy(out, &mode, sizeof(mode));
    }
    IOLockUnlock(presenterLock);
    return result;
}

void deliver(Kept &entry, uint64_t sequence, NGPSource &source)
{
    handoff.pending->stage = Stage::delivered;
    entry.used = ++useCount;
    const auto &frame = entry.frame;
    source.layout = offeredFrame.product ? offeredFrame.product->layout : NGPImage{};
    source.frame = {sequence, entry.map->getVirtualAddress(), entry.map->getLength(), frame.stride,
             frame.width, frame.height, frame.format, entry.id};
}

__attribute__((noinline)) IOReturn waitSwap(task_t task, uint64_t timeoutMs, NGPSource &reply)
{
    uint64_t deadline;
    clock_interval_to_deadline(timeoutMs > kMaxWaitMs ? kMaxWaitMs : uint32_t(timeoutMs), kMillisecondScale, &deadline);
    IOLockLock(presenterLock);
    if (!target || client != task || handoff.stale) {
        IOLockUnlock(presenterLock);
        return kIOReturnNotReady;
    }
    if (waiting || (handoff.pending && handoff.pending->stage != Stage::offered)) {
        IOLockUnlock(presenterLock);
        return kIOReturnBusy;
    }
    const uint64_t generation = session;
    waiting = true;
    handoff.armed = true;
    wait_result_t woke = THREAD_AWAKENED;
    while (session == generation && !handoff.pending && woke == THREAD_AWAKENED)
        woke = IOLockSleepDeadline(presenterLock, &handoff, deadline, THREAD_ABORTSAFE);
    if (session != generation) {
        IOLockUnlock(presenterLock);
        return kIOReturnNotReady;
    }
    waiting = false;
    expire(mach_absolute_time());
    if (woke != THREAD_AWAKENED && woke != THREAD_TIMED_OUT) {
        handoff.armed = false;
        handoff.finish(Result::disconnected);
        IOLockWakeup(presenterLock, &handoff, false);
        IOLockUnlock(presenterLock);
        return kIOReturnAborted;
    }
    if (!handoff.pending) {
        IOLockUnlock(presenterLock);
        return kIOReturnTimeout;
    }

    const uint64_t sequence = handoff.pending->sequence;
    for (auto &entry : kept) {
        if (entry.map && entry.frame.memory == offeredFrame.memory && entry.frame.surface == offeredFrame.surface &&
            entry.frame.offset == offeredFrame.offset && entry.frame.bytes == offeredFrame.bytes) {
            entry.frame = offeredFrame;
            entry.frame.product = nullptr;
            deliver(entry, sequence, reply);
            IOLockUnlock(presenterLock);
            return kIOReturnSuccess;
        }
    }
    handoff.pending->stage = Stage::mapping;
    Kept entry = {};
    entry.frame = offeredFrame;
    entry.frame.product = nullptr;
    entry.frame.memory->retain();
    entry.frame.surface->retain();
    IOLockUnlock(presenterLock);

    // A kept map that prepared read-only (kIODirectionOut) marks the surface's descriptor "prepared read only" until it is evicted,
    // and every later prepare with the memory's own direction (kIODirectionNone: InOut; the direct lease and the fence lookup) is
    // refused with XNU's "IOMemoryDescriptor ... prepared read only" report. Prepare with the memory's own direction first, read-only
    // only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface); complete() names the direction prepare() took.
    const IODirection shared = entry.frame.memory->getDirection();
    const PianoPrepared how = pianoPrepareSurface([&](bool readOnly) {
        return entry.frame.memory->prepare(readOnly ? kIODirectionOut : shared) == kIOReturnSuccess;
    });
    entry.prepared = how != pianoPrepareNone;
    entry.direction = how == pianoPrepareReadOnly ? kIODirectionOut : shared;
    if (entry.prepared)
        entry.map = entry.frame.memory->createMappingInTask(task, 0, kIOMapAnywhere,
                                                            entry.frame.offset, entry.frame.bytes);
    const bool mapped = entry.map && entry.map->getVirtualAddress() && !(entry.map->getVirtualAddress() & PAGE_MASK) &&
                        entry.map->getLength() == entry.frame.bytes;

    IOLockLock(presenterLock);
    expire(mach_absolute_time());
    if (!handoff.matches(sequence, Stage::mapping)) {
        IOLockUnlock(presenterLock);
        releaseMapping(entry);
        return kIOReturnTimeout;
    }
    if (!mapped) {
        handoff.armed = false;
        handoff.finish(Result::mapError);
        IOLockWakeup(presenterLock, &handoff, false);
        IOLockUnlock(presenterLock);
        releaseMapping(entry);
        return kIOReturnNoMemory;
    }
    auto *victim = &kept[0];
    for (auto &slot : kept)
        if (!slot.map || (victim->map && slot.used < victim->used))
            victim = &slot;
    Kept evicted = *victim;
    if (++nextId == 0)
        ++nextId;
    entry.id = nextId;
    *victim = entry;
    deliver(*victim, sequence, reply);
    IOLockUnlock(presenterLock);
    releaseMapping(evicted);
    return kIOReturnSuccess;
}

IOReturn completeSwap(task_t task, const NGPComplete &complete, const NGPProduced *image)
{
    OSObject *surface = nullptr;
    if (image && !complete.status && image->surfaceID) {
        IOLockLock(presenterLock);
        auto lookup = task == client && handoff.matches(complete.sequence, Stage::delivered) && offeredFrame.product
                    ? offeredFrame.product->lookup : nullptr;
        IOLockUnlock(presenterLock);
        // Surface lookup can sleep. Do not carry the worker's pointer across it.
        if (lookup) surface = lookup(image->surfaceID);
    }
    IOLockLock(presenterLock);
    const auto now = mach_absolute_time();
    expire(now);
    if (task == client && complete.sequence && complete.sequence == handoff.stale) {
        ++stats.late;
        handoff.stale = 0;
        requestRepair();
    }
    if (task != client || !handoff.matches(complete.sequence, Stage::delivered)) {
        IOLockUnlock(presenterLock);
        OSSafeReleaseNULL(surface);
        return kIOReturnNotFound;
    }
    if (surface && offeredFrame.product) {
        offeredFrame.product->surface = surface;
        offeredFrame.product->layout = image->layout;
        surface = nullptr;
    }
    const bool success = !complete.status && (!offeredFrame.product || offeredFrame.product->surface);
    uint64_t ns;
    absolutetime_to_nanoseconds(now - handoff.pending->began, &ns);
    stats.completed(ns, success);
    handoff.finish(success ? Result::gpu : Result::clientError);
    IOLockWakeup(presenterLock, &handoff, false);
    IOLockUnlock(presenterLock);
    OSSafeReleaseNULL(surface);
    return kIOReturnSuccess;
}

} // namespace

bool activate(IOMemoryMap *scanout, const NGPMode &newMode, IOInterruptEventSource *event)
{
    if (!presenterLock || !scanout)
        return false;
    IOLockLock(presenterLock);
    const bool accepted = !target;
    if (accepted) {
        scanout->retain();
        if (event)
            event->retain();
        target = scanout;
        repairEvent = event;
        mode = newMode;
        repairPending = false;
    }
    IOLockUnlock(presenterLock);
    return accepted;
}

void deactivate(IOMemoryMap *scanout)
{
    if (!presenterLock || !scanout)
        return;
    Detached old[6];
    IOLockLock(presenterLock);
    if (target != scanout) {
        IOLockUnlock(presenterLock);
        return;
    }
    auto *event = repairEvent;
    const auto task = client;
    target = nullptr;
    repairEvent = nullptr;
    client = nullptr;
    repairPending = false;
    handoff.stop();
    dropClient(old);
    IOLockUnlock(presenterLock);
    for (auto &entry : old)
        entry.release();
    if (task)
        task_deallocate(task);
    OSSafeReleaseNULL(event);
    scanout->release();
}

Result present(IOMemoryMap *scanout, const Frame &frame)
{
    if (!presenterLock || !scanout)
        return Result::inactive;
    IOLockLock(presenterLock);
    // A decode writes no scanout: any head's worker may ask the one client for it.
    const bool ours = frame.product ? target != nullptr : target == scanout;
    if (!ours || !frame.memory || !handoff.armed || handoff.stale) {
        const Result result = !ours ? Result::inactive : handoff.stale ? Result::quarantined :
                              !handoff.armed ? Result::noClient : Result::incompatible;
        IOLockUnlock(presenterLock);
        return result;
    }
    uint64_t interval;
    nanoseconds_to_absolutetime(kOfferTimeoutMs * 1000000ull, &interval);
    const auto now = mach_absolute_time();
    Request request;
    if (!handoff.offer(request, now, now + interval)) {
        IOLockUnlock(presenterLock);
        return Result::noClient;
    }
    offeredFrame = frame; // the worker's retained job owns the IOSurface while this call runs
    frame.memory->retain();
    ++stats.offered;
    IOLockWakeup(presenterLock, &handoff, false);
    while (request.result == Result::pending) {
        IOLockSleepDeadline(presenterLock, &handoff, request.deadline, THREAD_UNINT);
        if (request.result == Result::pending)
            expire(mach_absolute_time());
    }
    IOLockUnlock(presenterLock);
    frame.memory->release();
    return request.result;
}

void countFallback(IOMemoryMap *scanout, Result reason)
{
    if (unsigned(reason) < kFirstFallback || !scanout)
        return;
    IOLockLock(presenterLock);
    if (target == scanout)
        ++stats.fallbacks[unsigned(reason)];
    IOLockUnlock(presenterLock);
}

bool needsRepair(IOMemoryMap *scanout, bool consume)
{
    if (!presenterLock || !scanout)
        return false;
    IOLockLock(presenterLock);
    const bool pending = target == scanout && repairPending;
    if (pending && consume)
        repairPending = false;
    IOLockUnlock(presenterLock);
    return pending;
}

} // namespace gopgpu

static_assert(gophold::kFailedEnd == NGP_HOLD_FAILED, "the hold table decodes the wire's failed end");

namespace gophold {
namespace {

IOLock *holdLock;
Table table;
DisplayQueue *queues;
uint64_t queueSerial;
bool swapWaits;   // a check answered wait since the last kick: the next end or drop fires the displays' sources

void kickLocked()
{
    if (!swapWaits)
        return;
    swapWaits = false;
    for (auto *queue = queues; queue; queue = queue->next)
        if (queue->kick)
            queue->kick->interruptOccurred(nullptr, nullptr, 0);
}

// Pin each head and its work loop before leaving holdLock. Acquiring the
// display gate under holdLock would invert the queue head's check() order.
void dropFailedSwaps(Failure failure, uint64_t through)
{
    while (through) {
        IOLockLock(holdLock);
        auto *queue = queues;
        while (queue && queue->serial > through)
            queue = queue->next;
        if (!queue) {
            IOLockUnlock(holdLock);
            break;
        }
        through = queue->serial - 1;
        auto *owner = queue->owner;
        auto *loop = queue->loop;
        struct Visit { Failure failure; DisplayQueue::Drop drop; } visit{failure, queue->drop};
        owner->retain();
        loop->retain();
        IOLockUnlock(holdLock);
        loop->runAction([](OSObject *target, void *arg, void *, void *, void *) -> IOReturn {
            auto &v = *static_cast<Visit *>(arg);
            v.drop(target, v.failure);
            return kIOReturnSuccess;
        }, owner, &visit);
        loop->release();
        owner->release();
    }
}

} // namespace

Verdict check(uint64_t submittedAt, Time now, uint64_t guard, uint32_t swapID)
{
    if (!holdLock)
        return Verdict::go;
    IOLockLock(holdLock);
    const Verdict verdict = table.check(submittedAt, now, guard, swapID);
    if (verdict == Verdict::wait)
        swapWaits = true;
    IOLockUnlock(holdLock);
    return verdict;
}

uint32_t newest()
{
    if (!holdLock)
        return 0;
    IOLockLock(holdLock);
    const uint64_t ticket = table.newest();
    IOLockUnlock(holdLock);
    return uint32_t(ticket);
}

Stats snapshot(unsigned *outstanding, Incident (*recent)[kRecentHolds])
{
    if (!holdLock) {
        if (outstanding)
            *outstanding = 0;
        if (recent)
            for (auto &incident : *recent)
                incident = {};
        return {};
    }
    IOLockLock(holdLock);
    const Stats copy = table.stats;
    if (outstanding)
        *outstanding = table.outstanding();
    if (recent)
        table.recent(*recent);
    IOLockUnlock(holdLock);
    return copy;
}

void registerQueue(DisplayQueue &queue, IOWorkLoop *loop, OSObject *owner, IOInterruptEventSource *kick,
                   DisplayQueue::Drop drop)
{
    if (!holdLock)
        return;
    IOLockLock(holdLock);
    queue = {queues, ++queueSerial, loop, owner, kick, drop};
    queues = &queue;
    IOLockUnlock(holdLock);
}

void unregisterQueue(DisplayQueue &queue)
{
    if (!holdLock)
        return;
    IOLockLock(holdLock);
    for (auto **slot = &queues; *slot; slot = &(*slot)->next)
        if (*slot == &queue) {
            *slot = queue.next;
            queue = {};
            break;
        }
    IOLockUnlock(holdLock);
}

// NGP_METHOD_HOLD: in ticket 0 takes a hold for task (out its ticket; NoResources when every slot is in use, and the caller waits for
// the scheduling as before); in a ticket ends task's own hold, or fails it with gophold::kFailedEnd set (out the same value; NotFound
// for anything else).
IOReturn call(task_t task, const void *in, size_t inSize, void *out, size_t outSize)
{
    if (!holdLock)
        return kIOReturnNotReady;
    if (!in || inSize != sizeof(NGPHold) || !out || outSize != sizeof(NGPHold))
        return kIOReturnBadArgument;
    NGPHold hold;
    memcpy(&hold, in, sizeof(hold));
    const bool taking = hold.ticket == 0;
    const bool failed = hold.ticket & kFailedEnd;
    IOLockLock(holdLock);
    if (taking) {
        hold.ticket = table.take(task, {mach_continuous_time(), mach_absolute_time()});
        if (hold.ticket)
            GOP_TRACE(true, kPianoTraceHoldTake, uint32_t(hold.ticket), table.outstanding(), 0);
    } else {
        if (failed)
            while (table.failure().until)
                IOLockSleep(holdLock, &table, THREAD_UNINT);
        if (!table.finish(task, hold.ticket, {mach_continuous_time(), mach_absolute_time()})) {
            hold.ticket = 0;
        } else {
            GOP_TRACE(true, kPianoTraceHoldEnd, uint32_t(hold.ticket & ~kFailedEnd), failed, uint32_t(table.oldest()));
            if (failed) {
                const auto window = table.failure();
                const auto through = queueSerial;
                IOLockUnlock(holdLock);
                dropFailedSwaps(window, through);
                IOLockLock(holdLock);
                table.finishFailure();
                IOLockWakeup(holdLock, &table, false);
            }
            kickLocked();
        }
    }
    IOLockUnlock(holdLock);
    if (!hold.ticket)
        return taking ? kIOReturnNoResources : kIOReturnNotFound;
    memcpy(out, &hold, sizeof(hold));
    return kIOReturnSuccess;
}

void dropTask(task_t task)
{
    if (!holdLock)
        return;
    IOLockLock(holdLock);
    const uint64_t newest = table.newest();
    if (table.drop(task)) {
        GOP_TRACE(true, kPianoTraceHoldEnd, uint32_t(newest), 2, uint32_t(table.oldest()));
        kickLocked();
    }
    IOLockUnlock(holdLock);
}

} // namespace gophold

extern "C" __attribute__((visibility("default"))) IOReturn
native_gop_handoff_call(uint32_t op, task_t task, const void *in, size_t inSize, void *out, size_t outSize)
{
    using namespace gopgpu;
    if (!presenterLock || !task)
        return kIOReturnNotReady;
    switch (op) {
    case NGP_METHOD_MODE:
        return !inSize && out && outSize == sizeof(NGPMode) ? getMode(task, out) : kIOReturnBadArgument;
    case NGP_METHOD_WAIT_SWAP: {
        if (!in || inSize < sizeof(NGPWait) || !out || outSize < sizeof(NGPSwap))
            return kIOReturnBadArgument;
        NGPWait wait;
        NGPSource swap{};
        memcpy(&wait, in, sizeof(wait));
        const auto status = waitSwap(task, wait.timeout_ms, swap);
        if (status == kIOReturnSuccess)
            memcpy(out, &swap, outSize >= sizeof(swap) ? sizeof(swap) : sizeof(swap.frame));
        return status;
    }
    case NGP_METHOD_COMPLETE_SWAP: {
        if (!in || inSize < sizeof(NGPComplete) || outSize)
            return kIOReturnBadArgument;
        NGPProduced image{};
        const bool extended = inSize >= sizeof(image);
        memcpy(&image, in, extended ? sizeof(image) : sizeof(image.done));
        return completeSwap(task, image.done, extended ? &image : nullptr);
    }
    case NGP_METHOD_HOLD:
        return gophold::call(task, in, inSize, out, outSize);
    case NGP_METHOD_DESKTOP_TILES: {
        NGPDesktopTiles asked;
        if (!in || inSize != sizeof(asked) || !out || outSize != sizeof(asked))
            return kIOReturnBadArgument;
        memcpy(&asked, in, sizeof(asked));
        asked.tiles = goptiles::desktop.connected(asked.window_server);
        memcpy(out, &asked, sizeof(asked));
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}

extern "C" __attribute__((visibility("default"))) IOMemoryDescriptor *native_gop_handoff_memory()
{
    using namespace gopgpu;
    if (!presenterLock)
        return nullptr;
    IOLockLock(presenterLock);
    auto *memory = target && client == current_task() ? target->getMemoryDescriptor() : nullptr;
    if (memory)
        memory->retain();
    IOLockUnlock(presenterLock);
    return memory;
}

extern "C" __attribute__((visibility("default"))) void native_gop_handoff_closed(task_t task)
{
    using namespace gopgpu;
    if (!presenterLock || !task)
        return;
    gophold::dropTask(task);   // a task without a connection to the GPU schedules nothing: its holds end
    Detached old[6];
    IOLockLock(presenterLock);
    if (client != task) {
        IOLockUnlock(presenterLock);
        return;
    }
    client = nullptr;
    const bool exposed = handoff.stale || (handoff.pending && handoff.pending->stage == Stage::delivered);
    handoff.disconnect();
    if (exposed)
        requestRepair();
    dropClient(old);
    IOLockUnlock(presenterLock);
    for (auto &entry : old)
        entry.release();
    task_deallocate(task);
}

extern "C" kern_return_t native_kext_start(kmod_info_t *, void *)
{
    using namespace gopgpu;
    presenterLock = IOLockAlloc();
    gophold::holdLock = IOLockAlloc();
    if (presenterLock)
        registerStats();
    return KERN_SUCCESS;
}

extern "C" kern_return_t native_kext_stop(kmod_info_t *, void *)
{
    using namespace gopgpu;
    if (presenterLock) {
        sysctl_unregister_oid(&statsOid);
        IOLockFree(presenterLock);
        presenterLock = nullptr;
    }
    if (gophold::holdLock) {
        IOLockFree(gophold::holdLock);
        gophold::holdLock = nullptr;
    }
    return KERN_SUCCESS;
}
