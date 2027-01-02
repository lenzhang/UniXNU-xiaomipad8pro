// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Native V5a bounded transport adapted from the approved UniXNU frontend (UPSTREAM).
// publishGuestBus: Copyright (c) 2026 OPPO Pad Mini (OPD2515) Native macOS Port contributors (UPSTREAM-low-latency-0102).
// Apple's 27.3 PV support opens this exact service/type0. Selectors:0 shared
// send/queue buffers,1/2 UUID register/deregister,3 copied vtpv message plus up
// to5 IOSurface IDs,4 ready for messages again; notification type0. Replies are enqueued
// asynchronously; no guest-dependent wait is allowed inside selector3.
// The kernel API surface. The host test (tests/vt_contract_host.cpp) defines
// PIANO_VIDEO_VT_PARAVIRT_HOST_TEST and includes tests/vt_cancel_kernel_shim.h first, exactly as
// the VTHost translation unit is built with its own guard.
#ifndef PIANO_VIDEO_VT_PARAVIRT_HOST_TEST
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <sys/codesign.h>
#include <sys/ubc.h>
#include <sys/vnode.h>
#include <kern/task.h>
#include <kern/clock.h>   // clock_get_uptime/absolutetime_to_nanoseconds: the refused-note 60 s window
#endif
#include "PianoVideoVTContract.h"
#include "PianoVideoVTEncodeWire.h"
#include "PianoVideoVTSamplePool.h"

#include "PianoVideoVTClient.h"
#include "../VideoDecodeControls.h"
using pianovideo::frameLogging;
namespace vtclient = pianovideo::vtclient;
extern "C" vnode_t proc_getexecutablevnode(proc_t);

static IOBufferMemoryDescriptor *capture;
extern "C" {
void *droidvm_vthost_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), task_t task, int pid, vtclient::Identity identity);
bool droidvm_vthost_available(void);
void droidvm_vthost_client_close(void *host);
void droidvm_vthost_uuid_removed(void *host, const uint8_t *uuid);
int droidvm_vthost_message(void *host, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount);
volatile uint32_t droidvm_vtpv_sent, droidvm_vtpv_dropped;
}

namespace {
namespace contract = pianovideo::vtcontract;
constexpr uint32_t FirstSendBytes = 0x4000;       // the framework's first request
constexpr uint64_t MaxSendBytes = contract::kMaxMessageBytes;
constexpr uint32_t QueueBytes = 256 * 1024;       // the host's messages waiting for the guest
constexpr uint32_t HeaderBytes = 48;              // the 'vtpv' atom
constexpr unsigned MaxSurfaces = contract::kMaxSidebandSurfaces;
constexpr unsigned LogEntries = 32, CaptureEntries = 32, CaptureBytes = 8192;
constexpr unsigned InFlightEntries = 16;         // one in-flight request record per open user client

// Row 66 R1 (the wallpaper that yielded to a player): a parked/lease-pending session keeps asking
// and the transport keeps refusing it, which used to cost one full line per refused message. The
// first refusal of a pid keeps today's line; after that at most one summary line per pid every
// 60 s carries the pid and the refusals since the previous line behind the same leading words, so
// a grep still finds the family. Unconditional: no boot argument and no sysctl. A fixed table,
// nothing allocated in this path; the round-robin next pointer reuses the oldest entry when all
// are claimed.
constexpr unsigned RefusedNoteEntries = 16;
constexpr uint64_t RefusedNoteWindowNs = 60ull * 1000 * 1000 * 1000;
enum RefusedNoteKind { RefusedNoteQuiet, RefusedNoteFirst, RefusedNoteSummary };
struct RefusedNote { uint32_t pid; uint32_t count; uint64_t lastNs; };
RefusedNote refusedNotes[RefusedNoteEntries];
unsigned refusedNoteNext;
// One lock for the table, the round-robin pointer and the window. Every user client of every pid shares
// them and a client's own lock does not span two clients of one pid: without this lock two threads could
// both claim a slot for one pid, the second could read a slot before the first line's window was set and
// report a summary as the pid's first line, or both could take the same 60 s boundary. The whole decision
// is made under the lock, so a pid's first refusal is one first line and a boundary is one summary,
// whatever threads meet here. piano_video_vt_attach() allocates it before the service can be published.
IOLock *refusedNoteLock;
RefusedNoteKind refusedNote(int pid, uint32_t *since) {
    IOLockLock(refusedNoteLock);
    uint64_t now = 0, nowNs = 0;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &nowNs);
    RefusedNote *entry = nullptr, *unused = nullptr;
    for (unsigned i = 0; i < RefusedNoteEntries; ++i) {
        if (refusedNotes[i].pid == uint32_t(pid)) { entry = refusedNotes + i; break; }
        if (!refusedNotes[i].pid && !unused) unused = refusedNotes + i;
    }
    RefusedNoteKind kind;
    if (!entry) {   // this pid's first refusal of the boot, or the table reclaimed its oldest slot
        entry = unused ? unused : refusedNotes + (refusedNoteNext++ % RefusedNoteEntries);
        entry->pid = uint32_t(pid);
        entry->count = 0;
        entry->lastNs = nowNs;
        kind = RefusedNoteFirst;
    } else if (nowNs - entry->lastNs < RefusedNoteWindowNs) {
        ++entry->count;
        kind = RefusedNoteQuiet;
    } else {
        *since = entry->count + 1;
        entry->count = 0;
        entry->lastNs = nowNs;
        kind = RefusedNoteSummary;
    }
    IOLockUnlock(refusedNoteLock);
    return kind;
}

