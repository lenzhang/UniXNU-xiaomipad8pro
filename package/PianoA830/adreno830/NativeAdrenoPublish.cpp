/* SPDX-License-Identifier: MIT */
/* The ABI shell (ARCHITECTURE 2.2, 3.3, 6): the IOKit surface of the running A830. At S9 the orchestrator hands this file the live
 * VM, submit object, ring, clock, timer and DeviceInfo; one IOService (NativeAdrenoGpuPublished, named "NativeAdrenoGpu") is
 * published, and the staged AGXAccelerator (NativeAdrenoAccelerator.cpp) routes its newUserClient here too. Each GPU connection
 * (the v4 plugin open type) mounts its own NativeAdrenoUserClient core in a place of its own (a "slot" in the log lines): own handles, own
 * queue range on the one ring, own window of the one GPU address space (place 0, the render server's, the largest one), own fault and
 * suspend counters. The places are as many as that address space has windows (NativeAdrenoPlaces.h), their registry grows with the
 * connections (NativeAdrenoPlaceRegistry.h). Closing a connection waits for its own jobs only, then unmaps and frees what it created.
 * Locks (M10, ARCHITECTURE 5.4): every connection has its own lock around its core; the submit object's Ring lock and the BO
 * pool's Memory lock (pooled BOs and imports; a BO outside the pool takes none) are the shell's IOLocks; the VM serialises itself;
 * g.lock guards the slot registry and the per-name rows. Fence waits
 * and the submit retry sleep with no lock held (ARCHITECTURE 4.13.3). This is not the Metal or Turnip ABI: it carries
 * NativeAdrenoABI.h unchanged. BO CPU mappings are physical-range views (non-cacheable unless the DeviceInfo is CachedCoherent)
 * matching the GPU's PTEs, or retained VM-object views for the optional unmapped user fallback. The connection class is named AGXDeviceUserClient on purpose: the original sandbox profiles of the
 * processes that use Metal allow IOServiceOpen for that user-client class name, and nothing else in this system can create one
 * (the Apple AGX kext is never loaded without an Apple GPU), so the name only decides whether the Adreno Metal plugin may open
 * its own driver. */
#ifdef ADRENO830_MACOS
#include "NativeAdrenoSurfaceClient.h"

/* GL drawable broker adapted from UniXNU/Adreno740 cecd849 (MIT, see ../NOTICE).
 * The surface and drawable connections share entries within one task. Only the
 * drawable's pair of IOSurfaceSendRight objects is retained by the broker. */
namespace {
enum : uint32_t {
    SurfaceOpen = 0,
    Surface2Open = 0x20,
    GetState = 2,
    SetShapeBacking = 6,
    SetIDMode = 7,
    SetScale = 8,
    SetShape = 9,
    Flush = 10,
    SurfaceControl = 16,
    SetShapeBackingAndLength = 17,
    BrokerQuery = 20,
    BrokerRegister = 21,
    BrokerUnregister = 22,
    GetIOSurfacePort = 0x14,
};

bool scalarCounts(const IOExternalMethodArguments &a, unsigned inputs, unsigned outputs)
{
    return a.scalarInputCount == inputs && (!inputs || a.scalarInput) &&
           a.scalarOutputCount == outputs && (!outputs || a.scalarOutput);
}

bool u32(uint64_t value)
{
    return value <= UINT32_MAX;
}

// Kernel mach_port_t is a pointer. These are userspace IPC names.
bool validPortName(mach_port_name_t name)
{
    return name != 0 && name != UINT32_MAX;
}

void dropBuffers(OSObject **buffers, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        if (buffers[i]) buffers[i]->release();
    }
}
}

IOLock *PianoGLSurfaceClient::lock_;
PianoGLSurfaceClient::Entry PianoGLSurfaceClient::surfaces_[maxSurfaces];
uint64_t PianoGLSurfaceClient::nextGeneration_ = 1;

void PianoGLSurfaceClient::prepareBroker()
{
    // Publication is one-time. Allocate even with the runtime switch off.
    if (!lock_) lock_ = IOLockAlloc();
}

PianoGLSurfaceClient::Entry *PianoGLSurfaceClient::findLocked(task_t task, uint32_t sid, bool create)
{
    Entry *available = nullptr;
    unsigned taskCount = 0;
    for (auto &entry : surfaces_) {
        if (entry.task == task) {
            if (entry.sid == sid) return &entry;
            ++taskCount;
        } else if (!entry.task && !available) {
            available = &entry;
        }
    }
    if (!create || !available || taskCount >= maxPerTask) return nullptr;
    available->task = task;
    available->sid = sid;
    return available;
}

void PianoGLSurfaceClient::retireIfUnused(Entry &entry)
{
    if (!entry.accelRefs && !entry.broker) entry = {};
}

void PianoGLSurfaceClient::clearRegistration(Entry &entry, OSObject **drop)
{
    drop[0] = entry.buffers[0];
    drop[1] = entry.buffers[1];
    entry.buffers[0] = entry.buffers[1] = nullptr;
    entry.broker = nullptr;
    entry.generation = entry.drawableMode = 0;
    retireIfUnused(entry);
}

bool PianoGLSurfaceClient::closeState()
{
    if (!task_) return false;
    OSObject *drop[maxPerTask * 2];
    unsigned count = 0;
    IOLockLock(lock_);
    const bool closing = !closed_;
    if (closing) {
        closed_ = true;
        if (sid_) {
            auto *entry = findLocked(task_, sid_);
            --entry->accelRefs;
            retireIfUnused(*entry);
            sid_ = 0;
        }
        for (auto &entry : surfaces_) {
            if (entry.broker != this) continue;
            clearRegistration(entry, drop + count);
            count += 2;
        }
    }
    IOLockUnlock(lock_);
    // Dropping a port object may run its finalizer. Never do that under the table lock.
    dropBuffers(drop, count);
    return closing;
}

IOReturn PianoGLSurfaceClient::setIDMode(IDMode id)
{
    IOLockLock(lock_);
    if (closed_) {
        IOLockUnlock(lock_);
        return kIOReturnNotOpen;
    }
    // Allocate the new binding before dropping the previous one. Exhaustion preserves it.
    auto *entry = findLocked(task_, id.sid, true);
    if (!entry) {
        IOLockUnlock(lock_);
        return kIOReturnNoResources;
    }
    const uint32_t previous = sid_;
    if (id.sid != previous) {
        if (previous) {
            auto *old = findLocked(task_, previous);
            --old->accelRefs;
            retireIfUnused(*old);
        }
        ++entry->accelRefs;
        sid_ = id.sid;
    }
    entry->flags = id.mode;
    IOLockUnlock(lock_);
    if (!previous) IOLog("PianoA830 GL surface: SetIDMode sid=%u mode=%#x\n", id.sid, id.mode);
    return kIOReturnSuccess;
}

IOReturn PianoGLSurfaceClient::setShape(const Bounds &bounds)
{
    IOLockLock(lock_);
    const uint32_t sid = sid_;
    if (closed_ || !sid) {
        const IOReturn status = closed_ ? kIOReturnNotOpen : kIOReturnNotReady;
        IOLockUnlock(lock_);
        return status;
    }
    if (bounds.w > 0 && bounds.h > 0) {
        auto *entry = findLocked(task_, sid);
        entry->width = uint32_t(bounds.w);
        entry->height = uint32_t(bounds.h);
    }
    const bool log = !shapeLogged_;
    shapeLogged_ = true;
    IOLockUnlock(lock_);
    if (log) IOLog("PianoA830 GL surface: SetShape sid=%u bounds=%d,%d,%d,%d\n",
                   sid, bounds.x, bounds.y, bounds.w, bounds.h);
    return kIOReturnSuccess;
}

IOReturn PianoGLSurfaceClient::control(uint32_t operation, uint32_t index, uint64_t &result)
{
    if (operation != GetIOSurfacePort) {
        result = 0;
        return kIOReturnSuccess;
    }
    if (index >= 2) return kIOReturnBadArgument;

    IOLockLock(lock_);
    const bool closed = closed_;
    const uint32_t sid = sid_;
    auto *entry = !closed && sid ? findLocked(task_, sid) : nullptr;
    OSObject *buffer = entry ? entry->buffers[index] : nullptr;
    if (buffer) buffer->retain();
    IOLockUnlock(lock_);
    if (closed) return kIOReturnNotOpen;
    if (!buffer) return kIOReturnNotFound;

    // The local retain covers a concurrent unregister or replacement during export.
    mach_port_name_t port = 0;
    const IOReturn status = copyPortNameForObjectInTask(task_, buffer, &port);
    buffer->release();
    if (status != kIOReturnSuccess) return status;
    if (!validPortName(port)) return kIOReturnError;
    result = port;

    IOLockLock(lock_);
    const bool log = !controlLogged_;
    controlLogged_ = true;
    IOLockUnlock(lock_);
    if (log) IOLog("PianoA830 GL surface: SurfaceControl op=0x14 sid=%u index=%u\n", sid, index);
    return kIOReturnSuccess;
}

IOReturn PianoGLSurfaceClient::query(uint32_t sid, uint64_t *output)
{
    IOLockLock(lock_);
    if (closed_) {
        IOLockUnlock(lock_);
        return kIOReturnNotOpen;
    }
    const auto *entry = findLocked(task_, sid);
    output[0] = entry != nullptr;
    output[1] = entry ? entry->width : 0;
    output[2] = entry ? entry->height : 0;
    output[3] = entry ? (entry->drawableMode ? entry->drawableMode : entry->flags) : 0;
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn PianoGLSurfaceClient::registerPorts(uint32_t sid, mach_port_name_t first, mach_port_name_t second,
                                            uint64_t mode, uint64_t &generation)
{
    const mach_port_name_t ports[] = {first, second};
    OSObject *buffers[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        if (copyObjectForPortNameInTask(task_, ports[i], &buffers[i]) != kIOReturnSuccess ||
            !buffers[i] || !buffers[i]->metaCast("IOSurfaceSendRight")) {
            dropBuffers(buffers, 2);
            return kIOReturnBadArgument;
        }
    }

    IOLockLock(lock_);
    auto *entry = closed_ ? nullptr : findLocked(task_, sid, true);
    if (!entry) {
        const IOReturn status = closed_ ? kIOReturnNotOpen : kIOReturnNoResources;
        IOLockUnlock(lock_);
        dropBuffers(buffers, 2);
        return status;
    }
    OSObject *old[] = {entry->buffers[0], entry->buffers[1]};
    entry->buffers[0] = buffers[0];
    entry->buffers[1] = buffers[1];
    entry->broker = this;
    entry->drawableMode = mode;
    generation = entry->generation = nextGeneration_++;
    if (!nextGeneration_) nextGeneration_ = 1;
    const bool log = !registerLogged_;
    registerLogged_ = true;
    IOLockUnlock(lock_);
    dropBuffers(old, 2);
    if (log) IOLog("PianoA830 GL surface: broker register sid=%u generation=%llu\n", sid,
                   static_cast<unsigned long long>(generation));
    return kIOReturnSuccess;
}

IOReturn PianoGLSurfaceClient::unregisterPorts(uint32_t sid, uint64_t generation)
{
    OSObject *drop[2]{};
    IOLockLock(lock_);
    if (closed_) {
        IOLockUnlock(lock_);
        return kIOReturnNotOpen;
    }
    auto *entry = findLocked(task_, sid);
    if (entry && entry->generation == generation) clearRegistration(*entry, drop);
    const bool log = drop[0] && !unregisterLogged_;
    unregisterLogged_ |= drop[0] != nullptr;
    IOLockUnlock(lock_);
    if (log) IOLog("PianoA830 GL surface: broker unregister sid=%u generation=%llu\n", sid,
                   static_cast<unsigned long long>(generation));
    dropBuffers(drop, 2);
    return kIOReturnSuccess;
}

IOReturn PianoGLSurfaceClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                              IOExternalMethodDispatch *, OSObject *, void *)
{
    if (current_task() != task_ || !task_) return kIOReturnNotPrivileged;
    IOLockLock(lock_);
    const bool closed = closed_;
    IOLockUnlock(lock_);
    if (closed || isInactive()) return kIOReturnNotOpen;

    switch (selector) {
    case GetState: case SetIDMode: case SetShapeBacking: case SetScale: case SetShape: case Flush:
    case SurfaceControl: case SetShapeBackingAndLength: case BrokerQuery: case BrokerRegister: case BrokerUnregister:
        break;
    default:
        noteUnsupported(selector);
        return kIOReturnUnsupported;
    }
    if (!a || a->asyncWakePort || a->asyncReferenceCount || a->structureInputDescriptor ||
        a->structureOutputSize || a->structureOutputDescriptor || a->structureOutputDescriptorSize ||
        a->structureVariableOutputData) return kIOReturnBadArgument;
    const uint64_t *input = a->scalarInput;
    uint64_t *output = a->scalarOutput;
    const unsigned size = a->structureInputSize;
    switch (selector) {
    case GetState:
        if (!scalarCounts(*a, 0, 1) || size) return kIOReturnBadArgument;
        output[0] = 1; // Idle bit.
        return kIOReturnSuccess;
    case SetIDMode: {
        IDMode id;
        if (scalarCounts(*a, 0, 0) && size == sizeof(id) && a->structureInput) {
            memcpy(&id, a->structureInput, sizeof(id));
        } else if (scalarCounts(*a, 2, 0) && !size && u32(input[0]) && u32(input[1])) {
            id = {uint32_t(input[0]), uint32_t(input[1])};
        } else {
            return kIOReturnBadArgument;
        }
        return id.sid ? setIDMode(id) : kIOReturnBadArgument;
    }
    case SetShapeBacking:
    case SetShape:
    case SetShapeBackingAndLength: {
        const unsigned count = selector == SetShape ? 2 : (selector == SetShapeBacking ? 4 : 5);
        if (!scalarCounts(*a, count, 0) || !u32(input[0]) || !u32(input[1]) ||
            (count >= 4 && !u32(input[3])) || (count == 5 && !u32(input[4])) ||
            !a->structureInput || size < sizeof(Region)) return kIOReturnBadArgument;
        Region region;
        memcpy(&region, a->structureInput, sizeof(region));
        const uint64_t expected = sizeof(Region) + uint64_t(region.rectCount) * sizeof(Bounds);
        if (size != expected || region.bounds.w < 0 || region.bounds.h < 0) return kIOReturnBadArgument;
        // Clipping rectangles and user backing addresses are not needed to publish dimensions.
        return setShape(region.bounds);
    }
    case SetScale:
        // IOAccelSurfaceScaling contains 12 bytes of geometry and 32 reserved bytes.
        return scalarCounts(*a, 1, 0) && u32(input[0]) && size == 44 && a->structureInput
            ? kIOReturnSuccess : kIOReturnBadArgument;
    case Flush:
        return scalarCounts(*a, 2, 0) && !size && u32(input[0]) && u32(input[1])
            ? kIOReturnSuccess : kIOReturnBadArgument;
    case SurfaceControl:
        if (!scalarCounts(*a, 2, 1) || size || !u32(input[0]) || !u32(input[1])) return kIOReturnBadArgument;
        return control(uint32_t(input[0]), uint32_t(input[1]), output[0]);
    case BrokerQuery:
        if (!scalarCounts(*a, 1, 4) || size || !u32(input[0])) return kIOReturnBadArgument;
        return query(uint32_t(input[0]), output);
    case BrokerRegister:
        if (!scalarCounts(*a, 4, 1) || size || !u32(input[0]) || !input[0] ||
            !u32(input[1]) || !validPortName(mach_port_name_t(input[1])) ||
            !u32(input[2]) || !validPortName(mach_port_name_t(input[2]))) return kIOReturnBadArgument;
        return registerPorts(uint32_t(input[0]), mach_port_name_t(input[1]), mach_port_name_t(input[2]), input[3], output[0]);
    case BrokerUnregister:
        if (!scalarCounts(*a, 2, 0) || size || !u32(input[0]) || !input[0] || !input[1]) return kIOReturnBadArgument;
        return unregisterPorts(uint32_t(input[0]), input[1]);
    default:
        return kIOReturnUnsupported;
    }
}

bool PianoGLSurfaceClient::handles(uint32_t type)
{
    return (type == SurfaceOpen || type == Surface2Open) &&
           __atomic_load_n(&nativeAdrenoSurfaceEnabled, __ATOMIC_RELAXED) == 1;
}

IOReturn PianoGLSurfaceClient::open(IOService *provider, task_t task, void *securityID, uint32_t type,
                                    OSDictionary *properties, IOUserClient **handler)
{
    if (!provider || !task || !handler) return kIOReturnBadArgument;
    if (!lock_) return kIOReturnNoResources;
    auto *client = new PianoGLSurfaceClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, securityID, type, properties) ||
        !client->setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue) ||
        !client->setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue) ||
        !client->attach(provider)) {
        client->release();
        return kIOReturnNoResources;
    }
    if (!client->start(provider)) {
        client->detach(provider);
        client->release();
        return kIOReturnNoResources;
    }
    task_reference(task);
    client->task_ = task;
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn PianoGLSurfaceClient::clientClose()
{
    if (closeState() && !isInactive()) terminate();
    return kIOReturnSuccess;
}

void PianoGLSurfaceClient::free()
{
    closeState();
    if (task_) task_deallocate(task_);
    IOUserClient::free();
}

void PianoGLSurfaceClient::noteUnsupported(uint32_t selector)
{
    // All IOAccel selectors, plus the entire low byte, have dedicated bits.
    // Reserve independent slots for probes outside that range. No per-call allocation.
    static uint32_t seen[8], extended[256];
    if (selector < 256) {
        uint32_t mask = 1u << (selector % 32);
        if (__atomic_fetch_or(&seen[selector / 32], mask, __ATOMIC_RELAXED) & mask) return;
    } else {
        bool first = false;
        for (auto &slot : extended) {
            uint32_t empty = 0;
            if (__atomic_compare_exchange_n(&slot, &empty, selector, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                first = true;
                break;
            }
            if (empty == selector) return;
        }
        if (!first) {
            static bool reported;
            if (!__atomic_exchange_n(&reported, true, __ATOMIC_RELAXED)) {
                char name[20]{};
                proc_selfname(name, sizeof(name));
                IOLog("PianoA830 GL surface: extended selector log full at selector=%u task=%s\n", selector, name);
            }
            return;
        }
    }
    char name[20]{};
    proc_selfname(name, sizeof(name));
    IOLog("PianoA830 GL surface: unsupported selector=%u task=%s\n", selector, name);
}

#endif // ADRENO830_MACOS

#ifndef ADRENO830_HOST_TEST // The host fixture builds the same GL methods above with IOKit doubles.
#ifdef ADRENO830_MACOS
#include "NativeAdrenoDisplayLease.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include "../../PianoDpu/DpuSmmu.h"
#include "../../NativeGopDisplay/NativeGOPWire.h"   /* NGPSurface */
#endif
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <string.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include <libkern/copyio.h>
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoPlaceRegistry.h"
#include "NativeAdrenoTableBudget.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoProgress.h"
#include <mach/vm_param.h>   /* max_mem: the table budget's share (W-091 review P1) */
#ifdef ADRENO830_MACOS
#include "NativeAdrenoMapLines.h"   /* UniXNU-piano */
#include "NativeAdrenoPagedLine.h"   /* UniXNU-piano: GPU-PAGED P1 */
#include "NativeAdrenoPoolBypass.h"   /* UniXNU-piano: GPU-PAGED P0b */
#include "NativeAdrenoPciIdentity.h"   /* UniXNU-piano: BR1 */
#include <libkern/c++/OSNumber.h>
#include <sys/proc.h>
#else
struct NativeAdrenoFailureSnapshot {};
struct NativeAdrenoSubmitRefusal {};
#endif
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoMeter.h"
#include "NativeAdrenoEntry.h"   /* UniXNU-piano (W-133): the entry's routing and counters */
#include "Adreno830Status.h"
#include "A830Clock.h"
#include "A830Fence.h"
#include "A830PowerState.h"
#include "A830Recovery.h"
#include "A830Regs.h"
#include "A830Smmu.h"
#ifdef ADRENO830_MACOS
#include "PianoGpuIdle.h"   /* UniXNU-piano: the mailbox server's pace (board/PianoGpuIdle.h) */
#include "PianoRam.h"   /* UniXNU-piano: the WP1 pressure KPI */
#include "PianoMem.h"   /* UniXNU-piano (k27 0139): the GPU's row of machdep.piano_mem */
#include "NativeAdrenoReclaim.h"   /* UniXNU-piano (WP5): the reclaim order, host-tested */
/* Client performance counters (Adreno830Start.cpp over A830Perfctr and A830Cp); without them the method is unsupported. */
extern "C" __attribute__((weak)) IOReturn adreno830_perfctr_call(uint64_t,const uint32_t *,const NativeAdrenoAbiPerfCounters *,
    NativeAdrenoAbiPerfCountersReply *reply)
{
    if(reply)memset(reply,0,sizeof *reply);
    return kIOReturnUnsupported;
}
extern "C" __attribute__((weak)) void adreno830_perfctr_release(uint64_t) {}
/* GPU compute hold (A830Dcvs.cpp over A830PowerState, A830ComputeHold.h); without the DCVS the method is unsupported. */
extern "C" __attribute__((weak)) IOReturn adreno830_compute_hold(uint64_t,uint32_t,uint32_t) {return kIOReturnUnsupported;}
extern "C" __attribute__((weak)) void adreno830_compute_hold_release(uint64_t) {}
extern "C" __attribute__((weak)) IOReturn adreno830_smmu_discard(uint64_t) {return kIOReturnUnsupported;}
#endif

extern "C" void proc_selfname(char *, int);
extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);
/* UniXNU-piano (macOS 27): the system's render server, the process that composes the display, is WindowServer on macOS and
 * backboardd on iPadOS (UniXNU Adreno740 7487f72, isRenderServer). It gets place 0, the mailbox page and the cache export. */
#ifdef ADRENO830_MACOS
static constexpr char kRenderServer[]="WindowServer";
#else
static constexpr char kRenderServer[]="backboardd";
#endif
static bool isRenderServer(const char *name,size_t size) {return !strncmp(name,kRenderServer,size);}
extern "C" int snprintf(char *,size_t,const char *,...) __attribute__((format(printf,3,4)));
/* The plugin's telemetry table (rows of text the Metal bridge keeps), sent as markers: 0xC000|row starts a row, 0x8000|(a<<7)|b appends two characters. */
extern "C" {char native_adreno_metal_rows[48][96];volatile uint32_t native_adreno_metal_rows_seq;}

extern "C" {
/* What the processes that reached this driver did, for the boot diagnostic page. Plain counters and short strings. */
struct NativeAdrenoMetalDiag {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];      /* process names of the latest connections, newest first */
    char reader[3][17];      /* process names that read a registry property of the accelerator, newest first */
    char name_reader[17];    /* latest process that read MetalPluginName specifically */
    char starter[3][17];     /* processes that sent plugin marker 1 (the plugin's initWithAcceleratorPort: started), newest first */
    char report[64];         /* the plugin's own result line (SetMetadata text), latest */
    char report2[64];        /* the plugin's Turnip-phase line (text starting "T " or "W "), latest */
    uint32_t grants;         /* opens granted to the render server by this driver in place of the sandbox verdict */
} native_adreno_metal_diag;
/* BO CPU views (clientMemoryForType for a BO token): [0] calls, [1] new descriptors, [2] served from the view cache, [3] refused (not a BO / out of
 * resources), [4] last refusal's IOReturn, [5] threads inside now. int-115 showed a backboardd thread in IOConnectMapMemory64 ~650 times a second. */
volatile uint32_t native_adreno_view_diag[6],native_adreno_view_kept;   /* kept: BoCpuUnmap calls that left the view for another lease */
/* The display hand-off as this driver forwards it: [0] WAIT_SWAP/WAIT_SWAP2 that returned a frame (offers), [1] COMPLETE_SWAP done,
 * [2] calls that failed (not counting a wait that timed out), [3] BAND calls, [4] the last failure's IOReturn. */
volatile uint32_t native_adreno_ngp_stats[5];
/* Fence waits as the callers see them: [0] waits, [1] us waited in total, [2] lock-free sleeps, [3] the longest wait in us,
 * [4] waits that ended as kIOReturnTimeout, [5] waits refused for a lost device. */
volatile uint64_t native_adreno_wait_outer[6];
/* Submissions: [0] retries in the kernel (ring full, caller idle), [1] Busy answers, [2] the sampled submission time (us, every 256th),
 * [3] the longest sampled, [4] samples, [5] refusals for a lost device. */
volatile uint64_t native_adreno_submit_outer[6];
/* Faults the shell delivered: [0] page faults attributed to a connection, [1] page faults no connection owns (kernel range, free or
 * no window), [2] global losses, [3] recoveries begun, [4] recoveries ended well, [5] the last unattributed FAR (low 32 bits),
 * [6] the last attributed slot, [7] the A830Reason of the loss. */
volatile uint32_t native_adreno_fault_stats[8];
}

/* The display hand-off (sheng-fb-gpu=0 disables it) reaches the plugin through this already admitted connection:
 * the original sandbox profiles admit this class but not the presenter's own service. Methods 0x7000 + the presenter's NGP_METHOD
 * numbers are forwarded unchanged, without any GPU lock (a wait sleeps); memory type NativeAdrenoScanoutType is the writable scanout.
 * Nothing here touches the GPU. Weak defaults for boards without the presenter (the statically linked kernel refuses undefined weak
 * references, so they are definitions). */
extern "C" __attribute__((weak)) IOReturn native_gop_handoff_call(uint32_t,task_t,const void *,size_t,void *,size_t)
{
    return kIOReturnUnsupported;
}
extern "C" __attribute__((weak)) IOMemoryDescriptor *native_gop_handoff_memory(void)
{
    return nullptr;
}
/* The connection through which task called the hand-off methods closed (the task died or closed it): the presenter treats it as its own
 * user client's stop, abandoning a frame it delivered to that task and dropping its mappings in that task. Without this, a render server
 * that died between WAIT_SWAP and COMPLETE_SWAP left the frame delivered for good: the presenter refused every later offer (the display
 * copied each frame with the CPU) and kept the dead task and its mappings referenced. A weak no-op until the presenter defines it. */
extern "C" __attribute__((weak)) void native_gop_handoff_closed(task_t)
{
}
/* Keep the arm64e call sites tied to the three KC fixups for this interface. */
static const volatile struct {
    decltype(&native_gop_handoff_call) call;
    decltype(&native_gop_handoff_memory) memory;
    decltype(&native_gop_handoff_closed) closed;
} gDisplayHandoff={native_gop_handoff_call,native_gop_handoff_memory,native_gop_handoff_closed};
/* Export (int-147): method NativeAdrenoExportMethod hands one in-order piece of a blob to the board's UFS log, which writes the newest
 * complete blob to its export area. The render server sends its pipeline caches this way. Input: {generation, total, offset, bytes}
 * then the bytes. No GPU state is touched; any connection of the render server may send it. */
extern "C" __attribute__((weak)) int boot_log_export_put(uint32_t,uint32_t,uint32_t,const void *,uint32_t)
{
    return -1;
}
/* DCVS (A830Dcvs.cpp, ARCHITECTURE 4.16): one call per accepted submission, lock-free (the wake boost and the idle detection). A weak
 * empty default keeps the shell linkable without the governor; A830Dcvs.cpp's definition replaces it. */
extern "C" __attribute__((weak)) void adreno830_dcvs_submit(void) {}
enum : uint32_t {NativeAdrenoExportMethod=0x7100,NativeAdrenoExportMaxPiece=3968,NativeAdrenoMarkerDoorbell=0x7db0};
extern "C" {volatile uint32_t native_adreno_export_stats[4];}   /* [0] pieces taken, [1] refused, [2] last generation, [3] its total bytes */
/* machdep.piano_adreno_submit_entry (NativeAdrenoEntry.h, W-133): the Submit entry's arrivals and its refusals by site since boot. Relaxed
 * atomics: the in-band path takes no lock and allocates nothing for them. */
static uint64_t native_adreno_submit_entry[NativeAdrenoEntryCounters];
static inline void noteSubmitEntry(NativeAdrenoEntryCounter which) {NativeAdrenoEntryNote(native_adreno_submit_entry,which);}
static inline void noteSubmitEntryBytes(uint64_t bytes) {NativeAdrenoEntryNoteBytes(native_adreno_submit_entry,bytes);}
extern "C" void native_adreno_submit_entry_stats(NativeAdrenoSubmitEntryInfo *out)
{
    for(unsigned i=0;i<NativeAdrenoEntryCounters;++i)out->counters[i]=__atomic_load_n(&native_adreno_submit_entry[i],__ATOMIC_RELAXED);
}
#ifdef ADRENO830_MACOS
static uint64_t native_adreno_failure_sequence;   /* one correlation sequence for all capacity methods */
static uint32_t native_adreno_va_due;   /* UniXNU-piano: a BoMap was refused, the address-space lines at the next tick */
#endif
/* Hand-off method numbers of NativeGOPWire.h (NGP_METHOD_*), as offsets from NativeAdrenoHandoffBase. */
enum : uint32_t {HandoffMode=0,HandoffWaitSwap=2,HandoffCompleteSwap=3,HandoffBand=4,HandoffWaitSwap2=5,HandoffSurfaceShown=7,HandoffDesktopTiles=8};

/* Mailbox: a last-resort command channel for a sandbox that admits no external-method selector at all. It is one shared page (memory
 * type NativeAdrenoMailboxType through IOConnectMapMemory64, which the selector filter does not cover) served by a kernel thread for the
 * render server's connection. The thread sleeps until that connection exists AND has mapped the page (event driven: no resident
 * 1 kHz poll, ARCHITECTURE 5.4), then polls the page every millisecond while it is used and every 16 ms after a second without a
 * request; the open marker 0x4147_7DB0 rings it at once. Layout (little endian dwords): +0 magic, +4 request seq, +8 response seq,
 * +12 method, +16 status, +20 input bytes, +24 output bytes, input at +0x40 (max 0x700), output at +0x800 (max 0x700). */