uint32_t big32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t big64(const uint8_t *p) { return uint64_t(big32(p)) << 32 | big32(p + 4); }
}

extern "C" {
// One message from the guest: who sent it, its header, its IOSurfaces and its first payload bytes (after the header).
struct droidvm_vtpv_record {
    uint32_t seq, pid, length, surface_count;
    uint32_t type, flags;
    uint64_t request;
    uint8_t uuid[16];
    uint32_t surfaces[MaxSurfaces];
    uint32_t reserved;
    uint8_t payload[64];
};
// For the host rig: 1 the attachment began, 2 the service published; selector calls by selector; opens; refused messages.
volatile uint32_t droidvm_vtpv_stage, droidvm_vtpv_opens, droidvm_vtpv_messages, droidvm_vtpv_refused, droidvm_vtpv_uuids;
volatile uint32_t droidvm_vtpv_selectors[8];
// registerNotificationPort: calls, the last type and result; the step buffers() last failed at (1 the queue, 2 its mapping,
// 3 the send buffer, 4 its mapping, 5 too large); clients closed.
volatile uint32_t droidvm_vtpv_notify_calls, droidvm_vtpv_notify_type, droidvm_vtpv_notify_result, droidvm_vtpv_buffer_fail;
volatile uint32_t droidvm_vtpv_closes;
struct droidvm_vtpv_record droidvm_vtpv_log[LogEntries];
// Each open user client is handed one of these slots for the request that is inside its transport call:
// written before the call and dropped after it, unless the call makes the copy a kept record in the ring
// above. A call that never returns leaves its request here. The slots are handed out round-robin at open.
struct droidvm_vtpv_record droidvm_vtpv_inflight[InFlightEntries];
volatile uint32_t droidvm_vtpv_inflight_next;
volatile uint64_t droidvm_vtpv_capture_pa;
int piano_video_vt_attach(void);
}

// One request's bounded copy for the rings: who sent it, its header, its IOSurfaces and its first payload bytes.
static void noteRecord(droidvm_vtpv_record &r, uint32_t seq, int pid, uint64_t length, const uint8_t *bytes,
                       const uint32_t *ids, unsigned surfaceCount) {
    r.seq = seq;
    r.pid = uint32_t(pid);
    r.length = uint32_t(length);
    r.type = big32(bytes + 8);
    r.flags = big32(bytes + 12);
    memcpy(r.uuid, bytes + 16, sizeof r.uuid);
    r.request = big64(bytes + 32);
    r.surface_count = surfaceCount;
    for (unsigned i = 0; i < surfaceCount; ++i) r.surfaces[i] = ids[i];
    memset(r.payload, 0, sizeof r.payload);
    memcpy(r.payload, bytes + HeaderBytes, length - HeaderBytes < sizeof r.payload ? length - HeaderBytes : sizeof r.payload);
}