enum : uint32_t {NativeAdrenoMailboxType=0xC0DE,NativeAdrenoMailboxMagic=0x4d41494c /* 'MAIL' */};

class AGXDeviceUserClient;
namespace {
/* UniXNU-piano (2026-12-23, W-091 review P1): what this driver wires for its own bookkeeping of connections (NativeAdrenoTableBudget.h):
 * a share of max_mem, from publishMetal on. Every connection's fixed objects (mount), its object table and handle index (the core), its
 * CPU view table, and the registry of places with the per-place and per-name tables are charged before they are allocated. */
NativeAdrenoTableBudget gTables;
/* What the clients' buffers and imports hold wired. */
NativeAdrenoGpuBudget gMemory;
/* An IOLock (lck_mtx_t, 16 bytes in its zone; inferred): charged at most this. */
enum : uint64_t {NativeAdrenoLockBytes=64};
/* A closed connection can keep its core as an orphan while recovery stops its GPU jobs or a VM operation is unavailable. */
struct CoreBox {
    NativeAdrenoUserClient core;
    NativeAdrenoPinTable pin_table;
    bool preparing_pins=false;
    NativeAdrenoStatus status;
    char name[20];   /* the process that opened it (kept for an orphan: the MEM row names who holds the memory) */
    /* The connection's fixed objects as charged to gTables (mount: its user client, this box, its lock), given back with the box: an
     * orphan keeps the charge as long as it keeps its memory. Its core gives back its tables itself (close). */
    uint64_t charged=0;
    NativeAdrenoProgressPage progress;
    ~CoreBox() {if(charged)gTables.give(charged);}
#ifdef ADRENO830_MACOS
    unsigned slot=NativeAdrenoNoPlace,connection=0;
    int pid=0;
    NativeAdrenoResidencyRecord residency() const
    {
        NativeAdrenoResidencyRecord record{};
        strlcpy(record.name,name,sizeof record.name);
        record.connection=connection;record.pid=pid;record.usage=core.residencyUsage();
        return record;
    }
#endif
};
/* What a place keeps across its connections. */
struct PlaceRecord {
#ifdef ADRENO830_MACOS
    NativeAdrenoResidencyRecord last_closed;      /* kept until the next close in this place */
    NativeAdrenoFailureRecord first_refusals[3];  /* its first capacity refusal by method: BoAlloc, BoImport, BoMap */
#endif
};
typedef NativeAdrenoPlaceRegistry<AGXDeviceUserClient,CoreBox,PlaceRecord> Places;
struct Published {
    bool published=false;
    NativeAdrenoVm *vm=nullptr;
    NativeAdrenoSubmit *submit=nullptr;
    A830Rings *rings=nullptr;
    NativeAdrenoRingClock clock{};
    const A830GpuClock *gpu_clock=nullptr;
    const NativeAdrenoAbiDeviceInfo *info=nullptr;
    IOLock *lock=nullptr;          /* the places, the mailbox owner and the recovery event */
    IOLock *ring_lock=nullptr;     /* NativeAdrenoSubmitLockRing */
    IOLock *retire_lock=nullptr;
    IOLock *memory_lock=nullptr;   /* NativeAdrenoSubmitLockMemory */
    IOService *service=nullptr;
    Places places;
    AGXDeviceUserClient *kernel_client=nullptr;
    CoreBox *kernel_orphan=nullptr;
    uint32_t input_bits=0,output_bits=0;
    uint32_t opened=0,closed=0;
    NativeAdrenoRecoveryGate gate;
    unsigned client_exits=0; /* teardown recovery requests holding open admission, under g.lock */
#ifdef ADRENO830_MACOS
    IOLock *handoff_lock=nullptr;  // serialize MODE and close without holding the submit lock over presenter teardown
    // Recovery telemetry. Copy identities under the registry lock while their CoreBox is alive.
    uint64_t recoveryStartUs=0,logWindowUs=0;
    uint32_t eventSequence=0,windowLines=0,eventReplayed=0,eventRerun=0;
    int culpritPid=0;
    char culpritName[20]{},lastRecovery[224]{};
    pianodisplay::Epoch displayEpoch;
    pianodisplay::ProducerEpoch displayProducer;
#endif
    NativeAdrenoSlotLog slot_log{};   /* the slot refusal line's rate limit */
    char slot_line[NativeAdrenoSlotLineBytes]{};   /* that line: too long for a stack; under g.lock */
    bool past_4g_noted=false;  /* notePast4G wrote its line */
} g;
IOBufferMemoryDescriptor *gFencePage=nullptr;   /* NativeAdrenoAbiFencePage, for the boot; every client maps it read-only */
IOBufferMemoryDescriptor *gMailbox=nullptr;
volatile uint32_t *gMailboxWords=nullptr;
bool gPollerStarted=false,gMailboxMapped=false;
uint32_t gMailboxDoorbell;   /* event only */
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-12, docs/power.md "Idle wakeups by driver"): the server's pace (board/PianoGpuIdle.h). The doorbell's rings
 * are counted (a request found after one is a rung request: the doorbell is trusted once they are the rule), the display's state comes
 * from the board (native_adreno_mailbox_display, NativeGopDisplay's piano-display-power). */
pianogpu::MailboxPace gMailboxPace;
volatile uint32_t gMailboxRings=0,gMailboxDark=0;
#endif
/* The render server's connection serves the mailbox; it is retained while set (under g.lock), so the poller never runs on a freed object. */
AGXDeviceUserClient *gMailboxOwner=nullptr;

uint64_t nowUs()
{
    uint64_t nanoseconds=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&nanoseconds);
    return nanoseconds/1000;
}
/* One line when the table budget refuses (W-091 review P1), then at most one every 10 s; the count of refusals is in each. Any thread,
 * under any of the driver's locks (the event ring has its own). */
void noteTableRefusal(uint64_t bytes,uint64_t used,uint64_t limit)
{
    static uint64_t next_us;
    const uint64_t now=nowUs();
    uint64_t due=__atomic_load_n(&next_us,__ATOMIC_RELAXED);
    if((due && now<due) || !__atomic_compare_exchange_n(&next_us,&due,now+10000000,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))return;
    char name[20]={},line[160];
    proc_selfname(name,sizeof name);
    snprintf(line,sizeof line,"tables: %s[%d] refused %llu bytes: %llu of %llu KiB in use, %llu refusals",name,proc_selfpid(),
             (unsigned long long)bytes,(unsigned long long)(used>>10),(unsigned long long)(limit>>10),
             (unsigned long long)gTables.refusals());
    boot_progress_gpu_event(line);
}
bool lost() {return g.gate.deviceLost();}
/* The clients' fence page follows the gate: call it after either word of the gate changes. */
void syncFencePageState()
{
    if(A830Fence *fence=A830Fence::instance())fence->syncFencePage();
}
// A report stays pending until the worker closes the shell gate. Read in handoff order.
bool recovering() {return adreno830_recovery_report_pending() || g.gate.closed();}
void reviveLost()
{
    if(lost())(void)adreno830_recovery_client_exit();
}
bool deviceReady()
{
    /* A loss may not have stopped DMA: its NotResponding is not
     * permission for userland to unmap the lost jobs. A live client's first
     * mapping after that loss takes the same one-shot revive as a client exit.
     * The revive resets the GPU and publishes the discarded fences before
     * native_adreno_recovery_end opens this gate, so only then may Direct retire
     * those jobs and reuse their backing. A failed revive leaves the gate lost. */
    reviveLost();
    return !lost();
}
/* The VM's way to the SMMU's registers (NativeAdrenoVmPower). */
bool vmAccessBegin()
{
    A830PowerState *power=adreno830_power_state();
    return !g.gate.closed() && !lost() && (!power || power->accessBegin(false));
}
void vmAccessEnd()
{
    if(A830PowerState *power=adreno830_power_state())power->accessEnd(false);
}
/* The last job is over and the next one's acquire() has not returned. Falling asleep and a reset are neither: the caller tries again. */
bool vmAsleep()
{
    const A830PowerState *power=adreno830_power_state();
    const A830PowerPhase phase=power?power->phase():A830PowerActive;
    return phase==A830PowerSlumber || phase==A830PowerWaking;
}
/* The page the SMMU drops writes to (NativeAdrenoVmPower::discard). */
IOReturn vmDiscard(uint64_t physical)
{
#ifdef ADRENO830_MACOS
    return g.gate.closed() || lost()?kIOReturnBusy:adreno830_smmu_discard(physical);
#else
    (void)physical;return kIOReturnUnsupported;
#endif
}
/* IOLockLock for the locks the calls queue on: the call meter sees who waited for which (NativeAdrenoMeter.h). */
void lockMetered(IOLock *lock,unsigned which)
{
    NativeAdrenoMeterLock(which,nowUs,[&] {return IOLockTryLock(lock)!=0;},[&] {IOLockLock(lock);});
}
void lockHook(void *,NativeAdrenoSubmitLock which)
{
    if(which==NativeAdrenoSubmitLockRing)lockMetered(g.ring_lock,Adreno830WaitRing);
    else if(which==NativeAdrenoSubmitLockMemory)lockMetered(g.memory_lock,Adreno830WaitMemory);
    else IOLockLock(g.retire_lock);
}
void unlockHook(void *,NativeAdrenoSubmitLock which)
{
    if(which==NativeAdrenoSubmitLockRing)IOLockUnlock(g.ring_lock);
    else if(which==NativeAdrenoSubmitLockMemory)IOLockUnlock(g.memory_lock);
    else IOLockUnlock(g.retire_lock);
}
/* From a submission, or from what let earlier ones go: the end of another job, a recovery. */
void placedHook(void *)
{
    adreno830_status_add64(&adreno830_status.submits,1);
    adreno830_dcvs_submit();
}
void shiftName(char names[3][17]) {
    memcpy(names[2], names[1], 17);
    memcpy(names[1], names[0], 17);
    proc_selfname(names[0], 17);
}
/* The box of place s (a live connection's or an orphan's), under g.lock. */
CoreBox *slotBox(unsigned s);
}
#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the session's GPU events (NativeAdrenoPublish.h: NativeAdrenoEventNote's first-then-every-decade rule),
 * printed by the board as "PianoA830: gpu <text>" (boot_progress_gpu_event) whatever the trace and status settings are. The event table
 * has its own lock: a call's note comes from any thread with no other lock of the shell held. */
extern "C" int proc_selfpid(void);
namespace {
NativeAdrenoEventTable gEvents;
IOLock *gEventLock=nullptr;   /* allocated with the shell's locks (native_adreno_publish) */
enum : uint32_t {EventCall=1,EventOpen=2,EventFault=3,EventEntry=4};
uint32_t noteEvent(const char *name,uint32_t kind,uint32_t status,int32_t pid=0)
{
    if(!gEventLock)return 0;
    IOLockLock(gEventLock);
    const uint32_t count=NativeAdrenoEventNote(&gEvents,name,kind,status,pid);
    IOLockUnlock(gEventLock);
    return count;
}
/* ", <n> times" after the first, and the IOReturn's name in brackets when it has one. */
void eventTail(char *out,size_t size,IOReturn status,uint32_t count)
{
    const char *code=NativeAdrenoReturnName(status);
    if(count>1)snprintf(out,size,"%s%s%s, %u times",code?" (":"",code?code:"",code?")":"",count);
    else snprintf(out,size,"%s%s%s",code?" (":"",code?code:"",code?")":"");
}
}
#endif
void nativeAdrenoMailboxPoller(void *,wait_result_t);
/* A SubmitJob record that came out of line: bytes [offset, offset + its size) of the prepared structure input descriptor. */
struct NativeAdrenoOutOfLineRecord {
    IOMemoryDescriptor *descriptor;
    uint64_t offset;
};
/* record: an out-of-line SubmitJob record (input is then null), else null. */
static IOReturn runCore(AGXDeviceUserClient *,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot=nullptr,NativeAdrenoSubmitRefusal *refusal=nullptr,const NativeAdrenoOutOfLineRecord *record=nullptr);

/* The two sandbox gates IOServiceOpen applies after newUserClient (XNU IOUserClient.cpp is_io_service_open_extended): the MACF open check on
 * the client object and the sandbox's filter resolver. They are run here for the caller too, only to record which one refuses it. */
extern "C" int mac_iokit_check_open(void *cred,void *client,unsigned type);
extern "C" void *kauth_cred_get(void);
#ifdef ADRENO830_MACOS
extern "C" uid_t kauth_getuid(void);
#endif
extern const struct io_filter_callbacks *gIOUCFilterCallbacks;

extern "C" {
/* One entry per IOServiceOpen of the accelerator (not markers): who, which type, what the two sandbox gates said. */
struct NativeAdrenoOpenRecord {char name[20]; uint32_t type, macf, res, attach, foreign;};
struct NativeAdrenoOpenRecord native_adreno_open_log[8];
volatile uint32_t native_adreno_open_log_count;
/* One row per process name that opened the plugin type (NativeAdrenoClientRecord, NativeAdrenoPublish.h: the listed clients, the poster
 * extensions among them, the apps, and adrenoprobed): opens granted, refused (sandbox, cap, no free slot or a lost device),
 * closes, the place of its live connection, the highest GPU address its mappings reached (MiB), its last refusal, the GPU hangs its jobs
 * caused, and its open streak: the opens counted against sheng-gpu-metal-opens since the name's last healthy
 * connection (one that lived NativeAdrenoHealthyUs). The cap is there for a crash loop (a plugin that kills its host on every launch);
 * counted over the whole boot it also locked out a healthy process for good once it had restarted often enough (Turnip opens twice per
 * process: twenty render-server or WidgetRenderer launches), and the process then rendered on the CPU. Once all rows are used, a new name
 * takes the row of one with no live connection and no hang (NativeAdrenoClientRecordFor); with none of those, mount() adds rows, so every
 * live name has one and its hangs are counted. Under g.lock. */
static NativeAdrenoBlocks<NativeAdrenoClientRecord,64> native_adreno_client_log;
/* The last text line (the plugin's failure reason) each process other than the render server streamed: process name and a 64-byte line,
 * first thirty-two names. */
struct NativeAdrenoClientText {char name[20]; char text[64];};
struct NativeAdrenoClientText native_adreno_client_text[32];
/* Why the latest mount of a connection failed: [0] 1 every place taken, 2 the core's open, 3 the window scope, 4 no memory, 5 the table
 * budget (gTables) spent; [1] its IOReturn;
 * [2] the place; [3] failures so far. */
volatile uint32_t native_adreno_mount_fail[4];
/* Processes that read MetalPluginName (the Metal discovery), first sixty-four names, with counts. */
struct NativeAdrenoAskerRecord {char name[20]; uint32_t reads;};
struct NativeAdrenoAskerRecord native_adreno_metal_askers[64];
/* GPU hangs by the job a recovery gave up (native_adreno_recovery_plan): [0] to a client other than the render server,
 * [1] to the render server or the kernel client, [2] with no job where the GPU stood, [3] the last culprit's slot, [4] recoveries whose cause
 * charges nobody (a GMU, HFI, fenced-write, slumber, wake or self-test fault). */
volatile uint32_t native_adreno_hang_culprits[5];
/* CB0 page faults by how the jobs in flight compared with the FAR window (NativeAdrenoFaultVerdictFor; the window's connection is the
 * one charged in every case): [0] alike, [1] apart (one other connection alone in flight, or FAR in no window), [2] undecided (nothing
 * or several connections in flight, or no history), [3] found by the poll (no fences at the fault). */
volatile uint32_t native_adreno_fault_attribution[NativeAdrenoFaultVerdicts];
}
/* Every place is a submit range of its own: its queues are [place * NativeAdrenoAbiMaxQueues, + NativeAdrenoAbiMaxQueues). */
static_assert(uint32_t(NativeAdrenoSubmitRangeQueues)==uint32_t(NativeAdrenoAbiMaxQueues),"one submit range per place");
#ifdef ADRENO830_MACOS
static_assert(NativeAdrenoPlaceMap(UINT64_C(1)<<48).count()<=NativeAdrenoSubmitRangeLimit,"every place of the largest aperture is a submit range");
#endif

class NativeAdrenoGpuPublished : public IOService {
    OSDeclareDefaultStructors(NativeAdrenoGpuPublished)
public:
    IOReturn newUserClient(task_t owningTask,void *securityID,UInt32 type,
        OSDictionary *properties,IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished,IOService)
OSDefineMetaClassAndStructors(NativeAdrenoReadOnlyPages,IOBufferMemoryDescriptor)

#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-12-23, W-097): the class name SafeEjectGPU's apps_under_service (27.3 shared cache) takes for a submitting
 * child of the accelerator, Activity Monitor's per-process GPU columns (NativeAdrenoUsage.h). The name of IOAcceleratorFamily2's
 * submitter: neither that kext nor any class of the name is in the 27.3 kernel collection, so nothing collides. A name only: no
 * member, no override; AGXDeviceUserClient keeps its own name for the sandbox profiles. */
class IOAccelSubmitter2 : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelSubmitter2)
};
OSDefineMetaClassAndStructors(IOAccelSubmitter2,IOUserClient)
typedef IOAccelSubmitter2 AGXDeviceUserClientSuper;
#else
typedef IOUserClient AGXDeviceUserClientSuper;
#endif

class AGXDeviceUserClient : public AGXDeviceUserClientSuper {
    OSDeclareDefaultStructors(AGXDeviceUserClient)
    bool live_=false;
    bool handoffOnly_=false;
    bool kernel_=false;
    uint32_t closing_=0;
#ifdef ADRENO830_MACOS
    bool displayProducer_=false;  /* under g.lock once mounted */
#endif
    CoreBox *box_=nullptr;   /* own core and counters; deleted in free() or handed off to the orphan slot by closeCore() */
    IOLock *lock_=nullptr;   /* this connection's own lock (M10): the core, its views and live_ */
    unsigned active_submits_=0;   /* admitted Submit wrappers, including retries outside lock_ */
    unsigned slot_=NativeAdrenoNoPlace;
    uint64_t frame_row_=NativeAdrenoFrameOther;   /* who the process is in the frame ledger, from mount() to closeCore() */
    char name_[20]{};
    uint64_t opened_us_=0;   /* when mount() succeeded: a connection that lived NativeAdrenoHealthyUs ends its name's open streak */
#ifdef ADRENO830_MACOS
    uint64_t last_activity_us_=0;
#endif
    task_t handoffTask_=nullptr;   /* referenced: the task that called the hand-off methods through this connection (first call) */
    task_t ownerTask_=nullptr;     /* referenced: the task that opened this connection (initWithTask); memory policy A1 charges its client BOs to it */
    /* Calls by class since the boot (relaxed, every call), and what native_adreno_client_tick took of them. In the object, not the box:
     * a call that raced the close may still count here, and a box can go away with its orphan. */
    uint32_t classCalls_[Adreno830CallClasses]{},classSeen_[Adreno830CallClasses]{};
    void noteCall(uint32_t method)
    {
        __atomic_fetch_add(&classCalls_[NativeAdrenoCallClassOf(method)],1u,__ATOMIC_RELAXED);
#ifdef ADRENO830_MACOS
        __atomic_store_n(&last_activity_us_,nowUs(),__ATOMIC_RELAXED);
#endif
    }
#ifdef ADRENO830_MACOS
    // A single caller can use the connection's report without an allocation.
    // Concurrent callers need independent snapshots until after logging.
    NativeAdrenoFailureSnapshot report_{};
    unsigned reportBusy_=0;
#endif
    void noteHandoffTask();
    void handoffClosed();
    /* One user-view descriptor per BO token, reused by every clientMemoryForType call. IOConnectUnmapMemory64 asks clientMemoryForType for
     * the descriptor again and unmaps only a mapping that belongs to THAT descriptor (kIOMapReference); a fresh descriptor per call made the
     * unmap a silent no-op, the user PTEs outlived BoCpuUnmap, and BoFree handed pages with a live user mapping to the VM:
     * pmap_assert_free panicked the freeing core (the "BoFree hang"). The cache holds every BO the client can have. */
    struct View {bool closing;IOMemoryDescriptor *descriptor;};
    /* A token is its BO's entry index plus one, so it names its own view: the table grows to the largest token whose view was asked for. */
    unsigned closing_views_=0;   /* final unmaps outside lock_ that still own their core lease */
    View *viewSlot(uint32_t token) {return token && token<=views_.reached()?&views_[token-1]:nullptr;}
    NativeAdrenoBlocks<View,256,false> views_;   /* on the heap: the client object must stay within the kernel allocator's fixed-size classes */
    static IOMemoryDescriptor *detachView(View &);
    void dropView(IOMemoryDescriptor *);
    void dropViews();
    IOReturn dispatchLocked(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size);
    IOReturn submitJob(const void *input,size_t input_size,void *output,size_t output_size,NativeAdrenoSubmitRefusal *,
        const NativeAdrenoOutOfLineRecord *record);
    static IOReturn action(OSObject *target,void *reference,IOExternalMethodArguments *arguments);
    IOReturn run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,const NativeAdrenoOutOfLineRecord *record=nullptr);
    /* W-133: a SubmitJob record in the structure input descriptor (NativeAdrenoEntry.h); an entry refusal's counter and console line. */
    IOReturn outOfLine(uint32_t selector,IOExternalMethodArguments *arguments);
    IOReturn entryRefused(NativeAdrenoEntryCounter why,IOReturn status,uint32_t selector,uint64_t in_band,uint64_t out_of_line);
    IOReturn locked(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,NativeAdrenoFailureSnapshot *failure=nullptr);
    IOReturn waitFence(const void *input,size_t input_size,void *output,size_t output_size);
    /* refusal (optional, UniXNU-piano): why the core refused the last try (lastSubmitRefusal, copied under the connection lock). */
    IOReturn submit(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
        NativeAdrenoSubmitRefusal *refusal=nullptr,NativeAdrenoPinTable *pins=nullptr);
    IOReturn importBo(const void *input,size_t input_size,void *output,size_t output_size,NativeAdrenoFailureSnapshot *failure=nullptr);
    IOReturn perfCounters(const void *input,size_t input_size,void *output,size_t output_size);
    IOReturn computeHold(const void *input,size_t input_size,size_t output_size);
public:
#ifdef ADRENO830_MACOS
    uint64_t lastActivity() const {return __atomic_load_n(&last_activity_us_,__ATOMIC_RELAXED);}
    bool renderServer() const {return isRenderServer(name_,sizeof name_);}
    static bool tryReclaim(unsigned slot,unsigned id,uint64_t quiet_before,bool discard_volatile);
#endif
    void setHandoffOnly() {handoffOnly_=true;}
    /* memory policy A1: the opening task (referenced by the caller, released in free()); mount() hands it to the core */
    void setOwnerTask(task_t task) {ownerTask_=task;}
    IOReturn mount(bool kernel,unsigned limit,const char *&why);
    CoreBox *box() const {return box_;}
    bool closing() const {return __atomic_load_n(&closing_,__ATOMIC_ACQUIRE)!=0;}
    /* This second's calls by class into classes, and their sum; the tick's only, under g.lock. */
    uint32_t takeCalls(uint32_t classes[Adreno830CallClasses])
    {
        uint32_t sum=0;
        for(unsigned i=0;i<Adreno830CallClasses;++i) {
            const uint32_t now=__atomic_load_n(&classCalls_[i],__ATOMIC_RELAXED);
            classes[i]=now-classSeen_[i];classSeen_[i]=now;sum+=classes[i];
        }
        return sum;
    }
    friend IOReturn runCore(AGXDeviceUserClient *,uint32_t,const void *,size_t,void *,size_t,NativeAdrenoFailureSnapshot *,
        NativeAdrenoSubmitRefusal *,const NativeAdrenoOutOfLineRecord *);
    friend void nativeAdrenoMailboxPoller(void *,wait_result_t);
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (2026-12-23, W-097): a reader of the whole table or of accumulatedGPUTime / lastSubmittedTime refreshes them first
     * (refreshUsage). */
    bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSSymbol *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSString *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const char *key) const APPLE_KEXT_OVERRIDE;
#endif
    IOReturn clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
        IOExternalMethodDispatch *dispatch,OSObject *target,void *reference) APPLE_KEXT_OVERRIDE;
private:
    static bool openWaitingLocked(bool render_server);
    void closeCore(uint32_t timeout_us);
public:
    /* The one owner of accepted frees (NativeAdrenoAbiBoFreeReply): finishes those of every connection whose jobs are done, after a
     * completion and once a second. Only try-locks: the callers are the fence interrupt's thread call and the DCVS thread. A
     * connection in a call of its own is left to the next pass or to its own next allocation. */
    static void reclaimRetired();
private:
#ifdef ADRENO830_MACOS
    /* W-097: the connection's accumulatedGPUTime and lastSubmittedTime (NativeAdrenoUsage.h) from its status into the property table,
     * at most every nativeadrenousage::RefreshNs (usageAt_: uptime ns of the last refresh); the reader's thread, g.lock for the box
     * only, the registry calls after it. */
    mutable uint64_t usageAt_=0;
    void refreshUsage() const;
#endif
};
OSDefineMetaClassAndStructors(AGXDeviceUserClient,AGXDeviceUserClientSuper)
#ifdef ADRENO830_MACOS
OSDefineMetaClassAndStructors(PianoGLSurfaceClient, IOUserClient)
#endif

void AGXDeviceUserClient::reclaimRetired()
{
    const auto usable=[] {return !recovering() && !lost() && IOLockTryLock(g.lock);};
    if(!usable())return;
    bool due=false;
    g.places.each([&](unsigned,Places::Place &place) {if(place.connection)due|=place.connection->box_->core.retiring()!=0;});
    IOLockUnlock(g.lock);
    if(!due)return;
    for(unsigned next=0;usable();) {
        AGXDeviceUserClient *client=nullptr;
        g.places.each([&](unsigned slot,Places::Place &place) {
            AGXDeviceUserClient *const at=place.connection;
            if(client || slot<next || !at || !at->box_->core.retiring() || !IOLockTryLock(at->lock_))return;
            client=at;next=slot+1;
        });
        IOLockUnlock(g.lock);
        if(!client)break;
        /* The connection's lock keeps close from removing the core. */
        if(client->live_ && !client->closing())client->box_->core.reclaimRetired();
        IOLockUnlock(client->lock_);
    }
}
#ifdef ADRENO830_MACOS
bool AGXDeviceUserClient::tryReclaim(unsigned slot,unsigned id,uint64_t quiet_before,bool discard_volatile)
{
    if(!IOLockTryLock(g.lock))return false;
    auto *client=g.places.connection(slot);
    const bool locked=client && client->box_->connection==id && IOLockTryLock(client->lock_);
    IOLockUnlock(g.lock);
    if(!locked)return false;
    // The connection lock keeps close from removing the core. The registry is free during VM work.
    const bool eligible=client->live_ && !client->closing() &&
        (discard_volatile || (client->lastActivity()<=quiet_before && client->box_->core.hasParkable()));
    if(eligible)client->box_->core.reclaim(discard_volatile);
    IOLockUnlock(client->lock_);
    return eligible;
}
#endif

namespace {
#ifdef ADRENO830_MACOS
static_assert(nativereclaim::LevelWarning==PIANO_VM_PRESSURE_WARNING && nativereclaim::LevelCritical==PIANO_VM_PRESSURE_CRITICAL,
    "the reclaim order reads the WP1 KPI's levels");
static_assert(nativereclaim::ReasonShortage==PIANO_VM_PRESSURE_WIRED_SHORTAGE,"the reclaim order reads the WP1 KPI's reasons");
/* The reclaim pass's table: a row per place, grown with the registry (mount), since a pass may not allocate. reclaimRunning owns the
 * rows, g.lock the growth. */
NativeAdrenoBlocks<nativereclaim::Client,64> reclaimClients;
uint32_t reclaimRunning;
static_assert(NativeAdrenoPressureNormal==PIANO_VM_PRESSURE_NORMAL && NativeAdrenoPressureWarning==PIANO_VM_PRESSURE_WARNING &&
    NativeAdrenoPressureUrgent==PIANO_VM_PRESSURE_URGENT && NativeAdrenoPressureCritical==PIANO_VM_PRESSURE_CRITICAL,"pressure ABI");
/* UniXNU-piano (k27 0139): the GPU's row of machdep.piano_mem, filled once a second by native_adreno_client_tick from the byte
 * counters of NativeAdrenoMemory.cpp; registered at publish, for the service's boot lifetime. */
pianomem::Row ledgerRow;

/* One reclaim pass in the order of NativeAdrenoReclaim.h, over the steps it is given: a class handler runs its own step (the
 * kernel calls the classes in this order, k27 0136), the synchronous reclaim and the tick run all of them. Returns kIOReturnSuccess
 * when the pass ran (whatever it found), kIOReturnNotReady with no published GPU or during a recovery or after a loss, kIOReturnBusy
 * while another pass runs or another thread holds the registry. The order of the clients is decided by the header and is what
 * test_reclaim.cpp checks. */
IOReturn reclaimGpu(uint32_t level,bool shortage,uint8_t steps=nativereclaim::StepAll)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || recovering() || lost())return kIOReturnNotReady;
    if(__atomic_exchange_n(&reclaimRunning,1u,__ATOMIC_ACQUIRE))return kIOReturnBusy;
    struct ClearRunning {~ClearRunning() {__atomic_store_n(&reclaimRunning,0u,__ATOMIC_RELEASE);}} clear;
    if(!IOLockTryLock(g.lock))return kIOReturnBusy;
    auto &clients=reclaimClients;
    unsigned count=0;
    g.places.each([&](unsigned slot,Places::Place &place) {
        if(auto *client=place.connection)clients[count++]={slot,client->box()->connection,client->lastActivity(),client->renderServer()};
    });
    IOLockUnlock(g.lock);
    const uint64_t quiet_before=nativereclaim::quietBefore(nowUs(),shortage,level);
    nativereclaim::order(clients,count);
    if(nativereclaim::discardsVolatile(steps,shortage,level)) {
        for(unsigned i=0;i<count;++i)AGXDeviceUserClient::tryReclaim(clients[i].slot,clients[i].id,quiet_before,true);
    }
    for(unsigned i=0;i<count;++i) {
        if(nativereclaim::parks(clients[i],quiet_before,steps))
            AGXDeviceUserClient::tryReclaim(clients[i].slot,clients[i].id,quiet_before,false);
    }
    return kIOReturnSuccess;
}