// The first message of each type and direction, whole, into the capture region.
static IOLock *captureLock;
static void captureMessage(const uint8_t *bytes, uint32_t length, uint32_t direction) {
    if (!capture || !captureLock || length < HeaderBytes) return;
    const uint32_t type = big32(bytes + 8);
    if (direction == 1 && type == vtwire::cc("Eemt")) return; // encoded media stays in the reply queue
    IOLockLock(captureLock);
    uint8_t *region = static_cast<uint8_t *>(capture->getBytesNoCopy());
    for (unsigned i = 0; i < CaptureEntries; ++i) {
        uint8_t *slot = region + i * CaptureBytes;
        uint32_t used, dir;
        memcpy(&used, slot, 4);
        memcpy(&dir, slot + 4, 4);
        if (used && dir == direction && big32(slot + 8 + 8) == type) break;   // that type is kept already
        if (used) continue;
        const uint32_t kept = length < CaptureBytes - 8 ? length : CaptureBytes - 8;
        memcpy(slot + 4, &direction, 4);
        memcpy(slot + 8, bytes, kept);
        memcpy(slot, &length, 4);
        break;
    }
    IOLockUnlock(captureLock);
}

// The PV service publishes the exact 16-character kernel names of the WebKit
// and Chrome GPU helpers. initWithTask retains the WebKit credential check and
// Chrome's existing signing/team/executable attribution.
static bool pianoVtGrant() {
    static int grant = -1;
    // default ON since y12i (Safari hardware decode qualified: v131y12i-qual1/qual3); piano-video-vt-grant=0 turns it off
    if (grant < 0) { uint32_t v = 1; PE_parse_boot_argn("piano-video-vt-grant", &v, sizeof v); grant = v == 1; }
    return grant == 1;
}
// This service makes every process a guest for VideoToolbox. VideoProcessing's low-latency rate control (h264.rtvc, hevc.rtvc)
// takes a guest's encoder only where /arm-io is compatible with "arm-io,vmapple", as in Apple's virtual Macs. It is the only
// reader of that string in 27's shared cache, and AppleVirtualPlatform.kext matches another whole string, "arm-io,vmapple1".
// Said here and not in the boot device tree, whose /arm-io names no machine: nothing that runs before this service sees it
// (docs/drivers/video.md section 21). Design: Opd2515VideoProbe.cpp ensureArmIoVmappleCompatible (UPSTREAM-low-latency-0102).
static void publishGuestBus() {
    static const char kGuestBus[] = "arm-io,vmapple";
    IORegistryEntry *bus = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!bus) return;
    OSObject *own = bus->copyProperty("compatible");
    if (!own) bus->setProperty("compatible", const_cast<char *>(kGuestBus), sizeof kGuestBus);
    OSSafeReleaseNULL(own);
    bus->release();
}
class AppleVideoToolboxParavirtualizationDriver : public IOService {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
        // The 27.3 support framework's guest gate matches this IOClass and then calls IOServiceOpen(type 0).
        // It does not read kern.hv_vmm_present or a guest boolean property.  Keep a diagnostic property so the
        // registry records exactly what this service implements; IOUserClientClass is consumed by IOServiceOpen.
        setProperty("piano-video-vt-guest-gate", "IOServiceMatching(AppleVideoToolboxParavirtualizationDriver)+IOServiceOpen(type=0)");
        if (pianoVtGrant()) {
            setProperty("NativeSandboxGrantProcess", vtclient::GrantList);
            IOLog("PianoVideoVT G1: sandbox grant %s (exact 16-char kernel names; WebKit GPU entitlement still required)\n",
                  vtclient::GrantList);
        }
        IOLog("PianoVideo: vt guest property published: gate=IOServiceMatching(AppleVideoToolboxParavirtualizationDriver)+IOServiceOpen(type=0), kern.hv_vmm_present untouched\n");
        publishGuestBus();
        // The boot attachment returns after the service is available to clients.
        registerService(kIOServiceSynchronous);
        IOLog("PianoVideo: vt service started: AppleVideoToolboxParavirtualizationDriver user-client AppleVideoToolboxParavirtualizationUserClient\n");
        return true;
    }
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService)

// The framework takes a message out of the queue, stops when it cannot place it, such as a reply nobody waits for any more, and
// says it is ready again (selector 4). enqueue() notifies only into an empty queue, so what is left has to be announced.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit d9c111473e6c0b8e6e48e4376e9ce4303ae370b7 (UPSTREAM).
class PianoVideoVTQueue : public IOSharedDataQueue {
    OSDeclareDefaultStructors(PianoVideoVTQueue)
    const void *announced;   // the entry announceRest() told of last; null once more was sent
public:
    bool add(const uint8_t *bytes, uint32_t size) {
        announced = nullptr;
        return enqueue(const_cast<uint8_t *>(bytes), size);
    }
    // Once for each entry: a reader that could not take it, having no memory for it, would come back for it without end.
    bool announceRest() {
        const void *next = peek();
        const bool again = next && next != announced;
        if (again) sendDataAvailableNotification();
        announced = next;
        return again;
    }
};
OSDefineMetaClassAndStructors(PianoVideoVTQueue, IOSharedDataQueue)

class AppleVideoToolboxParavirtualizationUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient)
    typedef IOUserClient super;
    task_t owner;
    int ownerPid;
    char ownerName[32];
    vtclient::Identity identity;
    IOLock *lock;
    IOBufferMemoryDescriptor *send;
    IOMemoryMap *sendMap;
    PianoVideoVTQueue *queue;
    IOMemoryMap *queueMap;
    uint64_t capacity;
    IOLock *sendLock;     // the queue has one producer at a time: the guest's thread and the host's workers both send
    void *host;
    unsigned inflight;   // this client's slot in droidvm_vtpv_inflight
    uint8_t uuids[32][16];
    unsigned uuidCount;
    static bool sendToGuest(void *transport, const uint8_t *bytes, uint32_t size);

    IOReturn buffers(uint64_t size, uint64_t *out);
    IOReturn message(uint64_t length, const uint64_t *surfaces, unsigned count, uint64_t *status);
public:
    bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient)

// No entitlement is required at open, as in Apple's own driver: the sandbox's iokit-open rule for this class decides, and
// each IOSurface is reached only with this task's own rights (PianoVideoVTCallerSurface.h).
bool AppleVideoToolboxParavirtualizationUserClient::initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) {
    if (type != 0 || !super::initWithTask(task, token, type, properties)) return false;
    owner = task;
    // start()/worker context need not be the process that opened the IOUC.
    ownerPid = -1;
    inflight = uint32_t(__atomic_fetch_add(&droidvm_vtpv_inflight_next, 1u, __ATOMIC_RELAXED)) % InFlightEntries;
    strlcpy(ownerName,"?",sizeof ownerName);
    proc_t process = task ? (proc_t)get_bsdtask_info(task) : nullptr;
    if (process) {
        ownerPid = proc_pid(process);
        proc_name(ownerPid,ownerName,sizeof ownerName);
    }
    const bool webKit = vtclient::grantName(ownerName) || (process && vtclient::grantName(proc_best_name(process)));
    OSObject *entitled = webKit ? IOUserClient::copyClientEntitlement(task, vtclient::GpuEntitlement) : nullptr;
    const char *signingId = process ? cs_identity_get(process) : nullptr;
    // The Chrome GPU, renderer and utility helpers share a short process name.
    // Read the full executable name from the owning task, including Aperitif GPU.
    vnode_t executable = vtclient::equals(signingId, "com.google.Chrome.helper") ? proc_getexecutablevnode(process) : nullptr;
    const char *basename = executable ? vnode_getname(executable) : nullptr;
    identity = vtclient::identify(webKit, entitled == kOSBooleanTrue, process && csproc_get_platform_binary(process),
                                  signingId, executable ? csproc_get_teamid(process) : nullptr, basename);
    if (basename) vnode_putname(basename);
    if (executable) vnode_put(executable);
    if (entitled) entitled->release();
    if (webKit && pianoVtGrant()) {
        const bool allowed = identity.qualifiesForGrant();
        if (!allowed || frameLogging()) IOLog("PianoVideoVT G1: %s pid %d name %s (WebKit GPU identity and entitlement %d)\n",
              allowed ? "admitted" : "refused", ownerPid, ownerName, allowed);
        if (!allowed) return false;
    }
    setProperty("piano-video-owner-pid",uint64_t(ownerPid),32);
    setProperty("piano-video-owner-name",ownerName);
    lock = IOLockAlloc();
    sendLock = IOLockAlloc();
    return lock && sendLock;
}