/* The kernel's pressure pass calls the GPU once per arbitration class (k27 0136; UniXNU-piano ADDENDUM-arbitration.md 2): its
 * Volatile BO discard with the caches, the quiet connections' park with the background clients, the render server's park last
 * of all. Each call notes the level for the tick (the same values, thrice) and runs only its step; reclaimGpu is try-locks
 * only, so a step that finds another pass running is not run now (the pass in flight, the next pass or the tick runs it).
 * k27 0139: the call returns the bytes the step released (nativereclaim::released, the shell's byte counters read either side
 * of it). No caller wakes a sleeping GPU: a park leaves the TLB to the next submission (NativeAdrenoVm::settle). */
static uint64_t gpuPressureStep(uint8_t step,uint32_t reasons,uint32_t level)
{
    const bool shortage=(reasons&PIANO_VM_PRESSURE_WIRED_SHORTAGE)!=0;
    native_adreno_pressure.note(level,shortage);
    if(!nativereclaim::reclaims(reasons,level))return 0;
    const NativeAdrenoBackingTotals before=NativeAdrenoMemory::backingTotals();
    (void)reclaimGpu(level,shortage,step);
    const NativeAdrenoBackingTotals after=NativeAdrenoMemory::backingTotals();
    return nativereclaim::released(before.purged,before.parked,after.purged,after.parked);
}
/* Memory ran out: a reclaim pass and one more try can help. */
bool shortOfMemory(IOReturn status,const NativeAdrenoUserClient &core)
{
    return status==kIOReturnNoMemory || status==KERN_RESOURCE_SHORTAGE ||
        (status==kIOReturnNoResources && core.lastAllocRefusal().why==NativeAdrenoAllocWhyBudget);
}
uint64_t gpuCachePressure(void *,uint32_t reasons,uint32_t level) {return gpuPressureStep(nativereclaim::StepCache,reasons,level);}
uint64_t gpuBackgroundPressure(void *,uint32_t reasons,uint32_t level) {return gpuPressureStep(nativereclaim::StepBackground,reasons,level);}
uint64_t gpuRenderServerPressure(void *,uint32_t reasons,uint32_t level) {return gpuPressureStep(nativereclaim::StepRenderServer,reasons,level);}
#endif

CoreBox *slotBox(unsigned s)
{
    if(auto *connection=g.places.connection(s))return connection->box();
    return g.places.orphan(s);
}
bool anyOrphan() {return g.places.orphans() || g.kernel_orphan;}
/* Retries the teardown of orphaned cores (connections closed while their jobs or objects could not be released); under g.lock. A
 * core whose objects are all released frees its place. Bounded work: the waits are zero-timeout checks. Run by every mount (not only one
 * that finds no free place: the render server's own orphan in place 0 sent its next connection to a smaller window
 * and kept the dead connection's BOs and imports for good), at the end of a recovery, and once a second by native_adreno_client_tick. */
unsigned reapOrphans()
{
    unsigned reaped=0;
    bool wakeRenderOpener=false;
    const auto released=[&](CoreBox *box) {return box->core.releaseAll(&g.clock,0)==kIOReturnSuccess;};
    const auto drop=[&](CoreBox *box) {delete box;++g.closed;++reaped;};
    if(g.places.orphans())g.places.each([&](unsigned slot,Places::Place &place) {
        CoreBox *box=place.orphan;
        if(!box || !released(box))return;
#ifdef ADRENO830_MACOS
        place.last_closed=box->residency();
#endif
        if(!slot && box->status.suspends())wakeRenderOpener=true;
        g.places.reaped(slot);
        drop(box);
    });
    if(CoreBox *box=g.kernel_orphan;box && released(box)) {g.kernel_orphan=nullptr;drop(box);}
    if(wakeRenderOpener)IOLockWakeup(g.lock,&g.gate.recovering,false);
    return reaped;
}
}

extern "C" int native_adreno_residency_line(unsigned slot,bool closed,char *line,size_t size)
{
#ifdef ADRENO830_MACOS
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE))return 0;
    const Places::Place *at=g.places.at(slot);
    if(!at)return 0;
    const Places::Place &entry=*at;
    IOLockLock(g.lock);
    const NativeAdrenoClientWindow window=g.places.map().window(slot);
    const CoreBox *box=closed?nullptr:slotBox(slot);
    const NativeAdrenoResidencyRecord record=closed?entry.last_closed:box?box->residency():NativeAdrenoResidencyRecord{};
    const char *state=closed?"closed":entry.orphan?"orphan":"live";
    /* Holding the registry lock keeps the VM window paired with this connection. The VM walk takes only the VM lock. */
    const uint64_t hole=box && g.vm?g.vm->largestClientHole(window.start,window.bytes):0;
    IOLockUnlock(g.lock);
    return record.line(line,size,slot,state,window.bytes,hole);
#else
    (void)slot;(void)closed;(void)line;(void)size;
    return 0;
#endif
}

#ifdef ADRENO830_MACOS
static void rememberFailure(const NativeAdrenoFailureSnapshot &snapshot,unsigned slot,int pid,uint32_t method,IOReturn status)
{
    const unsigned kind=method==NativeAdrenoMethodBoAlloc?0:method==NativeAdrenoMethodBoImport?1:method==NativeAdrenoMethodBoMap?2:3;
    if(Places::Place *place=g.places.at(slot);place && kind<3)place->first_refusals[kind].remember(snapshot,slot,pid,method,status);
}
#endif
extern "C" int native_adreno_failure_line(unsigned entry,unsigned row,char *line,size_t size)
{
#ifdef ADRENO830_MACOS
    if(const Places::Place *place=__atomic_load_n(&g.published,__ATOMIC_ACQUIRE)?g.places.at(entry/3):nullptr;
       place && row<NativeAdrenoFailureRows)return place->first_refusals[entry%3].line(line,size,row);
#else
    (void)entry;(void)row;
#endif
    if(line && size)line[0]=0;
    return 0;
}
extern "C" void native_adreno_places_now(NativeAdrenoPlacesNow *out)
{
    if(!out)return;
    *out={};
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE))return;
    IOLockLock(g.lock);
    *out={g.places.live(),g.places.orphans(),g.places.peak(),g.places.refused(),g.places.map().count(),g.places.reached(),g.input_bits,
          uint32_t(gTables.inUse()>>10),uint32_t(g.places.map().window(1).bytes>>20),uint32_t(gTables.most()>>10),
          uint32_t(gTables.peak()>>10),uint32_t(gTables.refusals()),
          uint32_t(gMemory.inUse()>>20),uint32_t(gMemory.most()>>20),uint32_t(gMemory.peak()>>20),uint32_t(gMemory.refusals())};
    IOLockUnlock(g.lock);
}

extern "C" void native_adreno_memory_limit(NativeAdrenoMemoryLimit *out)
{
    if(!out)return;
    *out={};
    const uint64_t managed=gMemory.managedBytes();
    if(!managed)return;
    *out={uint32_t(gMemory.most()>>20),uint32_t(NativeAdrenoGpuBudget::lowest()>>20),uint32_t(NativeAdrenoGpuBudget::highest(managed)>>20),
          uint32_t(gMemory.inUse()>>20)};
}

extern "C" bool native_adreno_set_memory_limit(uint32_t mib) {return gMemory.set(uint64_t(mib)<<20);}

void nativeAdrenoMailboxPoller(void *,wait_result_t)
{
    thread_set_thread_name(current_thread(),"adreno830-mailbox");
    uint32_t last=0;
    uint64_t active_until=0;
#ifdef ADRENO830_MACOS
    uint32_t rings_seen=__atomic_load_n(&gMailboxRings,__ATOMIC_ACQUIRE);
#endif
    for(;;) {
        IOLockLock(g.lock);
        /* Nothing to serve: sleep until the render server's connection maps the page (or the doorbell rings). */
        while(!gMailboxOwner || !gMailboxMapped || !gMailboxWords)IOLockSleep(g.lock,&gMailboxDoorbell,THREAD_UNINT);
#ifdef ADRENO830_MACOS
        /* The last look before the wait, under the lock the doorbell's wake takes: a ring or a request that came since the previous look
         * ends the wait before it starts, and a ring after this look must take g.lock, so it finds the server asleep and wakes it. */
        const uint32_t rings_now=__atomic_load_n(&gMailboxRings,__ATOMIC_ACQUIRE);
        const bool should_sleep=pianogpu::mailboxShouldSleep(rings_now,rings_seen,gMailboxWords[1],last,gMailboxWords[2]);
#else
        const bool should_sleep=!(gMailboxWords[1]!=last && gMailboxWords[1]!=gMailboxWords[2]);
#endif
        if(should_sleep) {
            const uint64_t now=nowUs();
            AbsoluteTime deadline=0;
#ifdef ADRENO830_MACOS
            /* 1 ms after a request and 16 ms otherwise was the pace before 2026-11-12 (piano-gpu-mailbox-poll=1 keeps it): now a look
             * every kTrustedMs while the doorbell rings for the requests, and the display-off wait (board/PianoGpuIdle.h). */
            (void)active_until;
            clock_interval_to_deadline(gMailboxPace.waitMs(now,__atomic_load_n(&gMailboxDark,__ATOMIC_ACQUIRE)!=0),kMillisecondScale,&deadline);
#else
            clock_interval_to_deadline(now<active_until?1:16,kMillisecondScale,&deadline);
#endif
            IOLockSleepDeadline(g.lock,&gMailboxDoorbell,deadline,THREAD_UNINT);
        }
        AGXDeviceUserClient *owner=gMailboxOwner;
        if(owner)owner->retain();
        IOLockUnlock(g.lock);
        if(!owner)continue;
#ifdef ADRENO830_MACOS
        const uint32_t rings=__atomic_load_n(&gMailboxRings,__ATOMIC_ACQUIRE);
        const bool rang=rings!=rings_seen;
        rings_seen=rings;
#endif
        const uint32_t request=gMailboxWords[1];
        if(request!=last && request!=gMailboxWords[2]) {
            last=request;
            active_until=nowUs()+1000000;
#ifdef ADRENO830_MACOS
            /* The text's buffer lives in its own frame: the poller's frame stays below the kext's 384 byte limit. */
            if(gMailboxPace.request(nowUs(),rang)) [&]() __attribute__((noinline)) {
                char line[256];
                if(gMailboxPace.trusted())
                    snprintf(line,sizeof line,"mailbox: the render server rings the doorbell: a look every %u ms, no 1 ms polling "
                             "(%u requests found after a ring, %u without)",unsigned(pianogpu::kTrustedMs),gMailboxPace.rung,gMailboxPace.unrung);
                else
                    snprintf(line,sizeof line,"mailbox: requests without the doorbell: polled again (1 ms for a second after each, else "
                             "16 ms) (%u requests found after a ring, %u without); trusted again only while one in 64 at most is unrung",
                             gMailboxPace.rung,gMailboxPace.unrung);
                boot_progress_gpu_event(line);
            }();
#endif
            const uint32_t method=gMailboxWords[3],in_size=gMailboxWords[5],out_size=gMailboxWords[6];
            IOReturn status=kIOReturnBadArgument;
            if(in_size<=0x700 && out_size<=0x700) {
                uint8_t *buffer=static_cast<uint8_t *>(IOMallocData(0xE00));
                if(!buffer)status=kIOReturnNoMemory;
                else {
                    uint8_t *input=buffer,*output=buffer+0x700;
                    memcpy(input,const_cast<uint32_t *>(gMailboxWords)+0x10,in_size);
                    status=runCore(owner,method,input,in_size,output,out_size);
                    if(!status)memcpy(const_cast<uint32_t *>(gMailboxWords)+0x200,output,out_size);
                    IOFreeData(buffer,0xE00);
                }
            }
            native_adreno_metal_diag.mb_calls=native_adreno_metal_diag.mb_calls+1;
            gMailboxWords[4]=uint32_t(status);
            __asm__ volatile("dmb sy" ::: "memory");
            gMailboxWords[2]=request;
            __asm__ volatile("dmb sy" ::: "memory");
        }
        owner->release();
    }
}

#ifdef ADRENO830_MACOS
/* UniXNU-piano: the board's configuration of the mailbox server's pace (piano-gpu-mailbox-poll, piano-gpu-mailbox-dark-ms; before the
 * render server connects) and the display's state (NativeGopDisplay's piano-display-power, from its message; any context: records,
 * and wakes the server when the display comes back so it leaves its display-off wait at once). */
extern "C" void native_adreno_mailbox_pace(bool poll,uint32_t dark_ms)
{
    gMailboxPace.poll=poll;
    gMailboxPace.darkMs=pianogpu::clampDarkMs(dark_ms);
}
extern "C" void native_adreno_mailbox_display(bool dark)
{
    const uint32_t before=__atomic_exchange_n(&gMailboxDark,dark?1u:0u,__ATOMIC_ACQ_REL);
    if(before && !dark)thread_wakeup(&gMailboxDoorbell);
}
#endif

/* The client log row of name (NativeAdrenoClientRecordFor: with every row used, the row of a name that holds no place and never hung the
 * GPU is given to it). Under g.lock, which also keeps the places the liveness check reads. mount() adds rows when every one is live or
 * charged with hangs; the other callers ask for a live name, whose row is there. Null without memory for more. */
static NativeAdrenoClientRecord *clientRecord(const char *name,bool mounting=false)
{
    auto live=[](const char *holder) {
        bool found=false;
        g.places.each([&](unsigned slot,Places::Place &) {
            if(const CoreBox *box=slotBox(slot))if(!strncmp(box->name,holder,sizeof box->name))found=true;
        });
        return found;
    };
    NativeAdrenoClientRecord *record=NativeAdrenoClientRecordFor(native_adreno_client_log,native_adreno_client_log.reached(),name,live);
    if(!record && mounting && native_adreno_client_log.reach(native_adreno_client_log.reached()+1))
        record=NativeAdrenoClientRecordFor(native_adreno_client_log,native_adreno_client_log.reached(),name,live);
    return record;
}
/* The slot refusal line (NativeAdrenoSlotLine; adreno830_status_diag_lines, as the per-second line). Under g.lock. */
static void noteSlotRefusal(const char *name)
{
    if(!adreno830_status_diag_lines() || !NativeAdrenoSlotLogDue(&g.slot_log,nowUs()))return;
    NativeAdrenoSlotLine(g.slot_line,name,g.places.live(),g.places.orphans(),g.places.map().count(),g.slot_log.skipped);
    g.slot_log.skipped=0;
    boot_progress_trace(g.slot_line);
}
/* The boot's first mapping past 4 GiB (NativeAdrenoPast4GLine), on the same condition. Under g.lock, once a boot. */
static void notePast4G(const char *name,unsigned slot,uint64_t iova,uint64_t end)
{
    if(g.past_4g_noted || !NativeAdrenoPast4G(end) || !adreno830_status_diag_lines())return;
    g.past_4g_noted=true;
    NativeAdrenoPast4GLine(g.slot_line,name,slot,iova,end);
    boot_progress_trace(g.slot_line);
}
enum : uint64_t {NativeAdrenoHealthyUs=60000000};   /* a connection this old was no crash loop */
#ifdef ADRENO830_MACOS
/* The tick's row of a connection (native_adreno_client_tick, the only user but for the growth). Its size keeps it off the stack. */
struct ClientEntry {uint32_t slot,mib;char name[15];NativeAdrenoMapUsage map;NativeAdrenoSizeUsage sizes;};
static NativeAdrenoBlocks<ClientEntry,64> gTickEntries;
#endif
/* The registry's memory and the tables with a row per place, up to a place picked for a new connection. Under g.lock; may sleep for
 * memory (the pressure pass only tries the lock). kIOReturnNoResources: the table budget refused (gTables); kIOReturnNoMemory. */
static IOReturn reachPlace(unsigned slot)
{
    const auto why=[](bool over) {return over?kIOReturnNoResources:kIOReturnNoMemory;};
#ifdef ADRENO830_MACOS
    if(!reclaimClients.reach(slot+1))return why(reclaimClients.overBudget());
    if(!gTickEntries.reach(slot+1))return why(gTickEntries.overBudget());
#endif
    return g.places.reach(slot)?kIOReturnSuccess:why(g.places.overBudget());
}
static void noteMountFailure(uint32_t why,IOReturn status,unsigned slot)
{
    native_adreno_mount_fail[0]=why;native_adreno_mount_fail[1]=uint32_t(status);native_adreno_mount_fail[2]=slot;
    native_adreno_mount_fail[3]=native_adreno_mount_fail[3]+1;
}
bool AGXDeviceUserClient::openWaitingLocked(bool render_server)
{
    const auto *owner=g.places.connection(0);
    return g.gate.closed() || g.client_exits || (render_server && owner && owner->closing());
}
IOReturn AGXDeviceUserClient::mount(bool kernel,unsigned limit,const char *&why)
{
    proc_selfname(name_,sizeof name_);
    const bool render_server=!kernel && isRenderServer(name_,sizeof name_);
#ifdef ADRENO830_MACOS
    const uint64_t admissionStart=render_server?nowUs():0;
#endif
    /* The connection's fixed objects are charged to the table budget before any is allocated (W-091 review P1). */
    const uint64_t fixed=sizeof(AGXDeviceUserClient)+sizeof(CoreBox)+NativeAdrenoLockBytes;
    const bool charged=gTables.charge(fixed);
    CoreBox *box=charged?new CoreBox:nullptr;
    IOLock *lock=box?IOLockAlloc():nullptr;
    if(!box || !lock) {
        if(box)delete box;
        if(lock)IOLockFree(lock);
        if(charged)gTables.give(fixed);
        const IOReturn refused=charged?kIOReturnNoMemory:kIOReturnNoResources;
        noteMountFailure(charged?4:5,refused,NativeAdrenoNoPlace);
        why=charged?"no memory":"the GPU's table budget is spent";
#ifdef ADRENO830_MACOS
        if(render_server)IOLog("PianoA830: render open pid=%d admission_us=%llu status=%#x slot=-1 "
            "connection=0 producer=0 mailbox=0 reason=%s\n",proc_selfpid(),
            (unsigned long long)(nowUs()-admissionStart),unsigned(refused),why);
#endif
        return refused;
    }
    box->charged=fixed;
    (void)box->core.setTableBudget(&gTables);   /* a closed core: never refused */
    strlcpy(box->name,name_,sizeof box->name);
    IOLockLock(g.lock);
    AbsoluteTime deadline=0;
    clock_interval_to_deadline(5,kSecondScale,&deadline);
#ifdef ADRENO830_MACOS
    unsigned sleeps=0;
    const CoreBox *previous=render_server?slotBox(0):nullptr;
    const unsigned previousId=previous?previous->connection:0;
    const bool wasOrphan=g.places.orphan(0)!=nullptr;
#endif
    auto sleep=[&] {
#ifdef ADRENO830_MACOS
        ++sleeps;
#endif
        return IOLockSleepDeadline(g.lock,&g.gate.recovering,deadline,THREAD_UNINT)!=THREAD_TIMED_OUT;
    };
    auto refusal=[&] {
        const bool deviceLost=lost();
        const auto *record=kernel?nullptr:clientRecord(name_,true);
        IOReturn status=NativeAdrenoOpenRefusal(deviceLost,limit,record?record->streak:0);
        if(status)why=deviceLost?"the GPU is lost":"piano-gpu-metal-opens reached";
        return status;
    };
    bool orphanBusy=false;
    IOReturn status=NativeAdrenoPrepareMount([&] {return openWaitingLocked(render_server);},refusal,
        [] {if(anyOrphan())reapOrphans();},[&]() -> const NativeAdrenoStatus * {
            const CoreBox *orphan=render_server?g.places.orphan(0):nullptr;
            return orphan?&orphan->status:nullptr;
        },sleep,why,orphanBusy);
#ifdef ADRENO830_MACOS
    // Copy the decision while the registry is stable. Emit after releasing its lock.
    auto traceOpen=[&](int grantedSlot,unsigned connection,bool mailbox) {
        if(render_server)IOLog("PianoA830: render open pid=%d prev=%u orphan=%u sleeps=%u admission_us=%llu "
            "status=%#x slot=%d connection=%u producer=%u mailbox=%u reason=%s\n",
            proc_selfpid(),previousId,unsigned(wasOrphan),sleeps,(unsigned long long)(nowUs()-admissionStart),
            unsigned(status),grantedSlot,connection,unsigned(displayProducer_),unsigned(mailbox),status?why:"granted");
    };
#endif
    if(status) {
        if(orphanBusy)noteMountFailure(1,kIOReturnBusy,0);
        IOLockUnlock(g.lock);
#ifdef ADRENO830_MACOS
        traceOpen(-1,0,false);
#endif
        delete box;IOLockFree(lock);
        return status;
    }
    /* Place 0 (the render server's window) is the render server's alone; the map picks (NativeAdrenoPlaceMap::pick). The kernel's own
     * client (a board self-test) has no window and the default queue range. */
    unsigned slot=NativeAdrenoNoPlace;
    for(int attempt=0;attempt<2 && slot==NativeAdrenoNoPlace;++attempt) {
        if(kernel)slot=g.kernel_client || g.kernel_orphan?unsigned(NativeAdrenoNoPlace):0u;
        else slot=g.places.pick(render_server,name_);
        if(slot==NativeAdrenoNoPlace && !attempt)reapOrphans();   /* a place an orphan held may be free now */
    }
    uint32_t failed=0;
    if(slot==NativeAdrenoNoPlace) {
        /* The end of the GPU address space (NativeAdrenoPlaceMap::count): a clean refusal, counted and logged. */
        failed=1;status=kernel?kIOReturnBusy:kIOReturnNoResources;why="every place of the GPU address space is taken";
        if(!kernel) {g.places.refuse();noteSlotRefusal(name_);}
    } else if(!kernel && (status=reachPlace(slot))) {
        failed=status==kIOReturnNoResources?5:4;
        why=status==kIOReturnNoResources?"the GPU's table budget is spent":"no memory for its place";
    }
    else if((status=box->core.open(NativeAdrenoAbiVersion,g.vm,g.submit,g.input_bits,g.output_bits,NativeAdrenoClientMaxObjects))) {
        failed=status==kIOReturnNoResources?5:2;
        why=status==kIOReturnNoResources?"the GPU's table budget is spent":"the core refused the open";
    }
    if(failed)noteMountFailure(failed,status,slot);
    if(!status) {
        if(g.gpu_clock)box->core.attachTimestamp({g.gpu_clock,[](const void *clock,uint64_t *ticks)
            {return static_cast<const A830GpuClock *>(clock)->read(ticks);}});
        if(g.info)box->core.attachDeviceInfo(g.info);
        box->core.attachStatus(&box->status);   /* counted per connection from here on (ARCHITECTURE 4.13.4) */
        box->core.setAllocationCancel(&closing_);
        box->core.setDeviceReady(deviceReady);
#ifdef ADRENO830_MACOS
        box->core.setSurfaceOps(&native_adreno_surface_ops);
#endif
        /* The queue meter's attribution (ARCHITECTURE 4.13.5): the render server's jobs, in whatever slot it got, against everyone's. */
        box->core.setRenderServer(render_server);
#ifdef ADRENO830_MACOS
        if(!kernel) {   /* no display, or one that does not know the question: rows */
            NGPDesktopTiles desktop{render_server?uint32_t(proc_selfpid()):0u,0};
            box->core.setDesktopTiles(!gDisplayHandoff.call(HandoffDesktopTiles,ownerTask_,&desktop,sizeof desktop,&desktop,sizeof desktop) &&
                desktop.tiles);
        }
#endif
        /* memory policy A1: this connection's client BOs are charged to the task that opened it (the kernel's own client: to nobody) */
        box->core.setOwnerTask(kernel?nullptr:ownerTask_);
        box->core.setGpuBudget(kernel?nullptr:&gMemory,render_server);
        status=kernel?box->core.setScope(0,0,0):
            box->core.setScope(slot*NativeAdrenoAbiMaxQueues,g.places.map().window(slot).start,g.places.map().window(slot).bytes);
        if(status) {
            noteMountFailure(3,status,slot);
            why="its window";
            box->core.releaseAll(&g.clock,0);
        }
    }
    if(!status) {
        box_=box;box=nullptr;lock_=lock;lock=nullptr;slot_=slot;kernel_=kernel;live_=true;opened_us_=nowUs();
#ifdef ADRENO830_MACOS
        __atomic_store_n(&last_activity_us_,opened_us_,__ATOMIC_RELAXED);
#endif
        /* Under g.lock, as the ledger's open and close need. */
        const A830Fence *const meter=A830Fence::instance();
        frame_row_=kernel?uint32_t(NativeAdrenoFrameDriver):
            native_adreno_frame_ledger.open(proc_selfpid(),name_,render_server,meter?meter->queueSeen():0);
        box_->core.setFrameRow(frame_row_);
        if(kernel)g.kernel_client=this;
        else g.places.connect(slot,this);
        ++g.opened;
#ifdef ADRENO830_MACOS
        if(!kernel) {
            box_->slot=slot;box_->connection=g.opened;box_->pid=proc_selfpid();
            if(render_server) {
                displayProducer_=true;
                g.displayProducer.change(true,g.submit->lastSubmitted());
            }
        }
#endif
        if(NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(name_))record->slot=slot;
    }
    /* The mailbox page and its server thread belong to the render server's connection in place 0 only. */
    if(!status && render_server && !slot) {
        if(!gMailbox) {
            gMailbox=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,4096,4096);
            if(gMailbox)gMailboxWords=static_cast<volatile uint32_t *>(gMailbox->getBytesNoCopy());
        }
        if(gMailboxWords) {
            memset(const_cast<uint32_t *>(gMailboxWords),0,4096);
            gMailboxWords[0]=NativeAdrenoMailboxMagic;
            gMailboxMapped=false;
            if(!gPollerStarted) {
                thread_t thread=nullptr;
                if(kernel_thread_start(nativeAdrenoMailboxPoller,nullptr,&thread)==KERN_SUCCESS) {thread_deallocate(thread);gPollerStarted=true;}
            }
        }
        if(gMailboxOwner)gMailboxOwner->release();
        retain();gMailboxOwner=this;
    }
#ifdef ADRENO830_MACOS
    const unsigned grantedId=render_server && !status?box_->connection:0;
    const bool boundMailbox=gMailboxOwner==this && gMailboxWords && gPollerStarted;
#endif
    IOLockUnlock(g.lock);
#ifdef ADRENO830_MACOS
    traceOpen(status?-1:int(slot),grantedId,boundMailbox);
#endif
    if(box)delete box;
    if(lock)IOLockFree(lock);
    return status;
}
/* Detach under lock_, then do IOKit work after dropping it. */
IOMemoryDescriptor *AGXDeviceUserClient::detachView(View &slot)
{
    IOMemoryDescriptor *view=slot.descriptor;
    slot.descriptor=nullptr;
    return view;
}
void AGXDeviceUserClient::dropView(IOMemoryDescriptor *view)
{
    if(!view)return;
    while(IOMemoryMap *map=removeMappingForDescriptor(view)) {
        map->release();
        native_adreno_metal_diag.forced_unmaps=native_adreno_metal_diag.forced_unmaps+1;
    }
    view->release();
}
void AGXDeviceUserClient::dropViews()
{
    /* Admission is closed and final unmaps have finished. */
    for(uint32_t i=0;i<views_.reached();++i)dropView(detachView(views_[i]));
}
IOReturn AGXDeviceUserClient::clientClose()
{
    /* Signal the wire workers and fence waiters before waiting for a core call
     * that may still own the connection lock. */
    if(__atomic_exchange_n(&closing_,1u,__ATOMIC_ACQ_REL))return kIOReturnSuccess;
    if(A830Fence *fence=A830Fence::instance())fence->wakeAll();
    if(lock_) {
        IOLockLock(lock_);
#ifdef ADRENO830_MACOS
        {
            IOLockLock(g.lock);
            if(displayProducer_) {
                displayProducer_=false;
                g.displayProducer.change(false,g.submit->lastSubmitted());
            }
            IOLockUnlock(g.lock);
        }
#endif
        while(closing_views_)IOLockSleep(lock_,&closing_views_,THREAD_UNINT);
        while(active_submits_)IOLockSleep(lock_,&active_submits_,THREAD_UNINT);
        IOLockUnlock(lock_);
    }
    dropViews();
    AGXDeviceUserClient *mailbox=nullptr;
    IOLockLock(g.lock);
    if(gMailboxOwner==this) {mailbox=gMailboxOwner;gMailboxOwner=nullptr;gMailboxMapped=false;}
    IOLockUnlock(g.lock);
    closeCore(NativeAdrenoClientCloseTimeoutUs);
    adreno830_perfctr_release(uint64_t(uintptr_t(this)));   /* the counters this connection reserved (a dying client too) */
    adreno830_compute_hold_release(uint64_t(uintptr_t(this)));   /* and its compute hold: the GPU's floor and GX go back now */
    if(mailbox)mailbox->release();
    handoffClosed();
    terminate();
    return kIOReturnSuccess;
}
void AGXDeviceUserClient::closeCore(uint32_t timeout_us)
{
    if(!lock_ || !live_)return;
    IOLockLock(lock_);
    const uint64_t peak=box_->core.windowPeak();
    box_->core.setAllocationCancel(nullptr);
    /* What of it has not begun is over now. A job on a ring ends like any other, and keeps what it uses until then; native_adreno_client_tick
     * has a recovery end one that does not. */
    if(!kernel_)(void)box_->core.cancelJobs();
    box_->status.closeProgress();
    const IOReturn status=box_->core.releaseAll(&g.clock,timeout_us);
    live_=false;
    IOLockLock(g.lock);
#ifdef ADRENO830_MACOS
    const unsigned closingId=box_->connection;
    const int closingPid=box_->pid;
#endif
    /* A closed connection can bring a lost GPU back. */
    const bool restart=!kernel_ && (lost() || (!timeout_us && g.gate.closed()));
    if(restart)++g.client_exits;
    CoreBox *const orphan=status?box_:nullptr;
    native_adreno_frame_ledger.close(frame_row_,g.submit->lastSubmitted());
    if(kernel_) {g.kernel_client=nullptr;g.kernel_orphan=orphan;}
    else g.places.disconnect(slot_,orphan);
    if(orphan)box_=nullptr;
    else {
        ++g.closed;
#ifdef ADRENO830_MACOS
        if(!kernel_)g.places.at(slot_)->last_closed=box_->residency();
#endif
    }
    native_adreno_metal_diag.closes=native_adreno_metal_diag.closes+1;
    if(NativeAdrenoClientRecord *record=kernel_?nullptr:clientRecord(name_)) {
        record->closes=record->closes+1;record->slot=NativeAdrenoNoPlace;
        if(peak>>20>record->peak_mib)record->peak_mib=uint32_t(peak>>20);
        if(nowUs()-opened_us_>=NativeAdrenoHealthyUs)record->streak=0;
    }
    if(!kernel_ && !slot_ && !restart)IOLockWakeup(g.lock,&g.gate.recovering,false);
    IOLockUnlock(g.lock);
    IOLockUnlock(lock_);
#ifdef ADRENO830_MACOS
    if(!kernel_ && isRenderServer(name_,sizeof name_))
        IOLog("PianoA830: render close pid=%d slot=%u connection=%u release=%#x orphan=%u restart=%u\n",
            closingPid,slot_,closingId,unsigned(status),unsigned(status!=0),unsigned(restart));
#endif
    if(!restart)return;
    const IOReturn result=adreno830_recovery_client_exit();
    IOLockLock(g.lock);
    if(!g.gate.closed() && !lost())reapOrphans();
    --g.client_exits;
    IOLockWakeup(g.lock,&g.gate.recovering,false);
    IOLockUnlock(g.lock);
#ifdef ADRENO830_MACOS
    char line[128];
    snprintf(line,sizeof line,"slot %u client exit recovery: %s, jobs %s, result %#x",slot_,name_,
        orphan?"cancelled":"already drained",unsigned(result));
    boot_progress_gpu_event(line);
#else
    (void)result;
#endif
}
void AGXDeviceUserClient::noteHandoffTask()
{
    if(__atomic_load_n(&handoffTask_,__ATOMIC_ACQUIRE))return;
    task_t task=current_task();
    task_reference(task);
    task_t expected=nullptr;
    if(!__atomic_compare_exchange_n(&handoffTask_,&expected,task,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))task_deallocate(task);
}
void AGXDeviceUserClient::handoffClosed()
{
    task_t task=__atomic_exchange_n(&handoffTask_,static_cast<task_t>(nullptr),__ATOMIC_ACQ_REL);
    if(!task)return;
#ifdef ADRENO830_MACOS
    /* A MODE call that has not seen this connection closing ends first. */
    IOLockLock(g.handoff_lock);
#endif
    gDisplayHandoff.closed(task);
#ifdef ADRENO830_MACOS
    IOLockUnlock(g.handoff_lock);
#endif
    task_deallocate(task);
}
void AGXDeviceUserClient::free()
{
    handoffClosed();   /* freed without a close (never expected) */
    dropViews();
    views_.release();
    if(live_) {
        __atomic_store_n(&closing_,1u,__ATOMIC_RELEASE);
#ifdef ADRENO830_MACOS
        IOLockLock(g.lock);
        if(displayProducer_)g.displayProducer.change(false,g.submit->lastSubmitted());
        IOLockUnlock(g.lock);
#endif
        closeCore(0);
    }
    adreno830_perfctr_release(uint64_t(uintptr_t(this)));
    adreno830_compute_hold_release(uint64_t(uintptr_t(this)));
    if(box_ && !live_) {delete box_;box_=nullptr;}
    if(lock_) {IOLockFree(lock_);lock_=nullptr;}
    /* memory policy A1: after closeCore, so every BO gave back its own reference first */
    if(ownerTask_) {task_deallocate(ownerTask_);ownerTask_=nullptr;}
    IOUserClient::free();
}
IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory)
{
    if(memory)*memory=nullptr;
    if(!memory || !options)return kIOReturnBadArgument;
    IOReturn status=kIOReturnNotFound;
    if(type==NativeAdrenoScanoutType) {
        if(!live_ && !handoffOnly_)return kIOReturnNotReady;
        IOMemoryDescriptor *scanout=gDisplayHandoff.memory();
        if(!scanout)return kIOReturnNotReady;
        *memory=scanout;                        /* already retained for the caller */
        *options=kIOMapAnywhere|kIOMapInhibitCache;   /* firmware framebuffer: device memory, never cached by the CPU */
        return kIOReturnSuccess;
    }
    if(type==NativeAdrenoMailboxType) {
        IOLockLock(g.lock);
        if(live_ && gMailbox && gMailboxOwner==this) {
            gMailbox->retain();
            *memory=gMailbox;
            *options=kIOMapAnywhere;   /* ordinary cached memory: both sides are CPUs, so it is coherent */
            native_adreno_metal_diag.mb_maps=native_adreno_metal_diag.mb_maps+1;
            gMailboxMapped=true;
            IOLockWakeup(g.lock,&gMailboxDoorbell,false);
            status=kIOReturnSuccess;
        } else status=kIOReturnNotReady;
        IOLockUnlock(g.lock);
        return status;
    }
    if(type==NativeAdrenoFencePageType) {
        if(!live_ || !gFencePage)return kIOReturnNotReady;
        gFencePage->retain();
        *memory=gFencePage;
        *options=kIOMapAnywhere|kIOMapReadOnly|kIOMapDefaultCache;
        return kIOReturnSuccess;
    }
    if(!lock_)return kIOReturnNotReady;
    if(type==NativeAdrenoProgressType) {
        lockMetered(lock_,Adreno830WaitConnection);
        if(live_ && !closing()) {
            *memory=box_->progress.share(box_->status,options);
            status=*memory?kIOReturnSuccess:kIOReturnNoMemory;
        } else status=kIOReturnNotReady;
        IOLockUnlock(lock_);
        return status;
    }
    native_adreno_view_diag[0]=native_adreno_view_diag[0]+1;
    /* [5]: threads inside this function right now (a thread stuck here, on a lock or in a mapping, shows as a non-zero count that stays). */
    struct Inside {Inside() {__atomic_fetch_add(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);} ~Inside() {__atomic_fetch_sub(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);}} inside;
    /* The GPU maps own BOs non-cacheable; with CachedCoherent (pagani-gpu-coherent=2) they are snooped and the client maps them write-back
     * (the client's cache flags replace these in IOUserClient::mapClientMemory64 either way). */
    const IOOptionBits cache=g.info && (g.info->flags&NativeAdrenoDeviceCachedCoherent)?kIOMapDefaultCache:kIOMapInhibitCache;
    lockMetered(lock_,Adreno830WaitConnection);
    if(!live_ || closing()) {IOLockUnlock(lock_);return kIOReturnNotReady;}
    if(type && type<=box_->core.capacity() &&
       ((!views_.prepared() && (!views_.chargeTo(&gTables) || !views_.prepare(uint32_t(box_->core.capacity())))) || !views_.reach(type))) {
        IOLockUnlock(lock_);return views_.overBudget()?kIOReturnNoResources:kIOReturnNoMemory;
    }
    View *v=viewSlot(type);
    if(v && v->closing) {IOLockUnlock(lock_);return kIOReturnBusy;}
    if(v && v->descriptor) {
        v->descriptor->retain();*memory=v->descriptor;*options=kIOMapAnywhere|cache;
        if(NativeAdrenoMemory *b=box_->core.memoryForToken(type))
            if(b->unmapped())*options=kIOMapAnywhere|(b->writeCombined()?kIOMapWriteCombineCache:kIOMapDefaultCache);
        native_adreno_view_diag[2]=native_adreno_view_diag[2]+1;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    NativeAdrenoMemory *backing=box_->core.memoryForToken(type);
    if(backing && backing->unmapped()) {
        if(!v || v->descriptor)status=kIOReturnNoResources;
        else {
            IOMemoryDescriptor *descriptor=backing->retainCpuView();   /* UniXNU-piano: the named entry, or the parts' view (GPU-PAGED P1b) */
            if(!descriptor)status=kIOReturnNotReady;
            else {
                v->descriptor=descriptor;
                descriptor->retain();*memory=descriptor;
                *options=kIOMapAnywhere|(backing->writeCombined()?kIOMapWriteCombineCache:kIOMapDefaultCache);
                native_adreno_view_diag[1]=native_adreno_view_diag[1]+1;
                status=kIOReturnSuccess;
            }
        }
    } else if(backing) {
        /* The BO's pages are mapped non-cacheable by the GPU, so the client needs a view of the same raw physical spans the SMMU maps
         * with the matching cache mode (a mapping of the buffer descriptor with another cache mode is not reliable). A BO's pages can
         * come scattered, one span per page: the descriptor takes them all, as many as the GPU's own table accepts. The descriptor
         * does not retain the pages: the client must unmap before BoCpuUnmap/BoFree (dropViews forces it). */
        enum {MaxSpans=65536};
        const size_t count=backing->spanCount();
        if(!count || count>MaxSpans)status=kIOReturnNoResources;
        else {
            IOAddressRange *ranges=IONewData(IOAddressRange,count);
            if(!ranges)status=kIOReturnNoMemory;
            else {
                for(size_t i=0;i<count;++i)ranges[i]={backing->spans()[i].physical,backing->spans()[i].bytes};
                const IOOptionBits physical=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryTypePhysical64);
                IOMemoryDescriptor *descriptor=IOMemoryDescriptor::withAddressRanges(ranges,(UInt32)count,physical,nullptr);
                IODeleteData(ranges,IOAddressRange,count);
                if(!descriptor)status=kIOReturnNoMemory;
                else if(!v || v->descriptor) {
                    /* Never hand out a view that cannot be torn down again. */
                    descriptor->release();
                    status=kIOReturnNoResources;
                } else {
                    v->descriptor=descriptor;descriptor->retain();
                    *memory=descriptor;
                    *options=kIOMapAnywhere|cache;
                    native_adreno_view_diag[1]=native_adreno_view_diag[1]+1;
                    status=kIOReturnSuccess;
                }
            }
        }
    }
    IOLockUnlock(lock_);
    if(status){native_adreno_view_diag[3]=native_adreno_view_diag[3]+1;native_adreno_view_diag[4]=(uint32_t)status;}
    return status;
}
/* Both Mach calls and the mailbox use this transition. Keep the last lease
 * until the sweep completes so BoFree cannot run during the VM work. */
IOReturn AGXDeviceUserClient::dispatchLocked(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size)
{
    if(!live_ || closing())return kIOReturnNotReady;
    auto &core=box_->core;
    if(method==NativeAdrenoMethodBoCpuMap && input && input_size==sizeof(NativeAdrenoAbiBoCpuMap) &&
        output && output_size==sizeof(NativeAdrenoAbiBoCpuMapReply)) {
        NativeAdrenoAbiBoCpuMap request;
        memcpy(&request,input,sizeof(request));
        View *slot=viewSlot(core.tokenOf(request.handle));
        if(slot && slot->closing)return kIOReturnBusy;
    }
    if(method==NativeAdrenoMethodBoCpuUnmap && input && input_size==sizeof(NativeAdrenoAbiBoCpuUnmap) && !output_size) {
        NativeAdrenoAbiBoCpuUnmap request;
        memcpy(&request,input,sizeof(request));
        if(!request.reserved && request.token && request.token==core.tokenOf(request.handle)) {
            View *slot=viewSlot(request.token);
            if(slot && slot->closing)return kIOReturnBusy;
            const uint32_t leases=core.mappingLeases(request.token);
            if(leases>1)native_adreno_view_kept=native_adreno_view_kept+1;
            if(leases==1 && slot && slot->descriptor) {
                slot->closing=true;
                ++closing_views_;
                IOMemoryDescriptor *view=detachView(*slot);
                IOLockUnlock(lock_);
                dropView(view);
                lockMetered(lock_,Adreno830WaitConnection);
                /* Client close waits for this transition. The input is the
                 * validated copy from before the unlock. */
                const IOReturn status=core.dispatch(method,&request,sizeof(request),output,output_size,&g.clock);
                slot->closing=false;
                if(!--closing_views_ && closing())IOLockWakeup(lock_,&closing_views_,false);
                return status;
            }
        }
    }
    return core.dispatch(method,input,input_size,output,output_size,&g.clock);
}
/* One core call under this connection's lock. */
IOReturn AGXDeviceUserClient::locked(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot)
{
#ifndef ADRENO830_MACOS
    (void)snapshot;
#endif
    if(lock_)lockMetered(lock_,Adreno830WaitConnection);
    IOReturn status=lock_?dispatchLocked(method,input,input_size,output,output_size):kIOReturnNotReady;
#ifdef ADRENO830_MACOS
    if(method==NativeAdrenoMethodBoAlloc && lock_ && live_ && !closing() && shortOfMemory(status,box_->core)) {
        IOLockUnlock(lock_);
        /* Admission (DESIGN 1.4): before refusing, one reclaim pass as a shortage, then one retry. */
        (void)reclaimGpu(PIANO_VM_PRESSURE_CRITICAL,true);
        lockMetered(lock_,Adreno830WaitConnection);
        status=dispatchLocked(method,input,input_size,output,output_size);
    }
    if(status && snapshot && lock_ && live_ && (method==NativeAdrenoMethodBoMap || method==NativeAdrenoMethodBoAlloc)) {
        NativeAdrenoCaptureFailure(snapshot,box_->core,__atomic_add_fetch(&native_adreno_failure_sequence,1ull,__ATOMIC_RELAXED));
        rememberFailure(*snapshot,slot_,proc_selfpid(),method,status);
    }
    unsigned long long call=0;
    const char *stage=nullptr;
    uint64_t bytes=0;
    NativeAdrenoBackingTotals t{};
    if(method==NativeAdrenoMethodBoAlloc && status) {
        /* Per-call by-value snapshot BEFORE unlocking: a concurrent success cannot erase this refusal. */
        static uint64_t refusalSequence;
        call=__atomic_add_fetch(&refusalSequence,1ull,__ATOMIC_RELAXED);
        const NativeAdrenoAllocRefusal r=lock_ && live_?box_->core.lastAllocRefusal():NativeAdrenoAllocRefusal{};
        stage=r.failure.status?r.failure.stage:
            !lock_?"connection-lock":!live_?"not-open":r.why==NativeAdrenoAllocWhyObjects?"object-slots":
            r.why==NativeAdrenoAllocWhyLimit?"object-limit":r.why==NativeAdrenoAllocWhyBudget?"gpu-memory-budget":"request-dispatch";
        bytes=input && input_size==sizeof(NativeAdrenoAbiBoAlloc)?
            static_cast<const NativeAdrenoAbiBoAlloc *>(input)->bytes:0;
        t=NativeAdrenoMemory::backingTotals();
    }
#endif
    if(lock_)IOLockUnlock(lock_);
#ifdef ADRENO830_MACOS
    if(stage) [&]() __attribute__((noinline)) {
        char failure[NativeAdrenoMapLineBytes];
        snprintf(failure,sizeof failure,"BoAlloc refused: n=%llu slot=%u stage=%s bytes=%llu status=%#x inner=%s",call,slot_,stage,
            (unsigned long long)bytes,unsigned(status),(!strcmp(stage,"mapped-descriptor-create") || !strcmp(stage,"vm-descriptor-create"))?"not-exported":
            !strcmp(stage,"prepare")?"prepare-result":"driver-check");
        boot_progress_gpu_event(failure);
        snprintf(failure,sizeof failure,"BoAlloc totals: n=%llu slot=%u mapped=%llu unmapped=%llu",call,slot_,
            (unsigned long long)t.mapped,(unsigned long long)t.unmapped);
        boot_progress_gpu_event(failure);
    }();
#endif
    return status;
}
/* WaitFence (ARCHITECTURE 4.13.3): one zero-timeout core call under the connection lock validates the fence and reaps it when it already
 * passed; otherwise the thread sleeps in the ring's completion wait (A830Fence::wait through the ring's waiter, or the clock's idle
 * polling without one) holding no lock and doing no MMIO, and reaps with another zero-timeout call when it wakes. Not yet complete,
 * the caller's deadline, and a sleep interrupted by a signal all answer kIOReturnTimeout, which Turnip retries; a lost device whose
 * synchronous revive cannot reopen answers kIOReturnNotResponding, a closing connection kIOReturnAborted, and a job removed by reset
 * NativeAdrenoAbiFenceDiscarded. */
IOReturn AGXDeviceUserClient::waitFence(const void *input,size_t input_size,void *output,size_t output_size)
{
    if(!input || input_size!=sizeof(NativeAdrenoAbiWaitFence) || output_size)
        return locked(NativeAdrenoMethodWaitFence,input,input_size,output,output_size);   /* the core refuses the sizes */
    NativeAdrenoAbiWaitFence request{};
    memcpy(&request,input,sizeof(request));
    NativeAdrenoAbiWaitFence poll{request.fence,0};
    const uint64_t began=nowUs();
    native_adreno_wait_outer[0]=native_adreno_wait_outer[0]+1;
    adreno830_status_add64(&adreno830_status.waits,1);
    NativeAdrenoWaitSplitCall split;   /* fix-waitfence-timer-1215: this call's figures of the round trip (NativeAdrenoMeter.h) */
    auto pollClient=[&]() -> IOReturn {
        /* Give the reset that proves DMA has stopped precedence over the early
         * loss answer. Success makes the core return this job's exact discard;
         * a concurrent revive keeps this waiter asleep until the same outcome. */
        reviveLost();
        if(lost())return recovering()?kIOReturnTimeout:NativeAdrenoReturnNotResponding;
        if(recovering())return kIOReturnTimeout;
        return locked(NativeAdrenoMethodWaitFence,&poll,sizeof(poll),nullptr,0);
    };
    IOReturn status=pollClient();
    if(status==kIOReturnSuccess)split.fast();   /* the fence had already passed: no sleep at all */
    const uint64_t limit_us=request.timeout_ns/1000+(request.timeout_ns%1000!=0);
    while(status==kIOReturnTimeout) {
        if(lost() && !recovering()) {native_adreno_wait_outer[5]=native_adreno_wait_outer[5]+1;status=NativeAdrenoReturnNotResponding;break;}
        if(closing()) {status=NativeAdrenoReturnAborted;break;}
        const uint64_t waited=nowUs()-began;
        if(waited>=limit_us)break;
        const uint64_t left=limit_us-waited;
        if(recovering()) {
            /* The reset can reseed completion before it has recorded which jobs were discarded. */
            uint64_t deadline=0;
            clock_interval_to_deadline(uint32_t(left<10000?left:10000),kMicrosecondScale,&deadline);
            IOLockLock(g.lock);
            int wake=THREAD_AWAKENED;
            if(recovering() && !closing())
                wake=IOLockSleepDeadline(g.lock,&g.gate.recovering,deadline,THREAD_ABORTSAFE);
            IOLockUnlock(g.lock);
            if(wake==THREAD_INTERRUPTED)break;
            status=pollClient();
            continue;
        }
        const uint32_t slice=left>UINT32_MAX?UINT32_MAX:uint32_t(left);
        native_adreno_wait_outer[2]=native_adreno_wait_outer[2]+1;
        A830Fence *fence=A830Fence::instance();
        IOReturn slept=kIOReturnTimeout;
        const uint64_t sleep_began=nowUs();
        if(fence)slept=fence->waitNs(uint32_t(request.fence),uint64_t(slice)*1000,nullptr,&closing_,&g.gate.recovering);
        else IOSleep(1);
        split.slept(sleep_began,nowUs());
        status=pollClient();
        if(closing()) {status=NativeAdrenoReturnAborted;break;}
        if(status!=kIOReturnTimeout)break;
        if(recovering())continue;
        /* Not yet complete after a sleep that ended: the deadline passed or a signal interrupted it (THREAD_ABORTSAFE): Timeout. */
        if(slept!=kIOReturnSuccess)break;
    }
    const uint64_t now=nowUs();
    const uint64_t waited=now-began;
    /* Only a fence that passed has a completion to measure from: after a timeout the notice is some other job's. */
    split.finished(now,status==kIOReturnSuccess?__atomic_load_n(&native_adreno_fence_notice_us,__ATOMIC_RELAXED):0);
    if(NativeAdrenoKoptOn(NativeAdrenoKoptMeter))NativeAdrenoMeterRaise(&native_adreno_meter_fence,waited);
    native_adreno_wait_outer[1]=native_adreno_wait_outer[1]+waited;
    if(waited>native_adreno_wait_outer[3])native_adreno_wait_outer[3]=waited;
    if(status==kIOReturnTimeout) {
        native_adreno_wait_outer[4]=native_adreno_wait_outer[4]+1;
        adreno830_status_add64(&adreno830_status.wait_timeouts,1);
    }
    return status;
}
#ifdef ADRENO830_MACOS
#include "NativeAdrenoUsage.h"   /* UniXNU-piano (W-097): the registry figures Activity Monitor reads, host-tested */
/* The box is read under g.lock: mount sets box_ under it, closeCore hands it to an orphan (box_ null) under it, and reapOrphans deletes
 * an orphan under it; free() cannot race a reader, which holds a reference. Closed (box_ null): the last figures stay until terminate()
 * takes the entry out of the registry. */
void AGXDeviceUserClient::refreshUsage() const
{
    uint64_t now=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&now);
    if(!g.lock || !nativeadrenousage::Due(&usageAt_,now))return;
    struct {const char *key;uint64_t value;} figures[2]={};
    unsigned count=0;
    IOLockLock(g.lock);
    if(box_)nativeadrenousage::ClientProperties(box_->status,[&](const char *key,uint64_t value) {
        if(count<2)figures[count++]={key,value};
    });
    IOLockUnlock(g.lock);
    AGXDeviceUserClient *self=const_cast<AGXDeviceUserClient *>(this);
    for(unsigned i=0;i<count;++i)self->setProperty(figures[i].key,(unsigned long long)figures[i].value,64);
}
bool AGXDeviceUserClient::serializeProperties(OSSerialize *s) const
{
    refreshUsage();
    return AGXDeviceUserClientSuper::serializeProperties(s);
}
OSObject *AGXDeviceUserClient::copyProperty(const OSSymbol *key) const
{
    if(key && nativeadrenousage::clientKey(key->getCStringNoCopy()))refreshUsage();
    return AGXDeviceUserClientSuper::copyProperty(key);
}
OSObject *AGXDeviceUserClient::copyProperty(const OSString *key) const
{
    if(key && nativeadrenousage::clientKey(key->getCStringNoCopy()))refreshUsage();
    return AGXDeviceUserClientSuper::copyProperty(key);
}
OSObject *AGXDeviceUserClient::copyProperty(const char *key) const
{
    if(nativeadrenousage::clientKey(key))refreshUsage();
    return AGXDeviceUserClientSuper::copyProperty(key);
}
#endif
/* Submit (ARCHITECTURE 5.4): the core's submission under the connection lock; a caller with nothing in flight whose submission finds the
 * ring full (or the ring halted by a recovery) is never told Busy at once: the connection lock is dropped, the thread sleeps on the
 * fence that frees room (in the ring's completion wait), and the submission is made again, for at most 200 ms. */
IOReturn __attribute__((noinline)) AGXDeviceUserClient::submitJob(const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoSubmitRefusal *refusal,const NativeAdrenoOutOfLineRecord *record)
{
    /* W-133: every answer here is counted (machdep.piano_adreno_submit_entry): the arrival, and each non-success by its site. */
    noteSubmitEntry(record?NativeAdrenoEntryOutOfLine:NativeAdrenoEntryInBand);
    if(record)noteSubmitEntryBytes(input_size);
    if((!record && !input) || !output || output_size!=sizeof(NativeAdrenoAbiSubmitReply)) {
        noteSubmitEntry(NativeAdrenoEntryShape);
        return kIOReturnBadArgument;
    }
    if(!lock_) {
        noteSubmitEntry(NativeAdrenoEntryClosed);
        return kIOReturnNotReady;
    }
    IOLockLock(lock_);
    ++active_submits_;   /* pins the box, for a waiter too */
    /* One preparer owns the table through its retries (200 ms at most). Another thread's Submit waits its turn, as it would for lock_:
     * Busy sends the caller to its oldest fence, and it may have none in flight. */
    while(!closing() && live_ && box_ && box_->preparing_pins)IOLockSleep(lock_,&box_->preparing_pins,THREAD_UNINT);
    IOReturn status=kIOReturnSuccess;
    if(closing())status=NativeAdrenoReturnAborted;
    else if(!live_ || !box_)status=kIOReturnNotReady;
    else if(lost() || box_->status.contextLost())status=NativeAdrenoReturnNotResponding;
    if(status) {
        if(!--active_submits_ && closing())IOLockWakeup(lock_,&active_submits_,false);
        IOLockUnlock(lock_);
        noteSubmitEntry(NativeAdrenoEntryClosed);
        return status;
    }
    auto &box=*box_;
    box.preparing_pins=true;
    const size_t capacity=box.core.capacity();
    IOLockUnlock(lock_);

    /* The record's one copy into the kernel: in band it is already here (XNU copied the structure input), out of line it is read from the
     * caller's pages once, straight into the table's decoded arrays. */
    status=record?box.pin_table.prepare(input_size,[](void *context,uint64_t offset,void *target,size_t bytes) {
            const auto *source=static_cast<const NativeAdrenoOutOfLineRecord *>(context);
            return source->descriptor->readBytes(source->offset+offset,target,bytes)==bytes;
        },const_cast<NativeAdrenoOutOfLineRecord *>(record),*g.submit,capacity):
        box.pin_table.prepare(input,input_size,*g.submit,capacity);
    NativeAdrenoEntryCounter why=NativeAdrenoEntryNone;
    if(status) {
        why=status==kIOReturnNoMemory?NativeAdrenoEntryNoMemory:NativeAdrenoEntryRecord;
#ifdef ADRENO830_MACOS
        if(refusal && why==NativeAdrenoEntryRecord)
            *refusal={NativeAdrenoSubmitWhyRecord,UINT32_MAX,0,0,0,input_size,0,0,record?1u:0u,0,status};
#endif
    } else {
        status=submit(NativeAdrenoMethodSubmitJob,nullptr,0,output,output_size,refusal,&box.pin_table);
        if(status==kIOReturnBusy || status==NativeAdrenoSubmitRetry)why=NativeAdrenoEntryBusy;
        else if(status==kIOReturnNotReady || status==NativeAdrenoReturnAborted || status==NativeAdrenoReturnNotResponding)
            why=NativeAdrenoEntryClosed;
        else if(status==kIOReturnNoMemory)why=NativeAdrenoEntryNoMemory;
        else if(status)why=NativeAdrenoEntryRefused;
    }
    noteSubmitEntry(why);
    box.pin_table.reset();
    IOLockLock(lock_);
    box.preparing_pins=false;
    IOLockWakeup(lock_,&box.preparing_pins,false);
    if(!--active_submits_ && closing())IOLockWakeup(lock_,&active_submits_,false);
    IOLockUnlock(lock_);
    return status;
}
IOReturn __attribute__((noinline)) AGXDeviceUserClient::submit(uint32_t method,const void *input,size_t input_size,void *output,
    size_t output_size,NativeAdrenoSubmitRefusal *refusal,NativeAdrenoPinTable *pins)
{
    if(!lock_)return kIOReturnNotReady;
#ifndef ADRENO830_MACOS
    (void)refusal;
#endif
    static uint32_t sampled;
    const bool sample=!(__atomic_fetch_add(&sampled,1,__ATOMIC_RELAXED)&255);
#ifdef ADRENO830_MACOS
    const uint64_t t0=nowUs();
#else
    const uint64_t t0=sample?nowUs():0;
#endif
    IOLockLock(lock_);
    if(!live_ || closing() || !box_) {
        IOLockUnlock(lock_);
        return closing()?NativeAdrenoReturnAborted:kIOReturnNotReady;
    }
    /* Pin the core through ring-space retries with lock_ dropped. The core's frees take no retirement snapshot in that window. */
    ++active_submits_;
    box_->core.submitBegin();
    IOLockUnlock(lock_);
    const auto publish=
        [&](uint32_t *retry_fence)->IOReturn {
#ifdef ADRENO830_MACOS
            if(refusal)*refusal={};   /* only the last try's refusal is reported */
#endif
            if(lost())return NativeAdrenoReturnNotResponding;
            if(closing())return NativeAdrenoReturnAborted;
            if(recovering()) {*retry_fence=0;g.submit->noteRetry(NativeAdrenoRetryRecovery);return NativeAdrenoSubmitRetry;}
            /* M13 (ARCHITECTURE 4.17): a submission holds the GPU awake; under P1/P2 acquire() wakes it from slumber, under
             * the default P0 it is two atomics. A transition or a recovery in progress is waited out like a full ring. */
            A830PowerState *power=adreno830_power_state();
            if(power && power->acquire()!=kIOReturnSuccess) {
                if(lost())return NativeAdrenoReturnNotResponding;
                *retry_fence=0;
                native_adreno_submit_outer[0]=native_adreno_submit_outer[0]+1;
                g.submit->noteRetry(NativeAdrenoRetryPower);
                return NativeAdrenoSubmitRetry;
            }
            lockMetered(lock_,Adreno830WaitConnection);
            const bool closed=closing();
            IOReturn result=closed?NativeAdrenoReturnAborted:box_->core.dispatch(method,input,input_size,output,output_size,&g.clock,pins);
            if(result==NativeAdrenoSubmitRetry)*retry_fence=box_->core.retryFence();
#ifdef ADRENO830_MACOS
            /* W-097: lastSubmittedTime (NativeAdrenoUsage.h), the one timestamp an accepted submission adds; box_ pinned by lock_. */
            if(result==kIOReturnSuccess)box_->status.noteSubmitted(mach_absolute_time());
            /* Call-owned, under the lock: another thread's Submit on this connection replaces the core's record. */
            if(refusal)*refusal=result && !closed?box_->core.lastSubmitRefusal():NativeAdrenoSubmitRefusal{};
#endif
            IOLockUnlock(lock_);
            if(power)power->release();
            /* The fence watchdog learns of the work in flight even when nobody waits on it (ARCHITECTURE 4.13.3). */
            if(result==kIOReturnSuccess)if(A830Fence *fence=A830Fence::instance())fence->submitted(g.submit->lastSubmitted());
            /* A fenced write to the CP was dropped 200 times (ARCHITECTURE 4.13.2): the rings stay as they are until the
             * recovery restarts it (ARCHITECTURE 4.13.4), with this job in line; repeated reports coalesce. */
            if(g.rings->failed() && !recovering() && !lost())adreno830_recovery_report(A830FaultWptrFence,g.rings->current());
            if(result==NativeAdrenoSubmitRetry)native_adreno_submit_outer[0]=native_adreno_submit_outer[0]+1;
            return result;
        };
    const IOReturn status=NativeAdrenoSubmitWithRetry(publish,
        [&](uint32_t retry,uint64_t deadline_us) {
            const uint64_t now=nowUs();
            if(now>=deadline_us || closing())return;
            /* A recovery gives no fence: a short sleep, then the submission is tried again. */
            A830Fence *const fence=A830Fence::instance();
            if(!retry || recovering() || !fence)IOSleep(1);
            else (void)fence->waitNs(retry,(deadline_us-now)*1000,nullptr,&closing_,&g.gate.recovering);
        },
        nowUs);
    IOLockLock(lock_);
    box_->core.submitEnd();
    if(!--active_submits_ && closing())IOLockWakeup(lock_,&active_submits_,false);
    IOLockUnlock(lock_);
    if(status==kIOReturnSuccess) {
        if(sample) {
            const uint64_t spent=nowUs()-t0;
            native_adreno_submit_outer[2]=spent;native_adreno_submit_outer[4]=native_adreno_submit_outer[4]+1;
            if(spent>native_adreno_submit_outer[3])native_adreno_submit_outer[3]=spent;
        }
    } else if(status==kIOReturnBusy)native_adreno_submit_outer[1]=native_adreno_submit_outer[1]+1;
    else if(status==NativeAdrenoReturnNotResponding)native_adreno_submit_outer[5]=native_adreno_submit_outer[5]+1;
    return status;
}
/* BoImport: the pages belong to the task making this call (an external method runs in the caller's context). A range inside the task's
 * mapping of the hand-off scanout (memory type 0x5343, M9) becomes a BO of the scanout's physical range (ARCHITECTURE 5.3.2). */