bool AppleVideoToolboxParavirtualizationUserClient::start(IOService *provider) {
    if (!super::start(provider)) return false;
    droidvm_vtpv_opens = droidvm_vtpv_opens + 1;
    host = droidvm_vthost_client_open(this, sendToGuest, owner, ownerPid, identity);
    return host != nullptr;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::clientClose() {
    droidvm_vtpv_closes = droidvm_vtpv_closes + 1;
    IOLockLock(lock);
    void *closing = host;
    host = nullptr;
    droidvm_vthost_client_close(closing);
    IOLockUnlock(lock);
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void AppleVideoToolboxParavirtualizationUserClient::free() {
    if (host) { droidvm_vthost_client_close(host); host = nullptr; }
    OSSafeReleaseNULL(sendMap);
    OSSafeReleaseNULL(send);
    OSSafeReleaseNULL(queueMap);
    OSSafeReleaseNULL(queue);
    if (lock) IOLockFree(lock);
    if (sendLock) IOLockFree(sendLock);
    super::free();
}

// Selector 0: the send buffer at least `size` bytes (a new one, mapped anew, when it must grow; the framework stops using the
// old one as it takes the answer) and the queue, made and mapped once.
IOReturn AppleVideoToolboxParavirtualizationUserClient::buffers(uint64_t size, uint64_t *out) {
    if (size > MaxSendBytes) { droidvm_vtpv_buffer_fail = 5; return kIOReturnNoMemory; }
    size = size < FirstSendBytes ? FirstSendBytes : (size + page_size - 1) & ~uint64_t(page_size - 1);
    if (size > MaxSendBytes + page_size) { droidvm_vtpv_buffer_fail = 5; return kIOReturnNoMemory; }
    if (!queue) {
        PianoVideoVTQueue *candidate = OSTypeAlloc(PianoVideoVTQueue);
        if (!candidate || !candidate->initWithCapacity(QueueBytes)) {
            OSSafeReleaseNULL(candidate);
            droidvm_vtpv_buffer_fail = 1;
            return kIOReturnNoMemory;
        }
        IOMemoryDescriptor *memory = candidate->getMemoryDescriptor();
        queueMap = memory ? memory->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!queueMap) {
            candidate->release();
            droidvm_vtpv_buffer_fail = 2;
            return kIOReturnNoMemory;
        }
        IOLockLock(sendLock);
        queue = candidate;
        IOLockUnlock(sendLock);
    }
    if (!send || size > capacity) {
        IOBufferMemoryDescriptor *buffer =
            IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                                                      size, page_size);
        IOMemoryMap *map = buffer ? buffer->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        if (!map) {
            droidvm_vtpv_buffer_fail = buffer ? 4 : 3;
            OSSafeReleaseNULL(buffer);
            return kIOReturnNoMemory;
        }
        OSSafeReleaseNULL(sendMap);
        OSSafeReleaseNULL(send);
        send = buffer;
        sendMap = map;
        capacity = size;
    }
    out[0] = capacity;
    out[1] = sendMap->getAddress();
    out[2] = queueMap->getAddress();
    return kIOReturnSuccess;
}