IOReturn AGXDeviceUserClient::importBo(const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot)
{
#ifndef ADRENO830_MACOS
    (void)snapshot;
#endif
    const NativeAdrenoCallTimer timer(&g.clock,Adreno830CallImport);
    noteCall(NativeAdrenoMethodBoImport);
    if(!input || input_size!=sizeof(NativeAdrenoAbiBoImport) || !output || output_size!=sizeof(NativeAdrenoAbiBoAllocReply))
        return kIOReturnBadArgument;
    NativeAdrenoAbiBoImport request{};
    memcpy(&request,input,sizeof(request));
    NativeAdrenoAbiBoAllocReply reply{};
    task_t task=current_task();
    NativeAdrenoScanoutMapping scanout{};
    IOMemoryDescriptor *memory=gDisplayHandoff.memory();   /* retained for this call; the presenter keeps its own */
    if(memory) {
        /* The task's existing mapping of the scanout descriptor (made through clientMemoryForType), found without creating one. */
        IOMemoryMap *map=memory->createMappingInTask(task,0,kIOMapAnywhere|kIOMapReference,0,0);
        if(map) {
            scanout={task,map->getAddress(),map->getLength(),memory};
            map->release();
        }
    }
    native_adreno_metal_diag.inflight=NativeAdrenoMethodBoImport+1;
    IOReturn status=kIOReturnNotReady;
    if(lock_) {
        lockMetered(lock_,Adreno830WaitConnection);
        if(live_ && !closing()) {
            box_->core.setScanout(scanout.memory?&scanout:nullptr);
            status=box_->core.importBo(&request,task,&reply);
#ifdef ADRENO830_MACOS
            if(shortOfMemory(status,box_->core)) {   /* as for BoAlloc (locked) */
                IOLockUnlock(lock_);
                (void)reclaimGpu(PIANO_VM_PRESSURE_CRITICAL,true);
                lockMetered(lock_,Adreno830WaitConnection);
                if(live_ && !closing()) {
                    box_->core.setScanout(scanout.memory?&scanout:nullptr);
                    status=box_->core.importBo(&request,task,&reply);
                } else status=kIOReturnNotReady;
            }
            if(status && snapshot) {
                NativeAdrenoCaptureFailure(snapshot,box_->core,
                    __atomic_add_fetch(&native_adreno_failure_sequence,1ull,__ATOMIC_RELAXED));
                rememberFailure(*snapshot,slot_,proc_selfpid(),NativeAdrenoMethodBoImport,status);
            }
#endif
            box_->core.setScanout(nullptr);
        }
        IOLockUnlock(lock_);
    }
    if(memory)memory->release();
    native_adreno_metal_diag.inflight=0;
    native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;
    native_adreno_metal_diag.last_selector=NativeAdrenoMethodBoImport;
    native_adreno_metal_diag.last_status=uint32_t(status);
    if(!status)memcpy(output,&reply,sizeof(reply));
    return status;
}
static IOReturn runCore(AGXDeviceUserClient *connection,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot,NativeAdrenoSubmitRefusal *refusal,const NativeAdrenoOutOfLineRecord *outOfLine)
{
    /* The call meter: the whole call as its caller sees it, the waits for the connection's lock, a full ring's sleep and the teardown of a
     * freed BO's CPU view included; the waits are counted apart as well (ARCHITECTURE 8.8). */
    const NativeAdrenoCallTimer timer(&g.clock,NativeAdrenoMeterKindOf(method));
    connection->noteCall(method);
    if(method==NativeAdrenoMethodSetMetadata && input && input_size==sizeof(NativeAdrenoAbiMetadata)) {
        const NativeAdrenoAbiMetadata *meta=static_cast<const NativeAdrenoAbiMetadata *>(input);
        /* The raw test's line and the Turnip phase's line ("T ..." result or "W ..." watchdog sample) are kept apart, so neither hides the other. */
        const bool turnip=meta->bytes>=2 && (meta->text[0]=='T' || meta->text[0]=='W') && meta->text[1]==' ';
        char *line=turnip?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
        uint32_t n=meta->bytes<sizeof(native_adreno_metal_diag.report)-1?meta->bytes:uint32_t(sizeof(native_adreno_metal_diag.report)-1);
        memset(line,0,sizeof(native_adreno_metal_diag.report));
        memcpy(line,meta->text,n);
        native_adreno_metal_diag.reports=native_adreno_metal_diag.reports+1;
    }
    /* A call that is still running when the boot page is photographed shows as inflight = its method number + 1 (0 = none), so a hang in the
     * kernel is attributable to one ABI method. */
    native_adreno_metal_diag.inflight=method+1;
    native_adreno_metal_diag.inflight_since_calls=native_adreno_metal_diag.calls;
    IOReturn status;
    if(method==NativeAdrenoMethodWaitFence)status=connection->waitFence(input,input_size,output,output_size);
    else if(method==NativeAdrenoMethodSubmitJob)status=connection->submitJob(input,input_size,output,output_size,refusal,outOfLine);
    else {
        status=connection->locked(method,input,input_size,output,output_size,snapshot);
        if(method==NativeAdrenoMethodBoMap && !status && !connection->kernel_ && connection->lock_) {
            lockMetered(connection->lock_,Adreno830WaitConnection);
            const uint64_t peak=connection->live_?connection->box_->core.windowPeak():0;
            IOLockUnlock(connection->lock_);
            IOLockLock(g.lock);
            if(NativeAdrenoClientRecord *record=clientRecord(connection->name_))
                if(peak>>20>record->peak_mib)record->peak_mib=uint32_t(peak>>20);
            notePast4G(connection->name_,connection->slot_,static_cast<const NativeAdrenoAbiBoMap *>(input)->iova,peak);
            IOLockUnlock(g.lock);
        }
    }
    native_adreno_metal_diag.inflight=0;
    native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;
    native_adreno_metal_diag.last_selector=method;
    native_adreno_metal_diag.last_status=uint32_t(status);
    return status;
}
IOReturn AGXDeviceUserClient::run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
    const NativeAdrenoOutOfLineRecord *record)
{
    if(record && method!=NativeAdrenoMethodSubmitJob) {   /* only SubmitJob is ever larger than in band (NativeAdrenoEntrySpan) */
        noteSubmitEntry(NativeAdrenoEntryOolMethod);
        return kIOReturnBadArgument;
    }
    if(NativeAdrenoIsHandoffMethod(method)) {
#ifdef ADRENO830_MACOS
        /* MODE grants access to the composed IOSurface and writable physical
         * scanout. Limit it to the system WindowServer, including on AGX
         * connections that ordinary Metal clients can open. */
        char caller[20]={};
        proc_selfname(caller,sizeof caller);
        const auto uid=kauth_getuid();
        constexpr unsigned windowServerUid=88;
        if(!isRenderServer(caller,sizeof caller) || (uid!=0 && uid!=windowServerUid))
            return kIOReturnNotPrivileged;
#endif
        const uint32_t op=method-NativeAdrenoHandoffBase;
        if(op==HandoffDesktopTiles)return kIOReturnUnsupported;   /* mount() asks it, no process does */
        IOReturn status;
#ifdef ADRENO830_MACOS
        if(op==HandoffSurfaceShown) {
            NGPSurface asked;
            if(!input || input_size!=sizeof asked || !output || output_size!=sizeof asked)return kIOReturnBadArgument;
            memcpy(&asked,input,sizeof asked);
            bool shown=false;
            status=NativeAdrenoSurfaceShown(asked.surface_id,current_task(),&shown);
            asked.shown=shown;
            memcpy(output,&asked,sizeof asked);
            return status;
        }
        if(op==HandoffMode) {
            IOLockLock(g.handoff_lock);
            status=NativeAdrenoReturnAborted;
            if(!closing()) {
                noteHandoffTask();
                status=gDisplayHandoff.call(op,current_task(),input,input_size,output,output_size);
            }
            IOLockUnlock(g.handoff_lock);
        } else
#endif
        {
            noteHandoffTask();
            status=gDisplayHandoff.call(op,current_task(),input,input_size,output,output_size);
        }
        if(!status && (op==HandoffWaitSwap || op==HandoffWaitSwap2))native_adreno_ngp_stats[0]=native_adreno_ngp_stats[0]+1;
        if(!status && op==HandoffCompleteSwap)native_adreno_ngp_stats[1]=native_adreno_ngp_stats[1]+1;
        if(op==HandoffBand)native_adreno_ngp_stats[3]=native_adreno_ngp_stats[3]+1;
        if(status && status!=kIOReturnTimeout) {native_adreno_ngp_stats[2]=native_adreno_ngp_stats[2]+1;native_adreno_ngp_stats[4]=uint32_t(status);}
        return status;
    }
    if(method==NativeAdrenoExportMethod) {
        struct Piece {uint32_t generation,total,offset,bytes;};
        char caller[20]={};proc_selfname(caller,sizeof caller);
        Piece piece{};
        if(input && input_size>=sizeof(piece))memcpy(&piece,input,sizeof(piece));
        const bool valid=!output_size && input && input_size>=sizeof(piece) && piece.bytes && piece.bytes<=NativeAdrenoExportMaxPiece &&
            input_size==sizeof(piece)+piece.bytes && isRenderServer(caller,sizeof caller);
        const int stored=valid?boot_log_export_put(piece.generation,piece.total,piece.offset,
            static_cast<const uint8_t *>(input)+sizeof(piece),piece.bytes):-1;
        if(stored) {native_adreno_export_stats[1]=native_adreno_export_stats[1]+1;return kIOReturnBadArgument;}
        native_adreno_export_stats[0]=native_adreno_export_stats[0]+1;
        native_adreno_export_stats[2]=piece.generation;native_adreno_export_stats[3]=piece.total;
        return kIOReturnSuccess;
    }
    if(method==NativeAdrenoFrontendMethod) {
        if(!adreno830_status_diag_lines())return kIOReturnUnsupported;
        char caller[20]={};proc_selfname(caller,sizeof caller);
        if(!input || input_size!=sizeof(Adreno830StatusFrontend) || output_size || !isRenderServer(caller,sizeof caller))return kIOReturnBadArgument;
        Adreno830StatusFrontend frontend;
        memcpy(&frontend,input,sizeof frontend);
        adreno830_status_frontend(&frontend);
        return kIOReturnSuccess;
    }
    if(handoffOnly_) {   /* a hand-off connection mounts no GPU core */
        if(method==NativeAdrenoMethodSubmitJob)noteSubmitEntry(NativeAdrenoEntryClosed);
        return kIOReturnUnsupported;
    }
    if(method==NativeAdrenoMethodPerfCounters)return perfCounters(input,input_size,output,output_size);
    if(method==NativeAdrenoMethodComputeHold)return computeHold(input,input_size,output_size);
#ifndef ADRENO830_MACOS
    if(method==NativeAdrenoMethodBoImport)return importBo(input,input_size,output,output_size);
    return runCore(this,method,input,input_size,output,output_size,nullptr,nullptr,record);
#else
    const bool track=method==NativeAdrenoMethodBoImport || method==NativeAdrenoMethodBoMap || method==NativeAdrenoMethodBoAlloc;
    const bool own=track && !__atomic_exchange_n(&reportBusy_,1u,__ATOMIC_ACQUIRE);
    auto *snapshot=own?&report_:track?new NativeAdrenoFailureSnapshot{}:nullptr;
    if(snapshot)snapshot->captured=false;
    NativeAdrenoSubmitRefusal refused{};   /* 2026-11-21: a refused Submit's check (lastSubmitRefusal), call-owned */
    const IOReturn status=method==NativeAdrenoMethodBoImport?importBo(input,input_size,output,output_size,snapshot):
        runCore(this,method,input,input_size,output,output_size,snapshot,&refused,record);
    /* UniXNU-piano: a failed call (but the answers Turnip expects, NativeAdrenoCallRoutine) on the console: the process, its slot, the ABI
     * method and the IOReturn, the first time per process, method and status and then every decade. */
    if(!NativeAdrenoCallRoutine(method,status))
        if(const uint32_t count=noteEvent(name_,EventCall|method<<8,uint32_t(status),proc_selfpid())) {
            [&]() __attribute__((noinline)) {
                char what[24],tail[48],line[160];
                if(const char *known=NativeAdrenoMethodName(method))snprintf(what,sizeof what,"%s",known);
                else snprintf(what,sizeof what,"method %#x",method);
                eventTail(tail,sizeof tail,status,count);
                snprintf(line,sizeof line,"call failed: %s[%d] slot %u %s -> %#x%s",name_,proc_selfpid(),slot_,what,unsigned(status),tail);
                boot_progress_gpu_event(line);
            }();
            /* 2026-11-21 (20261121-ws-crash): which check refused a Submit, under the same key and decade rule as its line above. */
            if(NativeAdrenoUserClient::isSubmit(method) && refused.why) {
                char detail[NativeAdrenoMapLineBytes];
                NativeAdrenoSubmitRefusalLine(detail,sizeof detail,refused);
                boot_progress_gpu_event(detail);
            }
            /* Every field is call-owned; never read core.last*Refusal() after releasing its lock. */
            if(snapshot && snapshot->captured) {
                for(unsigned row=0;row<NativeAdrenoFailureLines;++row) {
                    if(method!=NativeAdrenoMethodBoMap && (row==6 || row==7))continue;
                    char detail[NativeAdrenoMapLineBytes];
                    NativeAdrenoFailureLine(detail,sizeof detail,row,*snapshot,slot_,proc_selfpid(),method,status);
                    boot_progress_gpu_event(detail);
                }
                __atomic_store_n(&native_adreno_va_due,1u,__ATOMIC_RELEASE);
            }
        }
    if(own)__atomic_store_n(&reportBusy_,0u,__ATOMIC_RELEASE);
    else delete snapshot;
    return status;
#endif
}
/* NativeAdrenoMethodPerfCounters (A830Perfctr): connection level, outside the core's lock; this connection's references go in
 * clientClose (and free, for a connection freed without a close). The glue re-reads closing_ under its mutex, the one the
 * close's release takes after setting closing_: no reservation is made after that release. */
IOReturn AGXDeviceUserClient::perfCounters(const void *input,size_t input_size,void *output,size_t output_size)
{
    if(!input || input_size!=sizeof(NativeAdrenoAbiPerfCounters) || !output || output_size!=sizeof(NativeAdrenoAbiPerfCountersReply))
        return kIOReturnBadArgument;
    if(closing())return NativeAdrenoReturnAborted;
    NativeAdrenoAbiPerfCounters request;
    memcpy(&request,input,sizeof request);
    NativeAdrenoAbiPerfCountersReply reply;
    const IOReturn status=adreno830_perfctr_call(uint64_t(uintptr_t(this)),&closing_,&request,&reply);
    memcpy(output,&reply,sizeof reply);
    return status;
}
/* NativeAdrenoMethodComputeHold (A830ComputeHold.h): connection level, outside the core's lock, as PerfCounters is. The lease is this
 * connection's: clientClose gives it back (and free, for a connection freed without a close), so a client that exits or is killed
 * holds nothing. The close sets closing_ before its release and this call looks at it after its own: a lease set while the close
 * runs is given back by one of the two. May wait for the power mutex (a GPU asleep is woken here, as a submission wakes it). */
IOReturn AGXDeviceUserClient::computeHold(const void *input,size_t input_size,size_t output_size)
{
    static_assert(uint32_t(NativeAdrenoAbiComputeHoldMaxMs)==uint32_t(A830ComputeHoldMaxMs),"the ABI's bound is the lease table's");
    if(!input || input_size!=sizeof(NativeAdrenoAbiComputeHold) || output_size)return kIOReturnBadArgument;
    if(closing())return NativeAdrenoReturnAborted;
    NativeAdrenoAbiComputeHold request;
    memcpy(&request,input,sizeof request);
    const IOReturn status=adreno830_compute_hold(uint64_t(uintptr_t(this)),request.mhz_or_level,request.hold_ms);
    if(closing())adreno830_compute_hold_release(uint64_t(uintptr_t(this)));
    return status;
}
IOReturn AGXDeviceUserClient::action(OSObject *target,void *,IOExternalMethodArguments *arguments)
{
    AGXDeviceUserClient *connection=OSDynamicCast(AGXDeviceUserClient,target);
    if(!connection || !arguments)return kIOReturnBadArgument;
    return connection->run(arguments->selector,arguments->structureInput,arguments->structureInputSize,
        arguments->structureOutput,arguments->structureOutputSize);
}
/* W-133 (fix-v6-kernel-ool-submit-1224): a structure input that came out of line. XNU wires nothing and copies nothing for it: the
 * descriptor names the caller's range (is_io_connect_method, withAddressRange of the out-of-line input). Its length is bounded before
 * anything is wired (NativeAdrenoEntryOutOfLineLength), the pages are wired for the record's one read and completed after it, the header is
 * read once and decided on that copy, and the record itself is read once more, straight into the pin table's decoded arrays
 * (NativeAdrenoPinTable::prepare), whose own copy of the header alone fixes every count and the record's exact size: a caller that rewrites
 * its pages meanwhile changes only what the copy then validates. No kernel buffer of the record's size is allocated. */
IOReturn __attribute__((noinline)) AGXDeviceUserClient::outOfLine(uint32_t selector,IOExternalMethodArguments *arguments)
{
    IOMemoryDescriptor *descriptor=arguments->structureInputDescriptor;
    const uint64_t length=descriptor->getLength();
    if(!NativeAdrenoEntryOutOfLineLength(length))return entryRefused(NativeAdrenoEntryOolSize,kIOReturnBadArgument,selector,0,length);
    if(descriptor->prepare(kIODirectionOut)!=kIOReturnSuccess)
        return entryRefused(NativeAdrenoEntryOolRead,kIOReturnBadArgument,selector,0,length);
    uint32_t header[2]={};
    NativeAdrenoOutOfLineSpan record{};
    NativeAdrenoEntryCounter why=NativeAdrenoEntryOolRead;
    if(descriptor->readBytes(0,header,sizeof header)==sizeof header) {
        why=NativeAdrenoEntrySpan(selector,length,header,&record);
        if(header[0]==NativeAdrenoTunnelMagic)native_adreno_metal_diag.tunnel_calls=native_adreno_metal_diag.tunnel_calls+1;
        /* Selector 23 itself: the in-band Submit entry's scalar check, so the band a record falls in never changes the answer (a
         * tunneled record has none in band either). */
        else if(why==NativeAdrenoEntryNone && (arguments->scalarInputCount || arguments->scalarOutputCount))why=NativeAdrenoEntryShape;
    }
    IOReturn result=kIOReturnBadArgument;
    if(why==NativeAdrenoEntryNone) {
        const NativeAdrenoOutOfLineRecord source{descriptor,record.offset};
        result=run(NativeAdrenoMethodSubmitJob,nullptr,size_t(record.bytes),arguments->structureOutput,arguments->structureOutputSize,&source);
    }
    descriptor->complete(kIODirectionOut);
    if(why!=NativeAdrenoEntryNone)return entryRefused(why,result,selector,0,length);
    native_adreno_metal_diag.ext_status=uint32_t(result);
    return result;
}
/* A refusal at the entry, before the ABI method ran: its counter and, the first time per process, reason and status and then every
 * decade, the console line "gpu entry refused: <process>[<pid>] slot <n> selector <s> in <in-band bytes> ool <out-of-line bytes>:
 * <counter> -> <IOReturn>". */
IOReturn __attribute__((noinline)) AGXDeviceUserClient::entryRefused(NativeAdrenoEntryCounter why,IOReturn status,uint32_t selector,
    uint64_t in_band,uint64_t out_of_line)
{
    noteSubmitEntry(why);
    native_adreno_metal_diag.ext_status=uint32_t(status);
#ifdef ADRENO830_MACOS
    if(const uint32_t count=noteEvent(name_,EventEntry|uint32_t(why)<<8,uint32_t(status),proc_selfpid())) {
        char line[160];   /* one buffer, eventTail's text inline: the frame limit */
        const char *code=NativeAdrenoReturnName(status);
        snprintf(line,sizeof line,"entry refused: %s[%d] slot %u selector %u in %llu ool %llu: %s -> %#x (%s), %u times",name_,
            proc_selfpid(),slot_,selector,(unsigned long long)in_band,(unsigned long long)out_of_line,NativeAdrenoEntryCounterName(why),
            unsigned(status),code?code:"?",count);
        boot_progress_gpu_event(line);
    }
#else
    (void)selector;(void)in_band;(void)out_of_line;
#endif
    return status;
}
IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *,OSObject *target,void *reference)
{
    /* One entry per fixed-size ABI method; sizes are the exact wire records (each far below the in-band 4096 bytes). SubmitJob (23), the
     * one variable record, never reaches the table: NativeAdrenoEntryRouteOf sends it to run() in band and to outOfLine() out of line. */
    static const IOExternalMethodDispatch table[]={
        {&action,0,0,0,sizeof(NativeAdrenoAbiParams)},
        {&action,0,sizeof(NativeAdrenoAbiBoAlloc),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoMap),0,sizeof(NativeAdrenoAbiBoMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoFree),0,kIOUCVariableStructureSize},   /* no reply, or NativeAdrenoAbiBoFreeReply (dispatch) */
        {},   /* retired selector 5 */
        {&action,0,sizeof(NativeAdrenoAbiWaitFence),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiTimestamp)},
        {&action,0,0,0,sizeof(NativeAdrenoAbiStatus)},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,0},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,sizeof(NativeAdrenoAbiMetadata)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,sizeof(NativeAdrenoAbiQueueReply)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,0},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuMap),0,sizeof(NativeAdrenoAbiBoCpuMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuUnmap),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiDeviceInfo)},
        {&action,0,sizeof(NativeAdrenoAbiBoImport),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiPriority),0,0},
        {&action,0,sizeof(NativeAdrenoAbiNote),0,0},
        {},   /* retired selector 19 */
        {&action,0,sizeof(NativeAdrenoAbiSurfaceGenQuery),0,sizeof(NativeAdrenoAbiSurfaceGenReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoSetPurgeable),0,sizeof(NativeAdrenoAbiBoSetPurgeableReply)},
        {&action,0,0,0,sizeof(NativeAdrenoAbiTransientInfo)},
        {},   /* 23: SubmitJob, routed before the table (NativeAdrenoEntryRouteOf) */
        {&action,0,sizeof(NativeAdrenoAbiPerfCounters),0,sizeof(NativeAdrenoAbiPerfCountersReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoBind),0,0},
        {&action,0,sizeof(NativeAdrenoAbiComputeHold),0,0}};
    static_assert(sizeof(table)/sizeof(table[0])==NativeAdrenoMethodComputeHold && NativeAdrenoMethodSubmitJob==23,
                  "SubmitJob's slot stays empty; the optional PerfCounters (24), BoBind (25) and ComputeHold (26) end the table");
    native_adreno_metal_diag.ext_entries=native_adreno_metal_diag.ext_entries+1;
    if(selector<256)native_adreno_metal_diag.sel_bits[selector>>5]|=1u<<(selector&31);
    if(!arguments)return kIOReturnBadArgument;
    /* Tunnel. The sandbox resolves a filter policy for this class at open time and then admits only the selectors its profile lists,
     * so which selector numbers reach this object is decided outside the driver. A tunnel call carries the real ABI method in its
     * first eight bytes and may use ANY admitted selector: {magic, method, payload...} in, the method's exact output out. Method
     * 0xffffffff is a probe that only proves the selector was admitted. Out of line, the descriptor alone decides (NativeAdrenoEntry.h:
     * XNU then still passes a non-NULL structureInput, of size 0). */
    uint32_t method=selector;
    const NativeAdrenoEntryRoute route=NativeAdrenoEntryRouteOf(selector,arguments->structureInput,arguments->structureInputSize,
        arguments->structureInputDescriptor!=nullptr,&method);
    if(route==NativeAdrenoRouteOutOfLine)return outOfLine(selector,arguments);
    if(route==NativeAdrenoRouteProbe) {
        native_adreno_metal_diag.probes=native_adreno_metal_diag.probes+1;
        return kIOReturnSuccess;
    }
    if(route==NativeAdrenoRouteTunnel) {
        native_adreno_metal_diag.tunnel_calls=native_adreno_metal_diag.tunnel_calls+1;
        const IOReturn tunneled=run(method,reinterpret_cast<const uint8_t *>(arguments->structureInput)+NativeAdrenoTunnelHeaderBytes,
            arguments->structureInputSize-NativeAdrenoTunnelHeaderBytes,arguments->structureOutput,arguments->structureOutputSize);
        native_adreno_metal_diag.ext_status=uint32_t(tunneled);
        return tunneled;
    }
    native_adreno_metal_diag.ext_selector=selector;
    native_adreno_metal_diag.ext_in=arguments->structureInputSize;
    native_adreno_metal_diag.ext_out=arguments->structureOutputSize;
    if(route==NativeAdrenoRouteSubmit) {
        /* What the deleted table entry {action, 0, variable, 0, reply} checked through IOUserClient::externalMethod: no scalars (run()
         * checks the reply). That check reads no async port, so a wake port is admitted, in band and out of line alike (outOfLine). */
        if(arguments->scalarInputCount || arguments->scalarOutputCount)
            return entryRefused(NativeAdrenoEntryShape,kIOReturnBadArgument,selector,arguments->structureInputSize,0);
        const IOReturn result=run(NativeAdrenoMethodSubmitJob,arguments->structureInput,arguments->structureInputSize,
            arguments->structureOutput,arguments->structureOutputSize);
        native_adreno_metal_diag.ext_status=uint32_t(result);
        return result;
    }
    if(selector<1 || selector>sizeof(table)/sizeof(table[0]) || !table[selector-1].function)
        return entryRefused(NativeAdrenoEntrySelector,kIOReturnUnsupported,selector,arguments->structureInputSize,0);
    const IOReturn result=IOUserClient::externalMethod(selector,arguments,const_cast<IOExternalMethodDispatch *>(&table[selector-1]),
        target?target:this,reference);
    native_adreno_metal_diag.ext_status=uint32_t(result);
    return result;
}
/* Progress markers: open types 0x4147xxxx (xxxx nonzero) are not connections. The plugin sends one before and after each step so that a
 * sandbox that admits neither selectors nor mapping, or a crash, still leaves a trace of how far it got. Always kIOReturnUnsupported. */