// Selector3 snapshots a bounded message and its IOSurface IDs, then dispatches
// to the native frontend without waiting for any guest reply.
IOReturn AppleVideoToolboxParavirtualizationUserClient::message(uint64_t length, const uint64_t *surfaces, unsigned count,
                                                               uint64_t *status) {
    if (frameLogging())
      IOLog("PianoVideoVT V5c: send-event pid %d bytes %llu capacity %llu surfaces %u decision received\n",ownerPid,length,capacity,count);
    if (!send || length < HeaderBytes || length > capacity || length > MaxSendBytes) {
        droidvm_vtpv_refused = droidvm_vtpv_refused + 1;
        IOLog("PianoVideoVT V5c: send-event decision envelope-rejected status %08x\n",kIOReturnBadArgument);
        return kIOReturnBadArgument;
    }
    // The caller controls this shared mapping. Snapshot once and parse only the
    // private copy; a concurrent userspace mutation cannot change checked lengths.
    auto snapshot = droidvm_vthost_sample_pool(host)->snapshot(uint32_t(length));
    uint8_t *bytes = snapshot.data();
    if (!bytes) { IOLog("PianoVideoVT V5c: send-event decision snapshot-no-memory status %08x\n",kIOReturnNoMemory);return kIOReturnNoMemory; }
    memcpy(bytes, send->getBytesNoCopy(), length);
    vtwire::Header checked;
    if (!vtwire::header(bytes, uint32_t(length), checked)) {
        IOLog("PianoVideoVT V5c: send-event decision header-rejected status %08x\n",kIOReturnBadArgument);
        return kIOReturnBadArgument;
    }
    const bool trace = frameLogging();
    if (trace)
        IOLog("PianoVideoVT V5c: send-event type %08x flags %u request %llu bytes %llu decision snapshot\n",checked.type,checked.flags,checked.request,length);
    if (!contract::message(bytes, uint32_t(length))) {
        IOLog("PianoVideoVT V5c: send-event request %llu decision atom-layout-rejected status %08x\n",checked.request,kIOReturnBadArgument);
        return kIOReturnBadArgument;
    }
    bool owned = checked.type == vtwire::cc("decs") || checked.type == vtwire::cc("encs");
    for (unsigned i = 0; i < uuidCount; ++i) if (!memcmp(uuids[i], checked.uuid, 16)) owned = true;
    if (!owned) { IOLog("PianoVideoVT V5c: send-event request %llu decision uuid-rejected status %08x\n",checked.request,kIOReturnNotPermitted); return kIOReturnNotPermitted; }
    uint32_t ids[MaxSurfaces];
    unsigned surfaceCount = 0;
    const bool strictPadding = pianovideo::vtencode::operation(checked.type) && piano_video_native_encoder_enabled();
    if (!contract::sidebandSurfaces(surfaces, count, strictPadding, ids, surfaceCount)) {
        return kIOReturnBadArgument;
    }
    const uint32_t seq = droidvm_vtpv_messages;
    droidvm_vtpv_messages = seq + 1;
    // Before the transport call, where the diagnostics here always were: the request's copy goes to this
    // client's in-flight slot and the frame log has its received count. A call that never returns (the
    // transport waiting on a session lock whose holder is stuck) leaves the request in that slot, where
    // no other client's message can displace it; a call that comes back keeps the copy as a ring record
    // or drops it below.
    droidvm_vtpv_record &pending = droidvm_vtpv_inflight[inflight];
    noteRecord(pending, seq, ownerPid, length, bytes, ids, surfaceCount);
    if (trace)
        IOLog("PianoVideo: vt message %c%c%c%c received count %u\n", char(checked.type >> 24), char(checked.type >> 16), char(checked.type >> 8), char(checked.type), droidvm_vtpv_messages);
    const int rc = host ? droidvm_vthost_message(host, bytes, uint32_t(length), ids, surfaceCount) : -1;
    // Row 66 R1: the refused-message note, its record and its capture. A refused message keeps a record
    // and is captured only on this pid's first refusal and on each summary line, never per message, the
    // frame log or not; an accepted message is kept under the frame log, as before. So the ring never
    // fills with a parked wallpaper's refusals.
    uint32_t since = 0;
    const RefusedNoteKind note = rc ? refusedNote(ownerPid, &since) : RefusedNoteQuiet;
    if (rc ? note != RefusedNoteQuiet : trace) {
        droidvm_vtpv_log[seq % LogEntries] = pending;
        captureMessage(bytes, uint32_t(length), 0);
    }
    memset(&pending, 0, sizeof pending);   // the call is over: the in-flight copy is dropped, kept or not
    if (note == RefusedNoteFirst)
        IOLog("PianoVideoVT V5c: send-event request %llu flags %u decision %s status %d\n",checked.request,checked.flags,host?(rc?"host-transport-rejected":"host-dispatched"):"host-closed",rc);
    else if (note == RefusedNoteSummary)
        IOLog("PianoVideoVT V5c: send-event request %llu flags %u decision host-transport-rejected status %d summary pid %d refusals %u\n",checked.request,checked.flags,rc,ownerPid,since);
    else if (trace && !rc)   // a quiet refusal is not logged again under the frame log: its note was the first line or will be a summary
        IOLog("PianoVideoVT V5c: send-event request %llu flags %u decision %s status %d\n",checked.request,checked.flags,host?(rc?"host-transport-rejected":"host-dispatched"):"host-closed",rc);
    *status = uint64_t(int64_t(rc));
    if (rc) droidvm_vtpv_refused = droidvm_vtpv_refused + 1;
    return kIOReturnSuccess;
}

// A message to the guest, into its queue (whose notification wakes the framework's dequeue loop).
bool AppleVideoToolboxParavirtualizationUserClient::sendToGuest(void *transport, const uint8_t *bytes, uint32_t size) {
    auto *self = static_cast<AppleVideoToolboxParavirtualizationUserClient *>(transport);
    const bool trace = frameLogging();
    if (trace) captureMessage(bytes, size, 1);
    IOLockLock(self->sendLock);
    const bool sent = self->queue && self->queue->add(bytes, size);
    IOLockUnlock(self->sendLock);
    if (!sent || trace) {
        vtwire::Header h;const bool valid=vtwire::header(bytes,size,h);
        IOLog("PianoVideoVT V5c: reply-queue type %08x flags %u request %llu bytes %u decision %s\n",valid?h.type:0,valid?h.flags:0,valid?h.request:0,size,sent?"enqueued":"dropped");
    }
    if (sent) droidvm_vtpv_sent = droidvm_vtpv_sent + 1;
    else { droidvm_vtpv_dropped = droidvm_vtpv_dropped + 1; IOLog("PianoVideoVT V5a: transport DROP size %u\n", size); }
    return sent;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                                       IOExternalMethodDispatch *, OSObject *, void *) {
    if (selector < 8) droidvm_vtpv_selectors[selector] = droidvm_vtpv_selectors[selector] + 1;
    if (!a) return kIOReturnBadArgument;
    IOReturn result = kIOReturnUnsupported;
    IOLockLock(lock);
    if (!host) {
        IOLockUnlock(lock);
        return kIOReturnNotOpen;
    }
    switch (selector) {
    case 0:
        if (a->scalarInputCount != 1 || !a->scalarInput || a->scalarOutputCount < 3 || !a->scalarOutput) {
            result = kIOReturnBadArgument;
            break;
        }
        result = buffers(a->scalarInput[0], a->scalarOutput);
        if (!result) a->scalarOutputCount = 3;
        break;
    case 1: case 2:
        if (a->structureInputSize != 16 || !a->structureInput) { result = kIOReturnBadArgument; break; }
        { unsigned found = uuidCount;
          for (unsigned i = 0; i < uuidCount; ++i) if (!memcmp(uuids[i], a->structureInput, 16)) { found = i; break; }
          if (selector == 1) {
            if (found == uuidCount) {
              if (uuidCount == 32) { result = kIOReturnNoResources; break; }
              memcpy(uuids[uuidCount++], a->structureInput, 16);
              droidvm_vtpv_uuids = droidvm_vtpv_uuids + 1;
            }
          } else {
            if (found == uuidCount) { result = kIOReturnBadArgument; break; }
            droidvm_vthost_uuid_removed(host, uuids[found]);
            memcpy(uuids[found], uuids[--uuidCount], 16);
          }
          result = kIOReturnSuccess;
        }
        break;
    case 3:
        if (!contract::sendScalars(a->scalarInput, a->scalarInputCount, a->scalarOutput, a->scalarOutputCount)) {
            IOLog("PianoVideoVT V5c: send-event decision scalar-shape-rejected inputs %u outputs %u status %08x\n",a->scalarInputCount,a->scalarOutputCount,kIOReturnBadArgument);
            result = kIOReturnBadArgument;
            break;
        }
        result = message(a->scalarInput[0], a->scalarInput + 1, a->scalarInputCount - 1, a->scalarOutput);
        if (!result) a->scalarOutputCount = 1;
        break;
    case 4:
        if (a->scalarInputCount || a->scalarOutputCount || a->structureInputSize || a->structureOutputSize) {
            result = kIOReturnBadArgument;
            break;
        }
        {
            IOLockLock(sendLock);
            const bool again = queue && queue->announceRest();
            IOLockUnlock(sendLock);
            if (frameLogging()) IOLog("PianoVideoVT V5c: reply-queue event reader-ready announced-again %d\n", again);
        }
        result = kIOReturnSuccess;
        break;
    }
    IOLockUnlock(lock);
    return result;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t) {
    droidvm_vtpv_notify_calls = droidvm_vtpv_notify_calls + 1;
    droidvm_vtpv_notify_type = type;
    if (type != 0) { droidvm_vtpv_notify_result = uint32_t(kIOReturnBadArgument); return kIOReturnBadArgument; }
    IOLockLock(lock);
    IOReturn result = kIOReturnNotReady;
    if (host && !queue) {
        uint64_t out[3];
        result = buffers(FirstSendBytes, out);
    }
    if (host && queue) {
        queue->setNotificationPort(port);
        result = kIOReturnSuccess;
    }
    IOLockUnlock(lock);
    droidvm_vtpv_notify_result = uint32_t(result);
    if (result || frameLogging()) IOLog("PianoVideoVT V5a: notification type %u pid %d status %08x\n", type, ownerPid, result);
    return result;
}