static __attribute__((noinline)) IOReturn noteMarker(uint32_t value)
{
    const uint32_t slot=native_adreno_metal_diag.marks_total&15;
    /* Text stream into the rows table, two characters per marker: 0xC000|row starts a row. Not counted as markers. */
    if(value>=0x8000) {
        static unsigned row=48,length;
        if(value>=0xC000) {
            row=value&0x3f;length=0;
            if(row<48)memset(native_adreno_metal_rows[row],0,sizeof(native_adreno_metal_rows[row]));
            native_adreno_metal_rows_seq=native_adreno_metal_rows_seq+1;
        } else if(row<48) {
            const char pair[2]={char((value>>7)&0x7f),char(value&0x7f)};
            for(unsigned i=0;i<2;++i)if(pair[i] && length<sizeof(native_adreno_metal_rows[row])-1)native_adreno_metal_rows[row][length++]=pair[i];
        }
        return kIOReturnUnsupported;
    }
    if(value==NativeAdrenoMarkerDoorbell) {
        /* The mailbox doorbell: the server thread looks at the page now instead of at its next poll. */
#ifdef ADRENO830_MACOS
        __atomic_add_fetch(&gMailboxRings,1u,__ATOMIC_ACQ_REL);
#endif
        if(g.lock) {IOLockLock(g.lock);IOLockWakeup(g.lock,&gMailboxDoorbell,false);IOLockUnlock(g.lock);}
        return kIOReturnUnsupported;
    }
    if(value>=0x7000 && value<0x8000) {
        /* One character per marker into report2 (0x7fff starts a line) or report (0x7ffe): needs no connection, so the plugin's Turnip
         * watchdog can report while Turnip itself holds its connection slot. A line from a process other than the render server goes
         * to that process's own row (the render server rewrites report2 every ten seconds). */
        static uint32_t length;
        static char *line=native_adreno_metal_diag.report2;
        static_assert(sizeof(native_adreno_metal_diag.report)==sizeof(native_adreno_metal_diag.report2),"stream lines");
        if(value==0x7fff || value==0x7ffe) {
            line=value==0x7fff?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
            char who[20]={};
            proc_selfname(who,sizeof who);
            if(value==0x7fff && !isRenderServer(who,sizeof who)) {
                for(auto &entry:native_adreno_client_text) {
                    if(!entry.name[0]) strlcpy(entry.name,who,sizeof entry.name);
                    if(!strncmp(entry.name,who,sizeof entry.name)) {line=entry.text;break;}
                }
            }
            memset(line,0,sizeof(native_adreno_metal_diag.report2));length=0;
        }
        else if(value<0x7100 && length<sizeof(native_adreno_metal_diag.report2)-1) {line[length++]=char(value&0xff);line[length]=0;}
        return kIOReturnUnsupported;
    }
    native_adreno_metal_diag.marks[slot]=value;
    native_adreno_metal_diag.marks_total=native_adreno_metal_diag.marks_total+1;
    if(value==1) {
        memcpy(native_adreno_metal_diag.starter[2],native_adreno_metal_diag.starter[1],17);
        memcpy(native_adreno_metal_diag.starter[1],native_adreno_metal_diag.starter[0],17);
        proc_selfname(native_adreno_metal_diag.starter[0],17);
    }
    return kIOReturnUnsupported;
}
/* limit > 0 caps the connections ever granted to each process name (sheng-gpu-metal-opens): a plugin that crashes its host process on
 * every launch (the process respawns and loads it again) must not keep a system process in a crash loop. Concurrency is the other bound:
 * as many connections at a time as there are places (ARCHITECTURE 6.2). */
extern "C" IOReturn native_adreno_new_user_client(IOService *provider,task_t owningTask,void *securityID,uint32_t type,
    OSDictionary *properties,IOUserClient **handler,unsigned limit)
{
    if(handler)*handler=nullptr;
    if(!handler || !g.published)return kIOReturnNotReady;
#ifdef ADRENO830_MACOS
    if (owningTask != kernel_task && PianoGLSurfaceClient::handles(type))
        return PianoGLSurfaceClient::open(provider, owningTask, securityID, type, properties, handler);
#endif
    if((type>>16)==0x4147 && (type&0xffff))return noteMarker(type&0xffff);
    shiftName(native_adreno_metal_diag.opener);
    AGXDeviceUserClient *connection=new AGXDeviceUserClient;
    if(!connection)return kIOReturnNoMemory;
    if(!connection->initWithTask(owningTask,securityID,type,properties)) {
        connection->release();
        native_adreno_metal_diag.bad=native_adreno_metal_diag.bad+1;
        return kIOReturnNoResources;
    }
    /* memory policy A1: the opening task, referenced until free(); mount() hands it to the core for its client BOs */
    task_reference(owningTask);
    connection->setOwnerTask(owningTask);
    /* IOService::newUserClient attaches and starts what it creates (a client without a provider chain is also a reason for the sandbox to
     * refuse). Then the two sandbox gates IOServiceOpen would apply afterwards are run here for every opener and logged with the
     * process name and open type, so the boot page shows which processes the sandbox lets reach this class and with which type. */
    unsigned attach_state=0;
    if(provider) {
        const bool attached=connection->attach(provider);
        attach_state=attached?1:2;
        if(attached && !connection->start(provider)) {
            connection->detach(provider);
            attach_state=3;
        }
    }
    native_adreno_metal_diag.attach_status=attach_state;
    /* A refused open must leave nothing attached: the provider's child link kept every refused connection object for the rest of the boot
     * (the IOGPU library's type-1 opens, the per-name cap, no free slot, a lost device), and past 1019 children every IOService::attach
     * to the accelerator stalls 15 s, uninterruptibly, before it fails (XNU IOService::attach, kIOServiceBusyMax). */
    auto discard=[&]() {
        if(attach_state==1)connection->detach(provider);
        connection->release();
    };
    const uint32_t macf=uint32_t(mac_iokit_check_open(kauth_cred_get(),connection,type));
    uint32_t resolver=0xfeedfeed;
    if(gIOUCFilterCallbacks && gIOUCFilterCallbacks->io_filter_resolver) {
        io_filter_policy_t policy=0;
        const IOReturn resolved=gIOUCFilterCallbacks->io_filter_resolver(owningTask,connection,type,&policy);
        resolver=uint32_t(resolved);
        if(resolved==kIOReturnSuccess && policy && gIOUCFilterCallbacks->io_filter_release)gIOUCFilterCallbacks->io_filter_release(policy);
    }
    native_adreno_metal_diag.chk_type=type;
    native_adreno_metal_diag.chk_macf=macf;
    native_adreno_metal_diag.chk_res=resolver;
    {
        NativeAdrenoOpenRecord &record=native_adreno_open_log[native_adreno_open_log_count&7];
        proc_selfname(record.name,sizeof(record.name));
        record.type=type;record.macf=macf;record.res=resolver;record.attach=attach_state;record.foreign=type!=NativeAdrenoPluginOpenType;
        native_adreno_open_log_count=native_adreno_open_log_count+1;
    }
    if(type==NativeAdrenoHandoffOpenType) {
        connection->setHandoffOnly();
        *handler=connection;
        return kIOReturnSuccess;
    }
    /* Only the Adreno plugin's open (type NativeAdrenoPluginOpenType) is served. The original IOGPU library opens the accelerator with type 1
     * (and an API value in the upper bits) for an IOGPUDeviceUserClient, which this driver is not; refuse it cleanly. */
    if(type!=NativeAdrenoPluginOpenType) {
        discard();
        native_adreno_metal_diag.foreign_opens=native_adreno_metal_diag.foreign_opens+1;
        native_adreno_metal_diag.foreign_type=type;
        if((type&0xffffu)==0x4147)
            IOLog("PianoA830: GPU open refused: submit ABI %u required (client type %#x)\n",NativeAdrenoAbiVersion,type);
        return kIOReturnUnsupported;
    }
    /* The plugin's open types are granted by this driver: the grant is a property of the client object that the kernel's open path
     * (patches/xnu/native-adreno-sandbox-grant.patch) honours in place of the sandbox verdict. The verdict is still taken above and logged.
     * Which processes run the plugin at all is the plugin's allow-list (NativeAdrenoMetal.clients). */
    const bool kernel=owningTask==kernel_task;
    char opener[20]={};
    proc_selfname(opener,sizeof opener);
    if(!kernel && (macf || resolver!=uint32_t(kIOReturnSuccess))) {
        connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);
        native_adreno_metal_diag.grants=native_adreno_metal_diag.grants+1;
    }
    const char *why="mount";
    const IOReturn refusal=connection->mount(kernel,limit,why);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: a refused GPU open on the console, with why: the process then has no Metal device (Core Image no Metal context). */
    if(refusal && !kernel)
        if(const uint32_t count=noteEvent(opener,EventOpen,uint32_t(refusal))) {
            [&]() __attribute__((noinline)) {
                char tail[48],line[160];
                eventTail(tail,sizeof tail,refusal,count);
                snprintf(line,sizeof line,"open refused: %s[%d] -> %#x%s: %s",opener,proc_selfpid(),unsigned(refusal),tail,why);
                boot_progress_gpu_event(line);
            }();
        }
#endif
    /* The row is looked up again under each hold of g.lock: while it was free, another open may have been given this name's row (an
     * idle row without hangs, NativeAdrenoClientRecordFor). */
    if(refusal) {
        discard();
        native_adreno_metal_diag.busy=native_adreno_metal_diag.busy+1;
        IOLockLock(g.lock);
        NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(opener);
        if(record) {record->refused=record->refused+1;record->last_refusal=uint32_t(refusal);}
        IOLockUnlock(g.lock);
        return refusal;
    }
    IOLockLock(g.lock);
    NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(opener);
    if(record) {record->opens=record->opens+1;record->streak=record->streak+1;}
    IOLockUnlock(g.lock);
    native_adreno_metal_diag.opens=native_adreno_metal_diag.opens+1;
    *handler=connection;
    return kIOReturnSuccess;
}
extern "C" void native_adreno_note_property_read(const char *key)
{
    if(key && !strcmp(key,"MetalPluginName")) {
        proc_selfname(native_adreno_metal_diag.name_reader,17);
        native_adreno_metal_diag.name_reads=native_adreno_metal_diag.name_reads+1;
        char name[20]={};
        proc_selfname(name,sizeof name);
        /* Unlocked: the discovery runs at process start, a lost count is harmless and a row is claimed by its first byte. */
        for(auto &asker:native_adreno_metal_askers) {
            if(!asker.name[0]) {strlcpy(asker.name,name,sizeof asker.name);asker.reads=1;break;}
            if(!strncmp(asker.name,name,sizeof asker.name)) {asker.reads=asker.reads+1;break;}
        }
    }
    shiftName(native_adreno_metal_diag.reader);
    native_adreno_metal_diag.property_reads=native_adreno_metal_diag.property_reads+1;
}
IOReturn NativeAdrenoGpuPublished::newUserClient(task_t owningTask,void *securityID,UInt32 type,
    OSDictionary *properties,IOUserClient **handler)
{
    return native_adreno_new_user_client(this,owningTask,securityID,type,properties,handler,0);
}

/* ---- Device-level fault plumbing (NativeAdrenoStatus.h) ------------------------------------------------------------------------ */
#ifdef ADRENO830_MACOS
__attribute__((noinline)) static void logTerminatedFault(const A830SmmuFault &fault,const char *owner,uint32_t context,unsigned slot)
{
    static uint64_t nextLogUs;
    const uint64_t now=nowUs();
    if(now<nextLogUs)return;
    nextLogUs=now+1000000;
    char line[A830SmmuFaultLineBytes],source[NativeAdrenoUcheClientBytes];
    A830SmmuFaultLine(line,fault);
    NativeAdrenoFaultDetail detail{};
    detail.mid=uint8_t(fault.fsynr1&0xff);
    detail.uche=fault.ucheKnown;
    detail.uche_pf=fault.uche;
    NativeAdrenoUcheClientText(source,detail);
    IOLog("PianoA830: %s TERMINATE (%s) owner=%s ctx=%u slot=%u %s\n",line,
          fault.fsr&A830_SMMU_FSR_SS?"resume":"bank",owner,context,slot,source);
}
#endif
extern "C" void native_adreno_note_page_fault(const A830SmmuFault &fault)
{
    const uint64_t far=fault.far;
    bool attributed=false;
    char name[20]="unknown";
    const bool published=__atomic_load_n(&g.published,__ATOMIC_ACQUIRE);
    unsigned at=NativeAdrenoFaultNote(published?g.places.map():NativeAdrenoPlaceMap(),published?g.submit:nullptr,far,fault.ring,
        fault.completed,fault.issued,fault.sampled && !fault.polled,native_adreno_fault_attribution);
    uint32_t context=0;
    const bool fromWindow=at!=NativeAdrenoNoPlace;
    if(published) {
        IOLockLock(g.lock);
        if(!fromWindow && fault.sampled &&
           fault.recoveries==__atomic_load_n(&adreno830_status.recoveries,__ATOMIC_RELAXED))
            context=g.submit->singleInFlightContext(fault.ring,fault.completed,fault.issued,at);
        if(CoreBox *box=slotBox(at);box && (fromWindow || (context && box->core.context()==context))) {
            context=box->core.context();
            // GetStatus clients interpret a fault increment as context loss.
            if(!fault.terminated)box->status.noteFault();
            attributed=true;
            strlcpy(name,box->name,sizeof name);
        }
        IOLockUnlock(g.lock);
    }
    if(attributed) {
        native_adreno_fault_stats[0]=native_adreno_fault_stats[0]+1;native_adreno_fault_stats[6]=at;
        adreno830_status_add32(&adreno830_status.faults,1);
    } else {
        native_adreno_fault_stats[1]=native_adreno_fault_stats[1]+1;native_adreno_fault_stats[5]=uint32_t(far);
    }
#ifdef ADRENO830_MACOS
    if(fault.terminated) {
        logTerminatedFault(fault,name,context,at);
        return;
    }
    /* UniXNU-piano: the fault's address and whose window it is in, the first fault and then every decade (one key for every fault). */
    if(const uint32_t count=noteEvent("",EventFault,0)) {
        /* The jobs in flight against the window, so far (NativeAdrenoFaultNote's verdicts): alike / apart / undecided / polled. */
        char line[160];
        snprintf(line,sizeof line,"page fault at %#llx: %s%s (slot %u), %u fault%s so far; in flight alike %u apart %u undecided %u polled %u",
            (unsigned long long)far,attributed?name:"no client's window",attributed?"'s window":"",at,count,count==1?"":"s",
            native_adreno_fault_attribution[NativeAdrenoFaultAlike],native_adreno_fault_attribution[NativeAdrenoFaultApart],
            native_adreno_fault_attribution[NativeAdrenoFaultUndecided],native_adreno_fault_attribution[NativeAdrenoFaultPolled]);
        IOLog("PianoA830: %s\n",line);
        /* In nobody's window: is it a mapped address with its high word off by a few (a word lost or wrong in a command stream, or an IB
         * that crossed a multiple of 4 GiB), and whose? */
        if(!attributed && published)[&]() __attribute__((noinline)) {for(int k=-3;k<=3;++k) {
            const uint64_t probe=far+(uint64_t(int64_t(k))<<32);
            const unsigned owner=k?g.places.map().at(probe):unsigned(NativeAdrenoNoPlace);
            if(owner==NativeAdrenoNoPlace || !g.vm->handleAt(probe))continue;
            char who[20]="no connection";
            IOLockLock(g.lock);
            if(const CoreBox *box=slotBox(owner))strlcpy(who,box->name,sizeof who);
            IOLockUnlock(g.lock);
            IOLog("PianoA830: page fault at %#llx: %+d x 4 GiB = %#llx is mapped in slot %u (%s)\n",(unsigned long long)far,k,
                (unsigned long long)probe,owner,who);
        }}();
    }
#endif
}
/* Every connection and orphan, under g.lock. */
template<class F> static void forEachBox(F f)
{
    g.places.each([&](unsigned s,Places::Place &) {if(CoreBox *box=slotBox(s))f(s,box);});
    if(g.kernel_client && g.kernel_client->box())f(NativeAdrenoNoPlace,g.kernel_client->box());
    if(g.kernel_orphan)f(NativeAdrenoNoPlace,g.kernel_orphan);
}
extern "C" void native_adreno_device_lost(uint32_t reason)
{
    if(!reason)reason=A830ReasonHang;
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&g.gate.lost,&expected,reason,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;   /* already lost */
    if(A830Fence *fence=A830Fence::instance())fence->markLost();
    native_adreno_fault_stats[2]=native_adreno_fault_stats[2]+1;native_adreno_fault_stats[7]=reason;
    adreno830_status_add32(&adreno830_status.faults,1);
#ifdef ADRENO830_MACOS
    {
        /* Once per loss episode (the exchange above). */
        char line[160];
        snprintf(line,sizeof line,"DEVICE LOST (reason %u): GPU opens refused with %#x until a restart succeeds",
            unsigned(reason),unsigned(NativeAdrenoReturnNotResponding));
        boot_progress_gpu_event(line);
    }
#endif
    if(!g.published)return;
    IOLockLock(g.lock);
    forEachBox([](unsigned,CoreBox *box) {
        box->status.loseContext();
        g.submit->cancelContext(box->core.context());
    });
    /* Opens waiting for a recovery give up now. */
    IOLockWakeup(g.lock,&g.gate.recovering,false);
    IOLockUnlock(g.lock);
}
/* The hang charge of a recovery's culprit (native_adreno_hang_culprits, the name's row), under g.lock. */
static void chargeCulpritLocked(bool charge_culprit,uint32_t culprit,CoreBox *box)
{
    if(!charge_culprit)native_adreno_hang_culprits[4]=native_adreno_hang_culprits[4]+1;
    else if(culprit==UINT32_MAX)native_adreno_hang_culprits[2]=native_adreno_hang_culprits[2]+1;
    else {
        native_adreno_hang_culprits[3]=culprit;
#ifdef ADRENO830_MACOS
        if(box) {g.culpritPid=box->pid;strlcpy(g.culpritName,box->name,sizeof g.culpritName);}
#endif
        if(culprit && box && !isRenderServer(box->name,sizeof box->name)) {
            native_adreno_hang_culprits[0]=native_adreno_hang_culprits[0]+1;
            if(NativeAdrenoClientRecord *record=clientRecord(box->name))record->hangs=record->hangs+1;
        } else native_adreno_hang_culprits[1]=native_adreno_hang_culprits[1]+1;
    }
}
static void beginRecoveryGate()
{
    __atomic_store_n(&g.gate.recovering,1u,__ATOMIC_RELEASE);
    syncFencePageState();
    if(A830Fence *fence=A830Fence::instance())fence->wakeAll();
#ifdef ADRENO830_MACOS
    g.displayEpoch.beginReset();
    g.recoveryStartUs=nowUs();
    g.culpritName[0]=0;g.culpritPid=0;g.eventReplayed=g.eventRerun=0;
#endif
    native_adreno_fault_stats[3]=native_adreno_fault_stats[3]+1;
}
extern "C" void native_adreno_recovery_begin(void)
{
    beginRecoveryGate();
    /* From here no submission reaches a ring. Nobody is at fault yet: the plan, once the GPU stopped, knows the job the CP stood in. */
    if(g.published)(void)g.submit->halt();
}
extern "C" uint32_t native_adreno_recovery_plan(bool blame,uint32_t *replayed,uint32_t faulted_fence)
{
    *replayed=0;
    if(!g.published)return 0;
    if(A830Fence *fence=A830Fence::instance())fence->queueRestart();
    NativeAdrenoSubmitRewind done;
    (void)g.submit->rewind(blame && !lost(),&done,faulted_fence);   /* a GPU that comes back has no new fault to charge */
    IOLockLock(g.lock);
    CoreBox *culprit=nullptr;
    if(done.culprit_fence)forEachBox([&](unsigned,CoreBox *box) {
        if(box->core.context()==done.culprit_context)culprit=box;
    });
    chargeCulpritLocked(blame || done.culprit_fence,done.culprit_fence?done.culprit_range:UINT32_MAX,culprit);
    /* The culprit's queue is over, and the program goes on with its others: what its fences answer tells it, not its fault count. One
     * that does it again and again gets no more of the GPU. */
    if(culprit && !isRenderServer(culprit->name,sizeof culprit->name) && culprit->status.noteHang(nowUs())) {
        (void)g.submit->cancelContext(done.culprit_context);
        done.siblings=0;
    }
    *replayed=done.siblings+done.others;
#ifdef ADRENO830_MACOS
    g.eventRerun=done.rerun!=0;g.eventReplayed=*replayed;
#endif
    IOLockUnlock(g.lock);
    if(done.culprit_fence)adreno830_status_add32(&adreno830_status.faults,1);
    return done.skipped;
}
#ifdef ADRENO830_MACOS
extern "C" unsigned native_adreno_fault_hold(int pid,char *name)
{
    if(name)name[0]=0;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.lock || pid<=0)return 0;
    NativeAdrenoRanges ranges;
    unsigned connections=0;
    IOLockLock(g.lock);
    g.places.each([&](unsigned s,Places::Place &place) {
        const CoreBox *box=place.connection?place.connection->box():nullptr;
        if(!box || box->pid!=pid || !ranges.add(s))return;
        ++connections;
        if(name)strlcpy(name,box->name,20);
    });
    IOLockUnlock(g.lock);
    if(!connections || g.submit->armHold(ranges)!=kIOReturnSuccess)return 0;
    return connections;
}
#endif
#ifdef ADRENO830_MACOS
extern "C" void native_adreno_recovery_event(char *out,size_t capacity)
{
    if(!capacity)return;
    out[0]=0;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE))return;
    IOLockLock(g.lock);
    strlcpy(out,g.lastRecovery,capacity);
    IOLockUnlock(g.lock);
}

/* One coherent event for the sysctl. Bound unified logging even across fast client-exit resets. */
static void recordRecovery(bool recovered,uint8_t cause,const A830HangSnapshot *snapshot,unsigned reaped)
{
    const uint64_t now=nowUs();
    char far[32]="unknown";
    if(snapshot && snapshot->whenNs/1000>=g.recoveryStartUs && snapshot->cause==cause) {
        for(unsigned bank=0;bank<2;++bank)if(snapshot->smmuFsr[bank]) {
            snprintf(far,sizeof far,"cb%u/%#llx",2*bank,(unsigned long long)snapshot->smmuFar[bank]);
            break;
        }
    }
    static char line[sizeof g.lastRecovery]; // recovery_end has one owner
    IOLockLock(g.lock);
    snprintf(line,sizeof line,"GPU recovery event %u %s cause=%u reason=%u pid=%d name=%s far=%s us=%llu replayed=%u orphans_reaped=%u rerun=%u",
        ++g.eventSequence,recovered?"open":"lost",unsigned(cause),unsigned(A830Recovery::reasonOf(cause)),g.culpritPid,g.culpritName[0]?g.culpritName:"unknown",
        far,(unsigned long long)(now-g.recoveryStartUs),g.eventReplayed,reaped,g.eventRerun);
    strlcpy(g.lastRecovery,line,sizeof g.lastRecovery);
    if(now-g.logWindowUs>=60000000) {g.logWindowUs=now;g.windowLines=0;}
    const bool emit=g.windowLines<8;
    if(emit)++g.windowLines;
    IOLockUnlock(g.lock);
    if(emit)IOLog("PianoA830: %s\n",line);
}
#endif
extern "C" void native_adreno_recovery_end(bool recovered,uint8_t cause,const A830HangSnapshot *snapshot)
{
    if(!g.published) {
        if(!recovered)native_adreno_device_lost(A830Recovery::reasonOf(cause));
        else if(__atomic_exchange_n(&g.gate.lost,0u,__ATOMIC_ACQ_REL)) {
            if(A830Fence *fence=A830Fence::instance())fence->clearLost();
        }
#ifdef ADRENO830_MACOS
        if(recovered)g.displayEpoch.endReset(0);
#endif
        __atomic_store_n(&g.gate.recovering,0u,__ATOMIC_RELEASE);
        syncFencePageState();
        return;
    }
    if(!recovered) {
        native_adreno_device_lost(A830Recovery::reasonOf(cause));
        IOLockLock(g.lock);
        __atomic_store_n(&g.gate.recovering,0u,__ATOMIC_RELEASE);
        syncFencePageState();
        IOLockWakeup(g.lock,&g.gate.recovering,false);
        IOLockUnlock(g.lock);
#ifdef ADRENO830_MACOS
        recordRecovery(false,cause,snapshot,0);
#endif
        return;
    }
    native_adreno_fault_stats[4]=native_adreno_fault_stats[4]+1;
    IOLockLock(g.lock);
    forEachBox([](unsigned slot,CoreBox *box) {
        box->status.noteSuspend();
        const auto *client=slot!=NativeAdrenoNoPlace?g.places.connection(slot):g.kernel_client;
        if(client && !client->closing() && client->box()==box)box->status.revive();
    });
#ifdef ADRENO830_MACOS
    const uint64_t displaySequence=g.submit->line().issuedSequence();
    if(auto *table=__atomic_load_n(&native_adreno_surface_fence_table,__ATOMIC_ACQUIRE))
        table->recordRecovery(g.displayEpoch.read(),displaySequence);
#endif
    if(A830Fence *fence=A830Fence::instance())fence->noteFenceReset(g.submit->line().lastSubmitted());
    g.submit->resume();                                /* the jobs that wait go on the rings again */
#ifdef ADRENO830_MACOS
    g.displayEpoch.endReset(uint32_t(displaySequence));
#endif
    [[maybe_unused]] const unsigned reaped=g.gate.reopen([] {
        if(A830Fence *fence=A830Fence::instance())fence->clearLost();
    },reapOrphans);
    syncFencePageState();
    /* Those that wait for what was given up, and the look for a lost interrupt for what runs again. */
    if(A830Fence *fence=A830Fence::instance()) {fence->wakeAll();fence->submitted(g.submit->line().lastSubmitted());}
    IOLockWakeup(g.lock,&g.gate.recovering,false);
    IOLockUnlock(g.lock);
#ifdef ADRENO830_MACOS
    recordRecovery(true,cause,snapshot,reaped);
#endif
}
extern "C" void native_adreno_retire_completed(void)
{
    /* This thread call can run between the IRQ wake and the waiter's return. Keep the notice from A830Fence. */
    if(g.published && g.submit) {
        (void)g.submit->retireCompleted();
        AGXDeviceUserClient::reclaimRetired();
    }
}
/* Once a second (Adreno830Start's memory row on the DCVS thread). First the orphans: a closed connection whose jobs had not completed
 * within its 2 s teardown (or whose objects refused) is released as soon as that is possible, not only when a later open finds every
 * place taken; never during a recovery (its end reaps) or after a loss. Then
 * the figures of the MEM row: the client holding the most GPU memory (own BOs and imports) with its process name, every client's own
 * BOs outside the BO pool, and how many connections and orphans there are. Reads the cores' byte counters without their locks. */
extern "C" unsigned native_adreno_client_tick(Adreno830StatusClients *out)
{
    if(!out || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.lock)return 0;
#ifdef ADRENO830_MACOS
    native_adreno_pressure.tick([](uint32_t level,bool shortage) {return reclaimGpu(level,shortage);});
#endif
    AGXDeviceUserClient::reclaimRetired();   /* what a completion's pass could not reach: a taken lock, a display use */
    *out={};
    IOLockLock(g.lock);
    const bool orphans=anyOrphan();
    IOLockUnlock(g.lock);
    if(orphans && !recovering() && !lost()) {
        IOLockLock(g.lock);
        if(!recovering())reapOrphans();
        IOLockUnlock(g.lock);
    }
    /* A job that has the GPU for itself makes room for a moment, so one that cannot is found; one whose program is gone is ended. */
    if(!recovering() && !lost() && !g.submit->tick())(void)adreno830_recovery_client_exit();
    auto mib=[](uint64_t bytes) {const uint64_t m=(bytes+(1u<<20)-1)>>20;return uint32_t(m<UINT32_MAX?m:UINT32_MAX);};
    uint64_t top=0,top_imported=0,fallback=0;
    IOLockLock(g.lock);
    auto visit=[&](CoreBox *box,bool orphan) {
        if(orphan)++out->orphans;else ++out->clients;
        uint64_t pool=0,other=0,imported=0;
        box->core.usage(&pool,&other,&imported);
        fallback+=other;
        if(pool+other+imported>top) {
            top=pool+other+imported;top_imported=imported;out->top_orphan=orphan?1:0;
            strlcpy(out->top,box->name,sizeof out->top);
        }
    };
    uint32_t classes[Adreno830CallClasses];
    g.places.each([&](unsigned,Places::Place &place) {
        if(AGXDeviceUserClient *connection=place.connection) {
            CoreBox *box=connection->box();
            if(!box)return;
            visit(box,false);
            /* This second's busiest connection. */
            const uint32_t calls=connection->takeCalls(classes);
            if(calls>out->second_top_calls) {
                out->second_top_calls=calls;
                memcpy(out->second_classes,classes,sizeof classes);
                strlcpy(out->second_top,box->name,sizeof out->second_top);
            }
        } else visit(place.orphan,true);
    });
    if(g.kernel_client && g.kernel_client->box())visit(g.kernel_client->box(),false);
    if(g.kernel_orphan)visit(g.kernel_orphan,true);
#ifdef ADRENO830_MACOS
    /* Memory policy A1 (NativeAdrenoMemory.h, native_adreno_ownership; relaxed reads, no lock): the first client BO entry charged and
     * the first refused setOwnership are each one console event per boot, with the status that tells the refusals apart: 4 is
     * KERN_INVALID_ARGUMENT, the named entry is not fully owned (not created purgeable or ledger-tagged); kIOReturnUnsupported is
     * iokit_iomd_setownership_enabled=0 or no memory reference. The figures stay in the first row of machdep.piano_gpu_paged. */
    {
        static uint32_t ownershipSeen;
        const uint32_t charged=__atomic_load_n(&native_adreno_ownership[1],__ATOMIC_RELAXED)?1u:0u;
        const uint32_t refused=__atomic_load_n(&native_adreno_ownership[2],__ATOMIC_RELAXED)?2u:0u;
        if((charged|refused)&~ownershipSeen) {
            static char line[NativeAdrenoMapLineBytes];
            if(charged && !(ownershipSeen&1u)) {
                snprintf(line,sizeof line,"bo ownership (memory policy A1): client BO entries charged to their tasks, %lluM live",
                    (unsigned long long)(__atomic_load_n(&native_adreno_ownership[0],__ATOMIC_RELAXED)>>20));
                boot_progress_gpu_event(line);
            }
            if(refused && !(ownershipSeen&2u)) {
                const uint64_t status=__atomic_load_n(&native_adreno_ownership[3],__ATOMIC_RELAXED);
                snprintf(line,sizeof line,"bo ownership (memory policy A1): setOwnership refused, status %#llx, %llu calls: a refused BO "
                    "is not charged and is as before",(unsigned long long)status,
                    (unsigned long long)__atomic_load_n(&native_adreno_ownership[2],__ATOMIC_RELAXED));
                boot_progress_gpu_event(line);
                if(status==4) {
                    snprintf(line,sizeof line,"bo ownership: status 4 is KERN_INVALID_ARGUMENT, the BO's named entry is not fully owned "
                        "(not created purgeable or ledger-tagged)");
                    boot_progress_gpu_event(line);
                }
            }
            ownershipSeen|=charged|refused;
        }
    }
    /* UniXNU-piano: the live GPU connections (slot, process, MiB of own BOs and imports) on the console when the set changed, at most
     * every 10 s (this runs once a second): how many Metal clients a session has and who holds the GPU memory. */
    auto &entries=gTickEntries;
    unsigned listed=0;
    uint32_t signature=2166136261u;
    g.places.each([&](unsigned s,Places::Place &place) {
        CoreBox *box=place.connection?place.connection->box():nullptr;
        if(!box)return;
        uint64_t pool=0,other=0,imported=0;
        box->core.usage(&pool,&other,&imported);
        ClientEntry &e=entries[listed++];
        e.slot=s;e.mib=mib(pool+other+imported);
        strlcpy(e.name,box->name,sizeof e.name);
        box->core.mapUsage(&e.map);
        box->core.sizeUsage(&e.sizes);
        signature=(signature^s)*16777619u;
        for(const char *c=box->name;*c && c<box->name+sizeof box->name;++c)signature=(signature^uint8_t(*c))*16777619u;
    });
    const uint32_t peak=g.places.peak(),refused=g.places.refused();
#endif
    IOLockUnlock(g.lock);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (k27 0139): the GPU's row of machdep.piano_mem (package/include/PianoMem.h), from the byte counters the MEM row
     * reads: BO backing the driver owns that is neither parked nor volatile is active; the BO pool's and the imported bytes are
     * another's (the pool is not a lease, an import is charged to its maker) and are not in the row; the pages XNU emptied are
     * reclaimed; the client holding the most is the tick's top; tables: what the table budget holds (gTables, W-091). The
     * contiguous and refusal columns stay 0 until the shell counts them. Once a second, on this thread. */
    {
        const NativeAdrenoBackingTotals bt=NativeAdrenoMemory::backingTotals();
        const uint64_t owned=bt.mapped+bt.unmapped,quiet=bt.parked+bt.volatile_bytes;
        const uint64_t active=owned>quiet?owned-quiet:0;
        ledgerRow.client="gpu";
        ledgerRow.bytes[size_t(pianomem::State::Active)]=active;
        ledgerRow.bytes[size_t(pianomem::State::Parked)]=bt.parked;
        ledgerRow.bytes[size_t(pianomem::State::Volatile)]=bt.volatile_bytes;
        if(active>ledgerRow.peakActive)ledgerRow.peakActive=active;
        ledgerRow.reclaimed=bt.purged;
        ledgerRow.tables=gTables.inUse();
        ledgerRow.topBytes=top;
    }
#endif
#ifdef ADRENO830_MACOS
    {
        static uint32_t ticks,printedAt,printedSignature;
        ++ticks;
        if(signature!=printedSignature && (!printedAt || ticks-printedAt>=10)) {
            printedAt=ticks;printedSignature=signature;
            static char line[150];   /* the board's ring keeps 159 characters with its "gpu " */
            int at=snprintf(line,sizeof line,"clients %u (peak %u, refused for want of a place %u):",listed,peak,refused);
            for(unsigned i=0;i<listed && at>0;++i) {
                static char entry[40];
                const int length=snprintf(entry,sizeof entry," %u:%s %uM",entries[i].slot,entries[i].name,entries[i].mib);
                if(length<=0)break;
                if(size_t(at)+size_t(length)>=sizeof line-1) {
                    boot_progress_gpu_event(line);
                    at=snprintf(line,sizeof line,"clients (more):");
                }
                if(at>0 && size_t(at)+size_t(length)<sizeof line) {memcpy(line+at,entry,size_t(length)+1);at+=length;}
            }
            boot_progress_gpu_event(line);
        }
        /* 2026-11-12: the address space (NativeAdrenoMapLines.h): the VM's records and ranges, the pool and what is outside it, then
         * every connection's mappings against its window. Every 30 s while it changes, and at the tick after a refused BoMap. */
        static uint32_t vaAt;

        const bool due=__atomic_exchange_n(&native_adreno_va_due,0u,__ATOMIC_ACQ_REL)!=0;
        if(g.vm && listed && (due || (!vaAt || ticks-vaAt>=30))) {
            vaAt=ticks;
            uint32_t pool_mib=0,used_mib=0;
            NativeAdrenoMemory::usage(&pool_mib,&used_mib,nullptr);
            static char totals[NativeAdrenoMapLineBytes];
            NativeAdrenoVaTotalsLine(totals,sizeof totals,g.vm->objectCount(),NativeAdrenoVmMaxObjects,g.vm->spanCount(),
                g.vm->spanCapacity(),g.vm->mappedBytes()>>20,used_mib,pool_mib,mib(fallback));
            boot_progress_gpu_event(totals);
            const NativeAdrenoBackingTotals bt=NativeAdrenoMemory::backingTotals();
            snprintf(totals,sizeof totals,"bo memory: pool=%u/%uM owned-unmapped=%llu owned-mapped=%llu imports=%llu",used_mib,pool_mib,
                (unsigned long long)bt.unmapped,(unsigned long long)bt.mapped,(unsigned long long)bt.imports);
            boot_progress_gpu_event(totals);
            snprintf(totals,sizeof totals,"bo lifetime: kva-current=%llu kva-peak=%llu allocs=%llu frees=%llu range-hole=unavailable",
                (unsigned long long)(bt.mapped),
                (unsigned long long)(bt.mapped_peak),
                (unsigned long long)bt.allocs,(unsigned long long)bt.frees);
            boot_progress_gpu_event(totals);
            /* GPU-PAGED P0b (NativeAdrenoPoolBypass.h): BoAllocs by path, wiring, map times, TLB invalidations, while they move */
            if(NativeAdrenoBackingSummary(totals,sizeof totals)>0)boot_progress_gpu_event(totals);
            static char vaLine[NativeAdrenoMapLineBytes];
            int at=snprintf(vaLine,sizeof vaLine,"va/map:");
            for(unsigned i=0;i<listed && at>0;++i) {
                static char entry[64];
                const int length=NativeAdrenoVaClientEntry(entry,sizeof entry,entries[i].slot,entries[i].name,entries[i].map);
                if(length<=0)break;
                if(size_t(at)+size_t(length)>=sizeof vaLine-1) {
                    boot_progress_gpu_event(vaLine);
                    at=snprintf(vaLine,sizeof vaLine,"va/map (more):");
                }
                if(at>0 && size_t(at)+size_t(length)<sizeof vaLine) {memcpy(vaLine+at,entry,size_t(length)+1);at+=length;}
            }
            boot_progress_gpu_event(vaLine);
            /* 2026-11-12 (desk-dev): what a client of 128 MiB or more holds, by size (NativeAdrenoVaSizesLine). */
            for(unsigned i=0;i<listed;++i) {
                if(entries[i].mib<128)continue;
                static char sizes[NativeAdrenoMapLineBytes];
                if(NativeAdrenoVaSizesLine(sizes,sizeof sizes,entries[i].slot,entries[i].name,entries[i].sizes)>0)
                    boot_progress_gpu_event(sizes);
            }
        }
        /* UniXNU-piano (2026-11-23, GPU-PAGED P1, private P1-GATE.md): the paged VM's tick: the tables unmaps left empty are trimmed (one
         * TLBIASID + TLBSYNC, then the pages go back), the audit every piano-gpu-pt-audit seconds, and the `gpu pt:` lines with the va/map
         * cadence (every 30 s while they move, at once after a refused BoMap or a failed audit). */
        if(g.vm && g.vm->paged()) {
            if(!recovering() && vmAccessBegin()) {
                (void)g.vm->trimTables();
                vmAccessEnd();
            }
            static uint32_t auditAt,ptAt;
            static uint64_t ptSignature;
            bool failed=false;
            const uint32_t every=__atomic_load_n(&native_adreno_gpu_pt_audit_s,__ATOMIC_RELAXED);
            if(every && ticks-auditAt>=every) {auditAt=ticks;failed=g.vm->auditTables()!=kIOReturnSuccess;}
            static NativeAdrenoVmPagedStats ps;
            g.vm->pagedStats(&ps);
            const uint64_t pagedSignature=NativeAdrenoPagedSignature(ps);
            if(due || failed || (pagedSignature!=ptSignature && (!ptAt || ticks-ptAt>=30))) {
                ptAt=ticks;ptSignature=pagedSignature;
                for(unsigned row=1;row<=3;++row) {
                    static char line[NativeAdrenoMapLineBytes];
                    if(row==3 && !failed && !ps.audits)break;
                    if(NativeAdrenoPagedLine(row,ps,line,sizeof line)>0)boot_progress_gpu_event(line);
                }
            }
        }
    }
#endif
    static uint32_t callsSeen;
    const uint32_t calls=native_adreno_metal_diag.calls;
    out->second_calls=calls-callsSeen;callsSeen=calls;
    out->top_mib=mib(top);out->top_import_mib=mib(top_imported);out->fallback_mib=mib(fallback);
    /* The places' pressure and the fault attribution since the boot, for the ramoops meter line (M14 P0): plain counter reads. */
    out->peak_clients=g.places.peak();out->slot_refusals=g.places.refused();
    out->window_overflows=__atomic_load_n(&native_adreno_window_overflow[0],__ATOMIC_RELAXED);
    out->faults_alike=native_adreno_fault_attribution[NativeAdrenoFaultAlike];
    out->faults_apart=native_adreno_fault_attribution[NativeAdrenoFaultApart];
    out->faults_undecided=native_adreno_fault_attribution[NativeAdrenoFaultUndecided];
    out->faults_polled=native_adreno_fault_attribution[NativeAdrenoFaultPolled];
    /* The calls since the last tick (ARCHITECTURE 8.8): the status block folds them into the meter line's window. Without the meter nothing
     * is taken and the line has no call figures. */
    static uint64_t seen[NativeAdrenoVmKinds][2];
    if(NativeAdrenoKoptOn(NativeAdrenoKoptMeter))NativeAdrenoMeterTake(&out->calls,seen);
    return 1;
}

#ifdef ADRENO830_MACOS
/* ---- CPU locks of imported IOSurfaces (NativeAdrenoSurfaceSync.h) -------------------------------------------------------------- */
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired);   /* below */
static bool surfaceJobOver(uint32_t fence,bool *over)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || lost())return false;
    *over=!g.submit->line().open(fence);   /* over, or never given: left from before the sequence wrapped */
    return true;
}
static NativeAdrenoSurfaceJob lookAtSurfaceJob(uint32_t fence)
{
    return NativeAdrenoSurfaceLook(fence,g.displayEpoch,recovering,lost,surfaceJobOver);
}
static void sleepOnSurfaceJob(uint32_t fence,NativeAdrenoSurfaceJob seen)
{
    if(seen==NativeAdrenoSurfaceJob::running)if(A830Fence *events=A830Fence::instance()) {events->pause(fence);return;}
    uint64_t deadline=0;
    clock_interval_to_deadline(10,kMillisecondScale,&deadline);
    IOLockLock(g.lock);
    const bool closed=recovering();
    if(closed)IOLockSleepDeadline(g.lock,&g.gate.recovering,deadline,THREAD_UNINT);
    IOLockUnlock(g.lock);
    if(!closed)IOSleep(1);   /* the gate opened since the look, or another look is due at once */
}
static NativeAdrenoSurfaceProgress surfaceProgress(void)
{
    const A830Fence *events=A830Fence::instance();
    return {g.displayEpoch.read(),events?events->completed():0,adreno830_recovery_progress()};
}
static void surfaceWaitStalled(const NativeAdrenoSurfaceStalled &s)
{
    uint32_t issued=0,completed=0;
    (void)native_adreno_fences(&issued,&completed);
    IOLog("PianoA830: IOSurface %u waits for GPU job %u (written by pid %d), no progress for %llu ms (completed %u, issued %u, "
        "recovering %u)%s\n",s.surface_id,s.fence,s.writer,(unsigned long long)(s.stuck_us/1000),completed,issued,unsigned(recovering()),
        s.released?"; released without its pixels":"");
}
static const NativeAdrenoSurfaceWaiter surfaceWaiter={lookAtSurfaceJob,surfaceProgress,sleepOnSurfaceJob,nowUs,surfaceWaitStalled};
static IOSurfaceRoot *surfaceRoot()
{
    OSDictionary *matching=IOService::nameMatching("IOSurfaceRoot");
    /* Referenced for good: the root lives as long as the system. */
    IOService *root=matching?IOService::waitForMatchingService(matching,1000000000ull):nullptr;
    OSSafeReleaseNULL(matching);
    return reinterpret_cast<IOSurfaceRoot *>(root);
}
/* The accelerator, not the service it matched on: the registry ID a surface reports after a GPU write (IOSurfaceGetRegistryID) is that
 * of the device caches' key, and frameworks compare it with MTLDevice.registryID, which is the accelerator's. */
extern "C" IOReturn native_adreno_accelerator_start(IOService *accelerator)
{
    accelerator->retain();   /* for good: the device caches keep the pointer */
    const IOReturn status=NativeAdrenoSurfaceSyncStart(accelerator,surfaceRoot,&surfaceWaiter);
    if(status) {
        accelerator->release();
        boot_progress_gpu_event("no lock for IOSurface imports: they will be refused");
    }
    return status;
}
#endif
/* ---- Publication ------------------------------------------------------------------------------------------------------------- */
#ifdef ADRENO830_MACOS
__attribute__((noinline)) static void configureTransientOverlap(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,const uint32_t *pressure)
{
    // The old GPU wired-byte cap is retired. Budget against managed RAM and
    // the live mapping backend's capacity, including the fallback range table.
    constexpr uint64_t gpu_page_bytes=4096,leaf_table_bytes=512*gpu_page_bytes;
    const uint64_t gpu_bytes=vm->paged()?vm->tableCapacity()*leaf_table_bytes:vm->spanCapacity()*gpu_page_bytes;
    const uint64_t ram_bytes=max_mem/3;
    submit->configureTransientOverlap(gpu_bytes<ram_bytes?gpu_bytes:ram_bytes,pressure);
}
#endif
/* Publishes the service once. Everything passed in must outlive the system (the orchestrator keeps them in statics) and the VM, submit
 * object and ring must already be attached to the live GPU context. */
extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,A830Rings *rings,
    const NativeAdrenoRingClock *clock,const A830GpuClock *gpu_clock,const NativeAdrenoAbiDeviceInfo *info,
    uint32_t input_bits,uint32_t output_bits)
{
    if(g.published || !vm || !submit || !rings || !clock || !clock->now_us || input_bits<31 || input_bits>48 || output_bits<32 ||
        output_bits>48)return kIOReturnBadArgument;
    /* The places follow the aperture the DeviceInfo publishes (va_start + va_size), which is the GPU's whole input range on macOS. */
    const NativeAdrenoPlaceMap places(info?info->va_start+info->va_size:0);
    if(!places.count() || places.windowsEnd()>(UINT64_C(1)<<input_bits))return kIOReturnBadArgument;
    if(!g.lock)g.lock=IOLockAlloc();
    if(!g.ring_lock)g.ring_lock=IOLockAlloc();
    if(!g.memory_lock)g.memory_lock=IOLockAlloc();
    if(!g.retire_lock)g.retire_lock=IOLockAlloc();
    if(!g.lock || !g.ring_lock || !g.memory_lock || !g.retire_lock)return kIOReturnNoMemory;
    /* The table budget (W-091 review P1): a share of the memory XNU manages; then their registry's first block, and the directories of the
     * tables that grow with it (mount), all charged to it. */
    if(!gTables.most()) {gTables.note=noteTableRefusal;gTables.init(max_mem);gMemory.init(max_mem);}
    if(!g.places.prepared() && !g.places.prepare(places,&gTables))return kIOReturnNoMemory;
    if(!native_adreno_client_log.prepared() &&
       (!native_adreno_client_log.chargeTo(&gTables) || !native_adreno_client_log.prepare(places.count())))return kIOReturnNoMemory;
#ifdef ADRENO830_MACOS
    if(!g.handoff_lock)g.handoff_lock=IOLockAlloc();
    if(!g.handoff_lock)return kIOReturnNoMemory;
    if(!reclaimClients.prepared() && (!reclaimClients.chargeTo(&gTables) || !reclaimClients.prepare(places.count())))return kIOReturnNoMemory;
    if(!gTickEntries.prepared() && (!gTickEntries.chargeTo(&gTables) || !gTickEntries.prepare(places.count())))return kIOReturnNoMemory;
    PianoGLSurfaceClient::prepareBroker();
    if(!gEventLock)gEventLock=IOLockAlloc();   /* UniXNU-piano: the event lines' table; without it they are only not written */
#endif
    const NativeAdrenoSubmitLocks locks={nullptr,lockHook,unlockHook,placedHook};
    const IOReturn attached=submit->attachLocks(&locks);
    if(attached)return attached;
    /* UniXNU-piano (2026-11-22): the recovery's replay store (every job slot's packets), from the heap: in the kext's static data it found
     * no gap in the kext collection. Without it the recoveries fail every job in flight, as before (the plan line says so). */
    static uint32_t *replayStore;
    if(!replayStore)replayStore=static_cast<uint32_t *>(IOMallocData(NativeAdrenoSubmitReplayStoreWords*sizeof(uint32_t)));
    if(replayStore && submit->attachReplayStore(replayStore,NativeAdrenoSubmitReplayStoreWords)!=kIOReturnSuccess)replayStore=nullptr;
    /* The display's per-surface fences, from the heap for the same reason. Without it the display waits for the ring's newest fence. */
    if(!__atomic_load_n(&native_adreno_surface_fence_table,__ATOMIC_RELAXED)) {
        auto *table=static_cast<NativeAdrenoSurfaceFenceTable *>(IOMallocZero(sizeof(NativeAdrenoSurfaceFenceTable)));
        /* piano_gpu_busy is registered before S9, so its reader cannot rely on g.published. */
        __atomic_store_n(&native_adreno_surface_fence_table,table,__ATOMIC_RELEASE);
    }
    /* The VM's idle check asks which fences passed; the job references of holdJob keep a used buffer mapped. */
    vm->setFenceSource(&submit->line());
    vm->setPower({vmAccessBegin,vmAccessEnd,vmAsleep,vmDiscard});
    /* A whole page, so a client's mapping shows nothing else; direction Out, so the memory entry itself is read-only. */
    if(!gFencePage && (gFencePage=NativeAdrenoReadOnlyPages::make(PAGE_SIZE))) {
        if(A830Fence *fence=A830Fence::instance())
            fence->setFencePage(static_cast<NativeAdrenoAbiFencePage *>(gFencePage->getBytesNoCopy()),&g.gate.lost,&g.gate.recovering);
    }
    NativeAdrenoGpuPublished *service=new NativeAdrenoGpuPublished;
    if(!service || !service->init() || !service->attach(IOService::getPlatform())) {
        if(service)service->release();
        submit->attachLocks(nullptr);
        return kIOReturnNoMemory;
    }
    g.vm=vm;g.submit=submit;g.rings=rings;g.clock=*clock;g.gpu_clock=gpu_clock;g.info=info;
    g.input_bits=input_bits;g.output_bits=output_bits;g.service=service;
    submit->enableSurfaceGeneration();
    /* The VM's phase and kind counters count from here on (pagani-gpu-kopt bit 5): the clients' mappings, which is what they are for. */
    native_adreno_vm_now_us=NativeAdrenoKoptOn(NativeAdrenoKoptVmClock)?nowUs:nullptr;
    native_adreno_p0b_now_us=nowUs;   /* UniXNU-piano: GPU-PAGED P0b's figures (NativeAdrenoPoolBypass.h) are timed from here on */
    __atomic_store_n(&g.published,true,__ATOMIC_RELEASE);
    service->setName("NativeAdrenoGpu");
    service->setProperty("NativeAdrenoCoherentImports",(unsigned long long)native_adreno_coherent_imports(),32);
    service->setProperty(NativeAdrenoImportCleanKey,1ULL,32);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (W-091): the places, for a read-only check (ioreg; machdep.piano_gpu_places has the ones in use): how many the GPU
     * address space has, the end of the last window, an ordinary place's window and its per-object limit (Query's max_bo_bytes), in MiB,
     * and the GPU input size the clients get (Query's input_bits). */
    {
        const uint64_t window=places.window(1).bytes;
        const uint64_t object=window<NativeAdrenoMemoryMaxBytes?window:uint64_t(NativeAdrenoMemoryMaxBytes);
        service->setProperty("NativeAdrenoClientSlots",(unsigned long long)places.count(),32);
        service->setProperty("NativeAdrenoClientVaEndMiB",(unsigned long long)(places.windowsEnd()>>20),32);
        service->setProperty("NativeAdrenoClientWindowMiB",(unsigned long long)(window>>20),32);
        service->setProperty("NativeAdrenoClientObjectMiB",(unsigned long long)(object>>20),32);
        service->setProperty("NativeAdrenoClientInputBits",(unsigned long long)input_bits,32);
        /* one console line ("PianoA830: gpu places: ...") whatever the trace */
        static char line[200]; // single publisher
        snprintf(line,sizeof line,"places: at most %u connections, windows up to %llu MiB (input %u bits), ordinary window %llu MiB, "
            "per-object limit %llu MiB, WindowServer %llu MiB",places.count(),(unsigned long long)(places.windowsEnd()>>20),
            unsigned(input_bits),(unsigned long long)(window>>20),(unsigned long long)(object>>20),
            (unsigned long long)(places.window(0).bytes>>20));
        boot_progress_gpu_event(line);
    }
    /* UniXNU-piano (2026-11-24, BR1): the PCI-style identity Chrome's ANGLE and Dawn read from the accelerator's provider
     * (NativeAdrenoPciIdentity.h); before registerService, so the AGXAccelerator never exists without it. */
    {
        const NativeAdrenoPciBytes vendor=NativeAdrenoPciLe32(NativeAdrenoPciVendorQualcomm);
        if(OSData *data=OSData::withBytes(vendor.b,sizeof vendor.b)) {
            service->setProperty(NativeAdrenoPciVendorKey,data);
            data->release();
        }
        const uint32_t device_id=info?NativeAdrenoPciDeviceId(info->chip_id):0;
        const NativeAdrenoPciBytes device=NativeAdrenoPciLe32(device_id);
        if(OSData *data=device_id?OSData::withBytes(device.b,sizeof device.b):nullptr) {
            service->setProperty(NativeAdrenoPciDeviceKey,data);
            data->release();
        }
    }
#endif
#ifdef ADRENO830_MACOS
    // The published service and its VM have boot lifetime. The kernel's pressure pass calls the GPU once per arbitration class
    // (k27 0136): its cache step with the caches, its quiet connections' park with the background clients, the render server last.
    // Each says how much it released (k27 0139), and the GPU's row of machdep.piano_mem is registered with them.
    static const struct {piano_vm_pressure_bytes_fn fn;uint32_t cls;} handlers[]={
        {gpuCachePressure,PIANO_VM_PRESSURE_CLASS_CACHE},{gpuBackgroundPressure,PIANO_VM_PRESSURE_CLASS_BACKGROUND},
        {gpuRenderServerPressure,PIANO_VM_PRESSURE_CLASS_RENDER_SERVER}};
    bool pressure_available=false;
    for(const auto &handler:handlers) {
        if(piano_vm_pressure_register_bytes(handler.fn,nullptr,handler.cls)!=KERN_SUCCESS)
            boot_progress_gpu_event("GPU VM pressure handler registration failed");
        else pressure_available=true;   /* every registered class receives the same pressure level */
    }
    if(!pressure_available)NativeAdrenoMemory::setChunkedUser(false);
    configureTransientOverlap(vm,submit,pressure_available?&native_adreno_pressure.level:nullptr);
    ledgerRow.client="gpu";
    if(piano_mem_ledger_register(&ledgerRow)!=KERN_SUCCESS)boot_progress_gpu_event("GPU memory ledger row registration failed");
#endif
    service->registerService();
    return kIOReturnSuccess;
}
static uint64_t gLeaseIdle,gLeaseOpen,gLeaseBlocked,gLeaseBuilt,gLeaseRevoked,gLeaseRingUs,gLeaseRingMaxUs;   /* NativeAdrenoSubmitRetryInfo's lease_* */
/* machdep.piano_adreno_submit_retry (PianoA830.cpp): the per-reason Busy / retry counters and the transient state; zeros before
 * publish (g.submit is set once, before g.published, and never freed). */
extern "C" void native_adreno_submit_retry_stats(NativeAdrenoSubmitRetryInfo *out)
{
    *out={};
    if(__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) && g.submit)g.submit->retryInfo(*out);
    out->lease_idle=__atomic_load_n(&gLeaseIdle,__ATOMIC_RELAXED);
    out->lease_open=__atomic_load_n(&gLeaseOpen,__ATOMIC_RELAXED);
    out->lease_blocked=__atomic_load_n(&gLeaseBlocked,__ATOMIC_RELAXED);
    out->lease_built=__atomic_load_n(&gLeaseBuilt,__ATOMIC_RELAXED);
    out->lease_revoked=__atomic_load_n(&gLeaseRevoked,__ATOMIC_RELAXED);
    out->lease_ring_us=__atomic_load_n(&gLeaseRingUs,__ATOMIC_RELAXED);
    out->lease_ring_max_us=__atomic_load_n(&gLeaseRingMaxUs,__ATOMIC_RELAXED);
}
extern "C" void native_adreno_publish_status(const Adreno830Status *status)
{
    IOService *service=__atomic_load_n(&g.published,__ATOMIC_ACQUIRE)?g.service:nullptr;
    if(!service || !status)return;
    OSData *data=OSData::withBytes(status,sizeof(*status));
    if(!data)return;
    service->setProperty("Adreno830Status",data);
    data->release();
}
/* Copies at most Adreno830StatusRowMax characters of a NUL-terminated or full-length line. */
static void copyRow(char row[Adreno830StatusRowBytes],const char *text,size_t capacity)
{
    memset(row,0,Adreno830StatusRowBytes);
    size_t n=0;
    while(n<capacity && n<Adreno830StatusRowMax && text[n])++n;
    memcpy(row,text,n);
}
extern "C" unsigned native_adreno_report_rows(char rows[3][Adreno830StatusRowBytes])
{
    if(!rows)return 0;
    const NativeAdrenoMetalDiag &diag=native_adreno_metal_diag;
    /* Nothing reported and nobody opened: the diagnostic page stays. */
    if(!diag.reports && !diag.opens && !diag.report[0] && !diag.report2[0])return 0;
    copyRow(rows[0],diag.report[0]?diag.report:"-",sizeof diag.report);
    copyRow(rows[1],diag.report2[0]?diag.report2:"-",sizeof diag.report2);
    char line[Adreno830StatusRowBytes]={};
    snprintf(line,sizeof line,"CLI o%u c%u s%x NGP %u/%u/%u",diag.opens,diag.calls,diag.last_status,native_adreno_ngp_stats[0],
        native_adreno_ngp_stats[1],native_adreno_ngp_stats[2]);
    copyRow(rows[2],line,sizeof line);
    return 3;
}
extern "C" uint32_t native_adreno_coherent_imports(void)
{
    uint32_t level=NativeAdrenoVm::coherence();
    if(level>2)level=2;
    /* Level 2 is a promise about GPU-written imports and own BOs (the plugin skips their invalidates): only with CachedCoherent published. */
    if(level==2 && !(g.info && (g.info->flags&NativeAdrenoDeviceCachedCoherent)))level=1;
    return level;
}
extern "C" uint32_t native_adreno_publish_stats(uint32_t *closed)
{
    if(closed)*closed=g.closed;
    return g.opened;
}
extern "C" IOService *native_adreno_published_service()
{
    return g.service;
}
#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the fence rule of a display that reads the compositor's surface itself (NativeGopDisplay's CPU copy into
 * the GOP framebuffer; UniXNU Adreno740 NativeAdrenoPublish.cpp native_adreno_fences): WindowServer swaps a frame when its command
 * buffer is scheduled, not when the GPU finished it, so before copying the display waits until every fence handed out before the swap
 * arrived has retired. *submitted: the newest fence handed out; *retired: the newest with every one before it passed too, for the jobs of
 * different rings pass in any order. Fences are 32-bit sequence numbers: compare with
 * (int32_t)(retired - fence) >= 0. Lock-free (NativeAdrenoFenceLine), any thread context, no interrupt
 * handler; false before S9 published the GPU or after a global device loss (then nothing will retire: do not wait). */
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired)
{
    if(!submitted || !retired)return false;
    *submitted=*retired=0;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || lost())return false;
    *retired=g.submit->line().lowWater();
    *submitted=g.submit->lastSubmitted();   /* after it: never behind it */
    return true;
}
/* The same as 64-bit sequences. The reset serial excludes answers taken while a recovery sorts the jobs. */
extern "C" bool native_adreno_fence_sequence(uint64_t *issued,uint64_t *completed)
{
    if(!issued || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit)return false;
    const NativeAdrenoFenceLine &line=g.submit->line();
    if(!completed) {   /* PROGRAM needs only the issued watermark, even during a reset. */
        *issued=line.issuedSequence();
        return true;
    }
    if(lost())return false;
    const auto reset=g.displayEpoch.read();
    if((reset&1u) || recovering() || g.rings->failed())return false;
    *completed=line.passedSequence();
    *issued=line.issuedSequence();
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return reset==g.displayEpoch.read() && !lost() && !g.rings->failed();
}

/* Whether that one job is over, whatever older ones on other rings still do; a job that a recovery or its client gave up is over, too.
 * It says nothing about a buffer: another job may write it as well, and only a lease asks them all (displayLeaseBlocker). false: no
 * answer now, for the reasons above. */
extern "C" bool native_adreno_job_over(uint64_t sequence,bool *over)
{
    *over=false;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || lost())return false;
    const auto reset=g.displayEpoch.read();
    if((reset&1u) || recovering() || g.rings->failed())return false;
    const bool passed=g.submit->line().passedAt(sequence);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if(reset!=g.displayEpoch.read() || lost() || g.rings->failed())return false;
    *over=passed;
    return true;
}