// Publishes the service on IOResources, once.
static int publish(void) {
    if (!droidvm_vthost_available()) return -1;   // no codec to stand for: VideoToolbox keeps its own
    capture = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) |
                                                               IOOptionBits(kIOMemoryPhysicallyContiguous),
                                                               CaptureEntries * CaptureBytes, 0x0000fffffffff000ULL);
    captureLock = IOLockAlloc();
    if (capture) {
        bzero(capture->getBytesNoCopy(), CaptureEntries * CaptureBytes);
        droidvm_vtpv_capture_pa = capture->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    }
    IOService *resources = IOService::getResourceService();
    AppleVideoToolboxParavirtualizationDriver *driver = OSTypeAlloc(AppleVideoToolboxParavirtualizationDriver);
    if (!driver || !resources || !driver->init() || !driver->attach(resources)) {
        OSSafeReleaseNULL(driver);
        return -1;
    }
    if (!driver->start(resources)) {
        driver->detach(resources);
        driver->release();
        return -1;
    }
    driver->release();
    droidvm_vtpv_stage = 2;
    return 0;
}

static int droidvm_vtpv_sysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int value = int(droidvm_vtpv_stage);
    return sysctl_handle_int(oidp, &value, 0, req);
}

static struct sysctl_oid droidvm_vtpv_oid;

// Registers the sysctl and publishes the service when the caller enables VT. The two classes above register with the kext's own module
// start, as every kext's do. Never from here (OSMetaClass::preModLoad .. postModLoad): that keeps the stalled-classes lock while it
// waits for sKextLock, a kext load takes the two the other way round, and a start of macOS hung for good in between (W-569).
int piano_video_vt_attach(void) {
    if (droidvm_vtpv_stage) return -1;
    droidvm_vtpv_stage = 1;
    // The refused-note ledger is shared by every user client: its lock has to exist before publish()
    // below can open the service, so no client can reach refusedNote() without it.
    if (!(refusedNoteLock = IOLockAlloc())) return -1;
    droidvm_vtpv_oid.oid_parent = &sysctl__kern_children;
    droidvm_vtpv_oid.oid_number = OID_AUTO;
    // CTLFLAG_OID2: the structure carries oid_descr and oid_version (SYSCTL_OID sets it; arm64 panics without it).
    droidvm_vtpv_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    droidvm_vtpv_oid.oid_name = "piano_video_vt";
    droidvm_vtpv_oid.oid_handler = droidvm_vtpv_sysctl;
    droidvm_vtpv_oid.oid_fmt = "I";
    droidvm_vtpv_oid.oid_descr = "VideoToolbox paravirtualization: 1 attaching, 2 service published";
    droidvm_vtpv_oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&droidvm_vtpv_oid);
    return publish();
}