/* UniXNU-piano (2026-12-15, per-surface GPU fence; NativeAdrenoSurfaceFence.h): the fence of the work that wrote ONE surface, not of
 * everything the ring handed out. `firstPa` is the physical address of the surface's first page (the display's own view of the
 * pages WindowServer renders into). On success the reply carries 64-bit issued and retired sequences, and
 * target: the newest fence of a submit that declared a write to that page, raised to the newest unmanifested submit (one that
 * declared no or an incomplete write set), matched=1; a page the table never saw answers target=global, matched=0.
 * retired is the newest fence with every one before it over, for the table knows a page's newest writer alone: an older one can still run on
 * another ring. NativeAdrenoAbiFenceDiscarded: the writer or the target was given up, and no retirement makes the page whole.
 * kIOReturnNotReady before S9, after device loss and during recovery. Takes the ring lock only when a job of that age was given up. */
extern "C" IOReturn native_adreno_surface_fences(uint64_t firstPa,NativeAdrenoSurfaceFenceReply *reply)
{
    if(!reply)return kIOReturnBadArgument;
    *reply={};
    if(!native_adreno_fence_sequence(&reply->global,&reply->retired))return kIOReturnNotReady;
    NativeAdrenoSurfaceFenceQuery(__atomic_load_n(&native_adreno_surface_fence_table,__ATOMIC_ACQUIRE),firstPa,reply->global,reply);
    return reply->matched && (g.submit->discarded(reply->writer) || g.submit->discarded(reply->target))?NativeAdrenoAbiFenceDiscarded:
        kIOReturnSuccess;
}
/* A whole-ring barrier for the display copy worker and lease acquisition.
 * The surface-ready event still belongs to IOMFB. */
enum class DisplayFenceSample {
    ok, unpublished, reset, recovering, lost, poisoned, unreadable, resetChanged, producerChanged, count
};

static DisplayFenceSample sampleDisplayFence(pianodisplay::Fence *out)
{
    using R=DisplayFenceSample;
    if(!out || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE))return R::unpublished;
    const auto producer=g.displayProducer.read();
    const auto serial=g.displayEpoch.read();
    if(serial&1u)return R::reset;
    if(recovering())return R::recovering;
    if(lost())return R::lost;
    if(g.rings->failed())return R::poisoned;
    const auto floor=g.displayEpoch.readFloor();
    uint32_t issued,completed;
    if(!native_adreno_fences(&issued,&completed))return R::unreadable;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if(serial!=g.displayEpoch.read())return R::resetChanged;
    if(producer!=g.displayProducer.read())return R::producerChanged;
    if(recovering())return R::recovering;
    if(lost())return R::lost;
    if(g.rings->failed())return R::poisoned;
    *out={serial,producer,floor,issued,completed};
    return R::ok;
}

extern "C" bool native_adreno_display_fence(pianodisplay::Fence *out)
{
    return sampleDisplayFence(out)==DisplayFenceSample::ok;
}

class IOSurface;
uint32_t ioSurfaceUnlockSeed(const IOSurface *) __asm("__ZNK9IOSurface13getUnlockSeedEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");

using LeaseFailure=pianodisplay::LeaseFailure;

// The same sampler runs before prepare, under the ring lock, and during
// final validation. Each group has one field for each sampler failure.
static LeaseFailure leaseFenceFailure(pianodisplay::Fence &out,LeaseFailure first)
{
    using F=LeaseFailure;
    constexpr unsigned reasons=unsigned(DisplayFenceSample::count)-1;
    static_assert(unsigned(F::preRingBusy)-unsigned(F::preFenceUnpublished)==reasons);
    static_assert(unsigned(F::lockedRingBusy)-unsigned(F::lockedFenceUnpublished)==reasons);
    static_assert(unsigned(F::finalProducer)-unsigned(F::finalFenceUnpublished)==reasons);
    const auto sample=sampleDisplayFence(&out);
    return sample==DisplayFenceSample::ok ? F::none : F(unsigned(first)+unsigned(sample)-1);
}

/* piano-gpu-lease (2): a lease asks each unfinished job whether it may write the display's buffer
 * (NativeAdrenoSubmit::displayLeaseBlocker) instead of for a ring with nothing on it. WindowServer's next frame, in another
 * buffer, is on the ring for most of every busy refresh: 73 of 74 frames copied for it on piano (2026-12-30), each a
 * 100-340 ms gap. 0: the ring has to be idle, as before.
 * 2 holds Ring for that question alone (takeLease); 1 and 0 hold it while the buffer's pages are checked, too. */
enum : uint32_t {LeaseIdleRing,LeasePerBuffer,LeaseShortRing};
static uint32_t leaseMode()
{
    static uint32_t known;   /* 0: not read yet; else the value + 1 */
    uint32_t value=__atomic_load_n(&known,__ATOMIC_RELAXED);
    if(!value) {
        uint32_t given=LeaseShortRing;
        PE_parse_boot_argn("piano-gpu-lease",&given,sizeof given);
        value=(given<LeaseShortRing?given:uint32_t(LeaseShortRing))+1;
        __atomic_store_n(&known,value,__ATOMIC_RELAXED);
    }
    return value-1;
}
/* While a lease holds Ring, every submission waits. */
struct LeaseRingTime {
    const uint64_t from=nowUs();
    ~LeaseRingTime()
    {
        const uint64_t us=nowUs()-from;
        __atomic_fetch_add(&gLeaseRingUs,us,__ATOMIC_RELAXED);
        uint64_t most=__atomic_load_n(&gLeaseRingMaxUs,__ATOMIC_RELAXED);
        while(us>most && !__atomic_compare_exchange_n(&gLeaseRingMaxUs,&most,us,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
};
class NativeAdrenoDisplayLease final : public OSObject {
    OSDeclareDefaultStructors(NativeAdrenoDisplayLease);
    OSObject *surface_=nullptr;
    IOMemoryDescriptor *memory_=nullptr;
    NativeAdrenoMemory *bo_=nullptr;
    NativeAdrenoVm *vm_=nullptr;
    uint32_t seed_=0;
    pianodisplay::Fence producer_{};
    bool prepared_=false,idle_=false;   /* idle_: nothing was unfinished when the lease was cleared */
    IODirection direction_=kIODirectionNone;

    LeaseFailure surfaceFailure(LeaseFailure type,LeaseFailure memory,LeaseFailure seed) const
    {
        const auto *io=reinterpret_cast<const IOSurface *>(surface_->metaCast("IOSurface"));
        if(!io)return type;
        if(ioSurfaceMemory(io)!=memory_)return memory;
        return ioSurfaceUnlockSeed(io)==seed_ ? LeaseFailure::none : seed;
    }

    void free() override
    {
        if(prepared_)memory_->complete(direction_);
        if(memory_)memory_->release();
        if(surface_)surface_->release();
        if(bo_)vm_->endDisplayLease(bo_);
        OSObject::free();
    }

    /* takeLease's steps for this frame. */
    struct Steps {
        NativeAdrenoDisplayLease &lease;
        pianodisplay::LeaseDiagnostic &diagnostic;
        uint64_t &blocker;
        uint64_t handle=0,page=0;

        bool names() {return lease.vm_->displayLeaseCandidate(lease.memory_,&handle,&page);}
        LeaseFailure clear()
        {
            using F=LeaseFailure;
            NativeAdrenoSubmitGuard ring(g.submit,NativeAdrenoSubmitLockRing);
            const LeaseRingTime held{};
            pianodisplay::Fence now;
            if(const auto reason=leaseFenceFailure(now,F::lockedFenceUnpublished);reason!=F::none)return reason;
            if(const auto reason=adrenodisplay::coverageFailure(now,lease.producer_,F::lockedProducer,F::lockedCoverage);reason!=F::none) {
                if(reason==F::lockedCoverage)blocker=uint32_t(lease.producer_.issued);
                return reason;
            }
            lease.idle_=now.completed==now.issued;
            const uint64_t blocking=lease.idle_?0:g.submit->displayLeaseBlocker(handle,page,
                __atomic_load_n(&native_adreno_surface_fence_table,__ATOMIC_ACQUIRE));
            if(blocking) {
                blocker=blocking;
                __atomic_fetch_add(&gLeaseBlocked,1,__ATOMIC_RELAXED);
                return F::lockedRingBusy;
            }
            return F::none;
        }
        LeaseFailure begin()
        {
            __atomic_fetch_add(&gLeaseBuilt,1,__ATOMIC_RELAXED);
            lease.bo_=lease.vm_->beginDisplayLease(lease.memory_,&diagnostic);
            if(!lease.bo_)return diagnostic.failure;
            return lease.vm_->displayLeaseNames(lease.bo_,&handle,&page)?LeaseFailure::none:LeaseFailure::finalNoBuffer;
        }
        void end()
        {
            __atomic_fetch_add(&gLeaseRevoked,1,__ATOMIC_RELAXED);
            lease.vm_->endDisplayLease(lease.bo_);
            lease.bo_=nullptr;
        }
    };

public:
    LeaseFailure acquire(const PianoDpuDirectRequest &r,pianodisplay::LeaseDiagnostic &diagnostic,uint64_t &blocker)
    {
        using F=LeaseFailure;
        if(!OSObject::init())return F::initialization;
        surface_=static_cast<OSObject *>(r.flip.surface);
        surface_->retain();
        memory_=OSDynamicCast(IOMemoryDescriptor,static_cast<OSObject *>(r.flip.memory));
        if(!memory_)return F::descriptorType;
        memory_->retain();
        seed_=r.seed;
        producer_=r.producer;
        const auto length=memory_->getLength();
        using namespace pianodpu::smmu;
        if(!length)return F::lengthZero;
        if(length&4095)return F::lengthAlign;
        if(length>(kSlotPages-kGuardPages)*4096u)return F::lengthLimit;
        if(const auto reason=surfaceFailure(F::initialSurface,F::initialMemory,F::initialSeed);reason!=F::none)
            return reason;
        const IODirection shared=memory_->getDirection();
        const PianoPrepared how=pianoPrepareSurface([&](bool readOnly) {
            return memory_->prepare(readOnly?kIODirectionOut:shared)==kIOReturnSuccess;
        });
        prepared_=how!=pianoPrepareNone;
        direction_=how==pianoPrepareReadOnly?kIODirectionOut:shared;
        if(!prepared_)return F::prepare;
        if(const auto reason=surfaceFailure(F::preparedSurface,F::preparedMemory,F::preparedSeed);reason!=F::none)
            return reason;
        vm_=g.vm;
        const uint32_t mode=leaseMode();
        if(mode==LeaseShortRing)return adrenodisplay::takeLease(Steps{*this,diagnostic,blocker});
        NativeAdrenoSubmitGuard ring(g.submit,NativeAdrenoSubmitLockRing);
        const LeaseRingTime held{};
        pianodisplay::Fence now;
        if(const auto reason=leaseFenceFailure(now,F::lockedFenceUnpublished);reason!=F::none)return reason;
        const bool each=mode==LeasePerBuffer;
        if(const auto reason=each?adrenodisplay::coverageFailure(now,producer_,F::lockedProducer,F::lockedCoverage):
                adrenodisplay::acquireFenceFailure(now,producer_,F::lockedRingBusy,F::lockedProducer,F::lockedCoverage);
            reason!=F::none)return reason;
        __atomic_fetch_add(&gLeaseBuilt,1,__ATOMIC_RELAXED);
        bo_=vm_->beginDisplayLease(memory_,&diagnostic);
        if(!bo_)return diagnostic.failure;
        idle_=now.completed==now.issued;
        if(idle_)return F::none;
        /* The lease stands and Ring is held: work submitted from here on meets it. What is unfinished has to answer the same. */
        uint64_t handle=0,page=0;
        const uint64_t blocking=vm_->displayLeaseNames(bo_,&handle,&page)?g.submit->displayLeaseBlocker(handle,page,
            __atomic_load_n(&native_adreno_surface_fence_table,__ATOMIC_ACQUIRE)):g.submit->line().issuedSequence();
        if(!blocking)return F::none;
        __atomic_fetch_add(&gLeaseRevoked,1,__ATOMIC_RELAXED);
        vm_->endDisplayLease(bo_);
        bo_=nullptr;
        blocker=blocking;
        __atomic_fetch_add(&gLeaseBlocked,1,__ATOMIC_RELAXED);
        return F::lockedRingBusy;
    }

    bool besideWork() const {return !idle_;}

    LeaseFailure effectiveFailure(const PianoDpuDirectRequest *r) const
    {
        using F=LeaseFailure;
        if(r && (r->flip.surface!=surface_ || r->flip.memory!=memory_ || r->seed!=seed_ ||
                 r->producer.reset!=producer_.reset || r->producer.producer!=producer_.producer ||
                 r->producer.issued!=producer_.issued))return F::finalRequest;
        if(!bo_)return F::finalNoBuffer;
        if(!bo_->displayLease().effective())return F::finalRetiring;
        if(const auto reason=surfaceFailure(F::finalSurface,F::finalMemory,F::finalSeed);reason!=F::none)
            return reason;
        pianodisplay::Fence now;
        if(const auto reason=leaseFenceFailure(now,F::finalFenceUnpublished);reason!=F::none)return reason;
        return adrenodisplay::coverageFailure(now,producer_,F::finalProducer,F::finalCoverage);
    }
};
OSDefineMetaClassAndStructors(NativeAdrenoDisplayLease,OSObject)

/* blocker (optional): what the refusal waits for, where a later try can succeed once it passed, else 0. lockedRingBusy: the sequence of
 * the newest job that may write the buffer (that job alone, native_adreno_job_over). preRingBusy, preCoverage, lockedCoverage: a fence,
 * with all before it. */
extern "C" bool native_adreno_display_lease(PianoDpuDirectRequest *r,pianodisplay::LeaseDiagnostic *out,uint64_t *blocker)
{
    using F=LeaseFailure;
    pianodisplay::LeaseDiagnostic diagnostic;
    uint64_t waits=0;
    const auto acquire=[&]() -> F {
        if(!r)return F::requestNull;
        if(const auto reason=pianoDpuLeaseRequestFailure(*r);reason!=F::none)return reason;
        pianodisplay::Fence now;
        if(const auto reason=leaseFenceFailure(now,F::preFenceUnpublished);reason!=F::none)return reason;
        if(const auto reason=leaseMode()?adrenodisplay::coverageFailure(now,r->producer,F::preProducer,F::preCoverage):
                adrenodisplay::acquireFenceFailure(now,r->producer,F::preRingBusy,F::preProducer,F::preCoverage);
            reason!=F::none) {
            waits=reason==F::preRingBusy?uint32_t(now.issued):reason==F::preCoverage?uint32_t(r->producer.issued):0;
            return reason;
        }
        auto *lease=new NativeAdrenoDisplayLease;
        if(!lease)return F::allocation;
        auto reason=lease->acquire(*r,diagnostic,waits);
        if(reason==F::none) {
            /* A writer that met the lease before it was cleared has marked it: it goes again, and is not one the display got. */
            reason=lease->effectiveFailure(r);
            uint64_t &count=reason!=F::none?gLeaseRevoked:lease->besideWork()?gLeaseOpen:gLeaseIdle;
            __atomic_fetch_add(&count,1,__ATOMIC_RELAXED);
        }
        if(reason!=F::none) {
            lease->release();
            return reason;
        }
        r->lease=lease;
        return F::none;
    };
    diagnostic.failure=acquire();
    if(out)*out=diagnostic;
    if(blocker)*blocker=waits;
    return diagnostic.failure==F::none;
}

extern "C" bool native_adreno_display_lease_current(OSObject *object,const PianoDpuDirectRequest *r)
{
    const auto *lease=OSDynamicCast(NativeAdrenoDisplayLease,object);
    return lease && lease->effectiveFailure(r)==LeaseFailure::none;
}
/* UniXNU-piano (gpu-gap A, 20261130-ui-perf/ANALYSIS.md): the display's fence wait on the completion event instead of its
 * 1 ms poll (NativeGopDisplay's GopFence wait; PianoA830::callPlatformFunction "native-adreno-fence-event-wait"). seq /
 * timeout_ns as A830Fence::waitNs takes them: kIOReturnSuccess once the GPU retired seq (the fence interrupt's wakeup or
 * already passed), kIOReturnTimeout when the budget passed without it, kIOReturnUnsupported before the fence started (the
 * switch that also answered it is gone, W-025). Thread context only (blocks on the fence event); no MMIO, no lock. */
extern "C" IOReturn native_adreno_fence_event_wait(uint32_t seq,uint64_t timeout_ns,pianodisplay::FenceWake *wake)
{
    A830Fence *fence=A830Fence::instance();
    if(!fence)return kIOReturnUnsupported;
    A830WaitStats stats{};
    const IOReturn result=fence->waitNs(seq,timeout_ns,&stats);
    if(wake && result==kIOReturnSuccess) {
        using pianodisplay::FenceWake;
        *wake=stats.late?FenceWake::Slice:stats.woken?FenceWake::Event:FenceWake::Ready;
    }
    return result;
}
extern "C" IOReturn native_adreno_display_fence_watch(uint32_t seq,uint64_t timeout_ns,pianodisplay::FenceWake *wake)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || recovering() || lost())return kIOReturnNotReady;
    A830Fence *const fence=A830Fence::instance();
    return fence?fence->watchDisplay(seq,timeout_ns,wake):kIOReturnUnsupported;
}
/* UniXNU-piano (macOS 27): the hang verdict's snapshot (A830Recovery::capture plus the orchestrator's CP pipe and SMMU registers) as
 * three console lines, what a hang after login has to be read from: the cause, the fences, the ring pointers, where BR's IB1/IB2 stood,
 * the pipes' fault and protect status and the GPU bank's last fault. Once per recovery or loss (A830Recovery: two recoveries a minute). */
extern "C" void native_adreno_note_hang_snapshot(const A830HangSnapshot *s)
{
    if(!s)return;
    static char line[150]; // serialized recovery worker
    snprintf(line,sizeof line,"hang snapshot 1/3: %s (detail %#llx), fence %u of %u submitted, RBBM %08x/%08x INT0 %08x, CX %s GX %s",
        A830FaultCauseName(s->cause),(unsigned long long)s->detail,s->fence,s->lastSubmitted,
        s->rbbmStatus,s->rbbmStatus1,s->int0Status,s->cxOn?"on":"off",s->gxOn?"on":"off");
    boot_progress_gpu_event(line);
    snprintf(line,sizeof line,"hang snapshot 2/3: RPTR %u WPTR %u, BR IB1 %#llx+%u IB2 %#llx+%u, RL error %08x %08x",s->cpRptr,s->cpWptr,
        (unsigned long long)s->ib1Base,s->ib1Rem,(unsigned long long)s->ib2Base,s->ib2Rem,s->cpRlError[0],s->cpRlError[1]);
    boot_progress_gpu_event(line);
    snprintf(line,sizeof line,"hang snapshot 3/3: BR hw %08x int %08x pipe %08x prot %08x, BV hw %08x int %08x, GPU bank FSR %08x FAR %#llx",
        s->pipeHwFault[0],s->pipeIntStatus[0],s->pipeStatus[0],s->pipeProtect[0],s->pipeHwFault[1],s->pipeIntStatus[1],s->smmuFsr[0],
        (unsigned long long)s->smmuFar[0]);
    boot_progress_gpu_event(line);
    /* 2026-11-21 (WS-CRASH-WALLPAPER.md): whose windows the IB1, IB2 and FAR are in, and who holds a window now ("-": a window nobody
     * holds), so a fault in a window with no client names the reference's owner. */
    {
        const uint64_t at[3]={s->ib1Base,s->ib2Base,s->smmuFar[0]};
        unsigned slot[3];
        char who[3][20];
        /* try only: the recovery may run while a thread holds g.lock and waits on it; without the lock no names (\"?\") */
        const bool locked=IOLockTryLock(g.lock);
        for(unsigned i=0;i<3;++i) {
            slot[i]=g.places.map().at(at[i]);
            const CoreBox *box=locked?slotBox(slot[i]):nullptr;
            strlcpy(who[i],box?box->name:!locked?"?":slot[i]!=NativeAdrenoNoPlace?"-":"kernel/none",sizeof who[i]);
        }
        int used=snprintf(line,sizeof line,"hang snapshot slots: IB1 %d %s, IB2 %d %s, FAR %d %s; held:",int(slot[0]),who[0],int(slot[1]),
            who[1],int(slot[2]),who[2]);
        if(locked)g.places.each([&](unsigned held,Places::Place &) {
            if(used<=0 || size_t(used)>=sizeof line)return;
            if(const CoreBox *box=slotBox(held))used+=snprintf(line+used,sizeof line-size_t(used)," %u:%.10s",held,box->name);
        });
        if(locked)IOLockUnlock(g.lock);
    }
    boot_progress_gpu_event(line);
}
/* UniXNU-piano (2026-11-21, 20261121-ws-crash CROSS-WINDOW.txt 4(a) D2): a CB0 fault's detail, at the bottom half that found it (after its
 * "fault cb0" line; the first A830SmmuFaultLines of a boot, NativeAdrenoStatus.h), in "fault detail <n>/<lines>:" lines: the fences and
 * whose jobs are in flight now; where BR's and BV's IB1/IB2 stand (and whose windows those are); for FAR and FAR - 4 GiB (a +4 GiB carry
 * from a slot-0 address lands in slot 1) the window's holder, the mapping over the address and the nearest one below it (start, KiB,
 * kind, age in map handles, gap); whether the 32 command dwords at each IB's read position hold FAR's or FAR - 4 GiB's page as a qword
 * (its dword index: a command-stream literal). An IB1's read position is its start + 4 * (size - left), with the size from its ring
 * packet (NativeAdrenoRing::ibHolding); an IB2's (its packet is in the IB1) is its base. Locks: the Ring lock (rangesInFlight) and the
 * VM's (locate, peekWords) inside their calls, then g.lock only tried for the names (the hang snapshot's rule): without it "?". */
extern "C" void native_adreno_note_fault_detail(const NativeAdrenoFaultDetail *d)
{
    if(!d || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.vm || d->ring>=A830Rings::Count)return;
    typedef unsigned long long u64;
    const uint64_t far=d->far,low=far>>32?far-(UINT64_C(1)<<32):0;   /* FAR - 4 GiB (0: FAR is below 4 GiB) */
    // One fault bottom half owns these buffers through the last log write.
    static NativeAdrenoRanges ranges;
    const bool known=g.submit->rangesInFlight(d->ring,d->completed,d->issued,&ranges)==kIOReturnSuccess;
    static NativeAdrenoVmPlace over[2],below[2];
    for(unsigned i=0;i<2;++i) {over[i]={};below[i]={};}
    const uint64_t at[2]={far,low};
    for(unsigned i=0;i<2;++i)if(at[i])(void)g.vm->locate(at[i],&over[i],&below[i]);
    const uint64_t next=g.vm->nextHandle();
    /* [pipe][IB1, IB2]: the read position and the dword index of FAR's page (far) and FAR - 4 GiB's (low); -1 none, -2 not read. */
    struct Scan {uint64_t pos;int far,low;};
    Scan scan[2][2]{};
    [&]() __attribute__((noinline)) {
        for(unsigned pipe=0;d->ibs && pipe<2;++pipe)
            for(unsigned ib=0;ib<2;++ib) {
                Scan &s=scan[pipe][ib];
                s.far=s.low=-2;
                const uint64_t base=ib?d->ib2[pipe]:d->ib1[pipe];
                const uint32_t left=ib?d->ib2_rem[pipe]:d->ib1_rem[pipe];
                if(!base)continue;
                s.pos=base;
                uint64_t start=0;uint32_t size=0;
                if(!ib && (*g.rings)[d->ring].ibHolding(d->rptr,base,&start,&size)==kIOReturnSuccess && start==base && left<=size)
                    s.pos=base+4ull*(size-left);
                uint32_t words[32];
                if(g.vm->peekWords(s.pos&~UINT64_C(3),words,32)!=kIOReturnSuccess)continue;
                s.far=s.low=-1;
                for(int k=0;k+1<32;++k) {
                    const uint64_t q=(uint64_t(words[k+1])<<32|words[k])&~UINT64_C(0xfff);
                    if(s.far<0 && q==(far&~UINT64_C(0xfff)))s.far=k;
                    if(s.low<0 && low && q==(low&~UINT64_C(0xfff)))s.low=k;
                }
            }
    }();
    const NativeAdrenoPlaceMap &places=g.places.map();
    static const char *const kinds[]={"none","own","pool","imp","scan"};
    enum : unsigned {Lines=6};
    static char lines[Lines][NativeAdrenoMapLineBytes];
    memset(lines,0,sizeof lines);
    const bool locked=IOLockTryLock(g.lock);
    {
        /* "<slot>:<name>" of a window (its holder now), "<slot>:-" for a window nobody holds, "none" outside every window. */
        const auto holder=[&](char *out,size_t size,unsigned slot) {
            const CoreBox *box=locked?slotBox(slot):nullptr;
            if(slot==NativeAdrenoNoPlace)snprintf(out,size,"none");
            else snprintf(out,size,"%u:%.12s",slot,box?box->name:!locked?"?":"-");
        };
        const auto place=[&](char *out,size_t size,const NativeAdrenoVmPlace &p,uint64_t gap) __attribute__((noinline)) {
            if(!p.handle) {snprintf(out,size,"none");return;}
            const int used=snprintf(out,size,"%#llx+%lluK %s a%llu",u64(p.iova),u64((p.bytes+1023)>>10),kinds[p.kind<5?p.kind:0],
                u64(next-p.handle));
            if(gap && used>0 && size_t(used)<size)snprintf(out+used,size-size_t(used)," gap %#llx",u64(gap));
        };
        const unsigned n=d->index,of=d->lines;
        int used=snprintf(lines[0],sizeof lines[0],"fault detail %u/%u: fences done %u issued %u; in flight",n,of,d->completed,d->issued);
        if(!known)used+=snprintf(lines[0]+used,sizeof lines[0]-size_t(used)," ? (no fence history)");
        else if(!ranges)used+=snprintf(lines[0]+used,sizeof lines[0]-size_t(used)," none");
        if(known)ranges.each([&](uint32_t s) {
            if(used<=0 || size_t(used)>=sizeof lines[0])return;
            const CoreBox *box=locked?slotBox(s):nullptr;
            used+=snprintf(lines[0]+used,sizeof lines[0]-size_t(used)," %u:%.12s",s,box?box->name:!locked?"?":s?"-":"kernel");
        });
        if(d->ibs) {
            [&]() __attribute__((noinline)) {
                const auto slotOf=[&](uint64_t address,char *out,size_t size) {
                    const unsigned slot=places.at(address);
                    if(slot!=NativeAdrenoNoPlace)snprintf(out,size,"s%u",slot);else snprintf(out,size,"s-");
                };
                char s[4][8];
                slotOf(d->ib1[0],s[0],sizeof s[0]);slotOf(d->ib2[0],s[1],sizeof s[1]);slotOf(d->ib1[1],s[2],sizeof s[2]);
                slotOf(d->ib2[1],s[3],sizeof s[3]);
                snprintf(lines[1],sizeof lines[1],"fault detail %u/%u: BR IB1 %#llx+%u %s IB2 %#llx+%u %s, BV IB1 %#llx+%u %s IB2 %#llx+%u %s, "
                    "RPTR %u",n,of,u64(d->ib1[0]),d->ib1_rem[0],s[0],u64(d->ib2[0]),d->ib2_rem[0],s[1],u64(d->ib1[1]),d->ib1_rem[1],s[2],
                    u64(d->ib2[1]),d->ib2_rem[1],s[3],d->rptr);
            }();
        } else snprintf(lines[1],sizeof lines[1],"fault detail %u/%u: IBs not read (GX not up)",n,of);
        for(unsigned i=0;i<2;++i) {
            if(!at[i])continue;
            static char who[24],o[64],b[72];
            holder(who,sizeof who,places.at(at[i]));
            place(o,sizeof o,over[i],0);
            place(b,sizeof b,below[i],below[i].handle?at[i]-(below[i].iova+below[i].bytes):0);
            snprintf(lines[2+i],sizeof lines[2+i],"fault detail %u/%u: %s %#llx in %s: over %s; below %s",n,of,i?"FAR-4G":"FAR",u64(at[i]),
                who,o,b);
        }
        if(d->ibs) {
            [&]() __attribute__((noinline)) {
                const auto hit=[](char *out,size_t size,int k) {
                    if(k==-2)snprintf(out,size,"?");else if(k<0)snprintf(out,size,"-");else snprintf(out,size,"@%d",k);
                };
                static char h[2][2][2][8];
                for(unsigned p=0;p<2;++p)for(unsigned ib=0;ib<2;++ib) {
                    hit(h[p][ib][0],sizeof h[p][ib][0],scan[p][ib].far);
                    hit(h[p][ib][1],sizeof h[p][ib][1],low?scan[p][ib].low:-1);
                }
                snprintf(lines[4],sizeof lines[4],"fault detail %u/%u: words FAR/FAR-4G: BR IB1 @%#llx %s/%s IB2 @%#llx %s/%s; BV IB1 @%#llx %s/%s "
                    "IB2 @%#llx %s/%s",n,of,u64(scan[0][0].pos),h[0][0][0],h[0][0][1],u64(scan[0][1].pos),h[0][1][0],h[0][1][1],
                    u64(scan[1][0].pos),h[1][0][0],h[1][0][1],u64(scan[1][1].pos),h[1][1][0],h[1][1][1]);
            }();
        }
    }
    if(locked)IOLockUnlock(g.lock);
    {
        /* The UCHE client the fault names (read at the bottom half in the IBs' GX window; "?" when GX was not up). */
        char client[NativeAdrenoUcheClientBytes];
        NativeAdrenoUcheClientText(client,*d);
        snprintf(lines[5],sizeof lines[5],"fault detail %u/%u: %s",d->index,d->lines,client);
    }
    for(unsigned i=0;i<Lines;++i)if(lines[i][0])boot_progress_gpu_event(lines[i]);
}
#endif
#endif // ADRENO830_HOST_TEST
