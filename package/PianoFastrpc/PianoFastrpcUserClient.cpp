// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoFastrpcUserClient.cpp: the userland entry (the NPU lane's S3). The mainline ioctl semantics, selector per
// ioctl; the user memory of inline args is bounced through IOMemoryDescriptors of the calling task; a pool buffer
// is mapped with IOConnectMapMemory64(type = handle) through clientMemoryForType. Everything below runs on the
// caller's thread; the kernel side (PianoFastrpc.cpp's pf_uc_*) serialises the invokes.
// The two additions of the dspqueue step: the mem_map / mem_unmap selectors (selectors 8 and 9, a buffer
// registered with the DSP under its handle number), and the invoke's wait option, an 8-byte trailer after the
// args that is present exactly when the structure's size says so. Such an invoke sleeps without the shared user
// lock (a dspqueue signal wait can last as long as the queue lives; the other clients must not queue behind it),
// and with no limit when it asks for none: the client's close is what ends it.
#include "PianoFastrpcUserClient.h"
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <sys/errno.h>
#include <string.h>
#include "PianoFastrpcUser.h"
#include "PianoFastrpcPlan.h"
#include "PianoFastrpcWire.h"

IOLock *pf_uc_lock();

// The invoke's staging: what the staging prepares and pf_uc_invoke marshals. Heap-owned per client (fScratch,
// and fWaitScratch for the wait form; allocated by initWithTask, released by free); the ordinary methods run
// under gUserLock, so fScratch is never shared; the wait form's first caller has fWaitScratch, later ones their own. The
// arrays never sit on the 16 KiB kernel stack (the pad2 fastrpc-probe calculator overflowed the stack through
// methodInvoke's kern[32] + bounces[32] on top of the IOKit dispatch).
struct PfUcScratch {
    PfKernArg kern[32];
    void *bounces[32];
    PfWireArg wire[32];
    IOMemoryDescriptor *pinned[32];   // the mapped args' descriptors, retained until the invoke is finished
};

// The method structures (selector order): Invoke, AllocDmaBuf, FreeDmaBuf, Mmap, Munmap, SetOption, GetInfo,
// MemMap, MemUnmap. Each selector reads its defined structure prefix; the invoke's trailer is its wait option.

struct PfUcArg {uint64_t ptr; uint64_t length; int32_t fd; uint32_t attr;};
struct PfUcInvokeIn {          // struct fastrpc_invoke + the args array, flattened
    uint32_t handle;
    uint32_t sc;
    uint32_t n;
    uint32_t pad;
    PfUcArg args[32];
};
struct PfUcInvokeOpt {         // right after the n args: present exactly when the structure's size includes it
    uint32_t timeoutMs;        // the wait's limit; 0: none (the client's close or the driver's stop ends it)
    uint32_t flags;            // 0
};
struct PfUcInvokeOut {int32_t retval; uint32_t pad;};
struct PfUcAllocIn {uint32_t size; uint32_t flags;};
struct PfUcAllocOut {int32_t fd; uint32_t pad;};
struct PfUcFreeIn {int32_t fd; uint32_t pad;};
struct PfUcMmapIn {int32_t fd; uint32_t flags; uint64_t vaddrin; uint64_t size;};
struct PfUcMmapOut {int32_t fd; uint32_t pad; uint64_t vaddrout;};
struct PfUcMunmapIn {uint64_t vaddrout; uint64_t size;};
struct PfUcSimpleIn {uint32_t a, b;};
struct PfUcSimpleOut {int32_t rc; uint32_t value;};
struct PfUcMemMapIn {int32_t fd; uint32_t flags; uint64_t offset; uint64_t length;};
struct PfUcMemMapOut {int32_t rc; uint32_t dsp; uint64_t vaddrout;};   // dsp: the DSP's status when it refused
struct PfUcMemUnmapIn {int32_t fd; uint32_t pad; uint64_t vaddrout; uint64_t length;};

enum class BounceCopy {FromUser, ToUser};

// IOKit directions are relative to the device. Reading user pages needs Out;
// writing them needs In, which also requires a writable user VM mapping.
static IOReturn bounce(task_t task, uint64_t userAddr, uint32_t len, void *kbuf, BounceCopy copy) {
    if (!len) return kIOReturnSuccess;
    const IODirection direction = copy == BounceCopy::FromUser ? kIODirectionOut : kIODirectionIn;
    IOMemoryDescriptor *md =
        IOMemoryDescriptor::withAddressRange(userAddr, len, direction, task);
    if (!md) return EINVAL;
    IOReturn rc = md->prepare(direction);
    if (rc == kIOReturnSuccess) {
        const IOByteCount copied = copy == BounceCopy::FromUser ? md->readBytes(0, kbuf, len)
                                                               : md->writeBytes(0, kbuf, len);
        if (copied != len) rc = EIO;
        md->complete(direction);
    }
    md->release();
    return rc;
}

static int ucErr(IOReturn r) {return r == kIOReturnSuccess ? 0 : r == kIOReturnTimeout ? ETIMEDOUT : EIO;}

static_assert(offsetof(PfUcInvokeIn, args) == PF_INVOKE_HEADER_BYTES && sizeof(PfUcArg) == PF_INVOKE_ARG_BYTES &&
              sizeof(PfUcInvokeOpt) == 8 && sizeof(PfUcMemMapIn) == 24 && sizeof(PfUcMemMapOut) == 16 &&
              sizeof(PfUcMemUnmapIn) == 24, "the user client's structures: the sizes cdsprpc_darwin.h mirrors");

// The invoke's input: the header, its n args, and the wait option only when the structure's size is exactly
// header + args + option (pf_invoke_option's rule: a caller that passes the whole fixed structure never meets
// that size).
static IOReturn parseInvoke(IOExternalMethodArguments *args, const PfUcInvokeIn *&in, PfUcInvokeOpt *opt, bool &wait) {
    constexpr size_t headerBytes = offsetof(PfUcInvokeIn, args);
    if (!args->structureInput || args->structureInputSize < headerBytes) return kIOReturnBadArgument;
    in = static_cast<const PfUcInvokeIn *>(args->structureInput);
    const int option = pf_invoke_option(args->structureInputSize, in->n,
                                        static_cast<const uint8_t *>(args->structureInput), &opt->timeoutMs);
    if (option < 0) return kIOReturnBadArgument;
    wait = option == 1;
    return kIOReturnSuccess;
}

// The staging, under gUserLock (it reads the buffer table): each arg becomes a kern arg. A mapped buffer keeps
// its descriptor for the invoke's life (so its pages are nobody else's even if the invoke sleeps unlocked); an
// inline one gets its bounce, and the inline lengths together stay inside one pool.
static int stageInvoke(task_t task, const void *owner, const PfUcInvokeIn *in, PfUcScratch *scratch) {
    memset(scratch, 0, sizeof *scratch);
    PfKernArg *const kern = scratch->kern;
    void **const bounces = scratch->bounces;
    int rc = 0;
    uint64_t inlineBytes = 0;
    const uint32_t inputs = (in->sc >> 16) & 0xffu;
    const uint32_t outputs = (in->sc >> 8) & 0xffu;
    if (inputs + outputs != in->n) return EINVAL;
    for (uint32_t i = 0; i < in->n; ++i) {
        const PfUcArg &arg = in->args[i];
        const bool output = i >= inputs;
        if (arg.fd > 0) {
            uint64_t dsp = 0;
            if ((rc = pf_uc_buffer_pin(owner, arg.fd, arg.length, &dsp, &scratch->pinned[i]))) break;
            kern[i] = {nullptr, arg.length, dsp, 1, output};
            continue;
        }
        if (arg.length > PF_POOL_BYTES - inlineBytes) {rc = EINVAL; break;}
        inlineBytes += arg.length;
        kern[i] = {nullptr, arg.length, 0, 0, output};
        if (!arg.length) continue;
        kern[i].bounce = static_cast<uint8_t *>(IOMallocData(arg.length));
        if (!kern[i].bounce) {rc = ENOMEM; break;}
        bounces[i] = kern[i].bounce;
        if (!output) {
            rc = ucErr(bounce(task, arg.ptr, (uint32_t)arg.length, kern[i].bounce, BounceCopy::FromUser));
            if (rc) break;
        }
    }
    return rc;
}

// After the invoke (or a failed staging): the inline outputs go back to the caller unless the transport failed,
// then the bounces and the retained descriptors are released.
static int finishInvoke(task_t task, const PfUcInvokeIn *in, PfUcScratch *scratch, int rc) {
    const PfKernArg *const kern = scratch->kern;
    if (!rc) {
        for (uint32_t i = 0; i < in->n && !rc; ++i) {
            if (kern[i].mapped || !kern[i].output || !kern[i].bounce) continue;
            rc = ucErr(bounce(task, in->args[i].ptr, (uint32_t)in->args[i].length, kern[i].bounce,
                              BounceCopy::ToUser));
        }
    }
    for (uint32_t i = 0; i < 32; ++i) {
        if (scratch->pinned[i]) scratch->pinned[i]->release();
        if (scratch->bounces[i]) IOFreeData(scratch->bounces[i], kern[i].length);
    }
    return rc;
}

// The reply carries the transport status negated (or the DSP's raw status on success); the IOReturn is the
// transport's.
static IOReturn invokeReply(IOExternalMethodArguments *args, PfUcInvokeOut out, int rc) {
    out.retval = rc ? -rc : out.retval;
    if (args->structureOutput && args->structureOutputSize >= sizeof out)
        memcpy(args->structureOutput, &out, sizeof out);
    return rc == ETIMEDOUT ? kIOReturnTimeout : rc ? kIOReturnError : kIOReturnSuccess;
}

// What the client opened and created on the shared PD, from its own successful invokes (the inline args' bounces
// carry the reply here, before finishInvoke frees them).
static void noteRemote(PfUcRemoteTrack &track, const PfUcInvokeIn *in, const PfUcScratch *scratch) {
    if (in->n > 4) return;                                   // every recorded shape has at most 4 args
    const uint8_t *buf[4];
    uint64_t len[4];
    const uint32_t n = in->n;
    for (uint32_t i = 0; i < n; ++i) {
        buf[i] = scratch->kern[i].mapped ? nullptr : scratch->kern[i].bounce;
        len[i] = scratch->kern[i].length;
    }
    track.note(in->handle, in->sc, buf, len, n);
}

// The ordinary invoke: gUserLock is held by externalMethod for its whole length.
IOReturn PianoFastrpcUserClient::methodInvoke(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    const PfUcInvokeIn *in = nullptr;
    PfUcInvokeOpt opt = {};
    bool wait = false;
    const IOReturn parsed = parseInvoke(args, in, &opt, wait);
    if (parsed != kIOReturnSuccess) return parsed;
    PfUcInvokeOut out = {0, 0};
    PfUcScratch *const scratch = static_cast<PfUcScratch *>(self->fScratch);
    int rc = stageInvoke(self->fTask, self, in, scratch);
    if (!rc) rc = pf_uc_invoke(in->handle, in->sc, scratch->kern, in->n, scratch->wire, &out.retval, PF_UC_INVOKE_MS, nullptr);
    if (!rc && !out.retval) noteRemote(self->fRemote, in, scratch);
    rc = finishInvoke(self->fTask, in, scratch, rc);
    return invokeReply(args, out, rc);
}

// The wait form (the option present): gUserLock is held for the staging only, never across the invoke, whose
// sleep may have no limit. Any number may be in flight per client: the first uses the cached fWaitScratch, every
// further one its own (PfUcWaitSlots).
IOReturn PianoFastrpcUserClient::methodInvokeWait(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    const PfUcInvokeIn *in = nullptr;
    PfUcInvokeOpt opt = {};
    bool wait = false;
    const IOReturn parsed = parseInvoke(args, in, &opt, wait);
    if (parsed != kIOReturnSuccess) return parsed;
    PfUcInvokeOut out = {0, 0};
    IOLock *const lock = pf_uc_lock();
    IOLockLock(lock);
    if (self->fClosed) {IOLockUnlock(lock); return kIOReturnNotOpen;}
    const bool cached = self->fWaits.acquire();
    PfUcScratch *const scratch = cached ? static_cast<PfUcScratch *>(self->fWaitScratch)
                                        : static_cast<PfUcScratch *>(IOMallocData(sizeof(PfUcScratch)));
    if (!scratch) {
        self->fWaits.release(cached);
        IOLockUnlock(lock);
        return kIOReturnNoMemory;
    }
    int rc = stageInvoke(self->fTask, self, in, scratch);
    IOLockUnlock(lock);
    if (!rc) rc = pf_uc_invoke(in->handle, in->sc, scratch->kern, in->n, scratch->wire, &out.retval, opt.timeoutMs, &self->fAbort);
    rc = finishInvoke(self->fTask, in, scratch, rc);
    if (!cached) IOFreeData(scratch, sizeof(PfUcScratch));
    IOLockLock(lock);
    self->fWaits.release(cached);
    IOLockUnlock(lock);
    return invokeReply(args, out, rc);
}

IOReturn PianoFastrpcUserClient::methodAlloc(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcAllocIn)) return kIOReturnBadArgument;
    const PfUcAllocIn *in = static_cast<const PfUcAllocIn *>(args->structureInput);
    PfUcAllocOut out = {-1, 0};
    const int rc = pf_uc_alloc_buffer(self, in->size, in->flags, &out.fd);
    if (args->structureOutput && args->structureOutputSize >= sizeof out)
        memcpy(args->structureOutput, &out, sizeof out);
    return rc ? kIOReturnError : kIOReturnSuccess;
}

IOReturn PianoFastrpcUserClient::methodFree(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcFreeIn)) return kIOReturnBadArgument;
    const PfUcFreeIn *in = static_cast<const PfUcFreeIn *>(args->structureInput);
    const int rc = pf_uc_free_buffer(self, in->fd);
    if (args->structureOutput && args->structureOutputSize >= sizeof(PfUcSimpleOut)) {
        const PfUcSimpleOut out = {-rc, 0};
        memcpy(args->structureOutput, &out, sizeof out);
    }
    return rc ? kIOReturnError : kIOReturnSuccess;
}

IOReturn PianoFastrpcUserClient::methodMmap(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcMmapIn)) return kIOReturnBadArgument;
    const PfUcMmapIn *in = static_cast<const PfUcMmapIn *>(args->structureInput);
    PfUcMmapOut out = {-1, 0, 0};
    const int rc = pf_uc_mmap(self, in->flags, in->vaddrin, in->size, &out.fd, &out.vaddrout);
    if (args->structureOutput && args->structureOutputSize >= sizeof out)
        memcpy(args->structureOutput, &out, sizeof out);
    return rc ? kIOReturnError : kIOReturnSuccess;
}

IOReturn PianoFastrpcUserClient::methodMunmap(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcMunmapIn)) return kIOReturnBadArgument;
    const PfUcMunmapIn *in = static_cast<const PfUcMunmapIn *>(args->structureInput);
    const int rc = pf_uc_munmap(self, in->vaddrout, in->size);
    if (args->structureOutput && args->structureOutputSize >= sizeof(PfUcSimpleOut)) {
        const PfUcSimpleOut out = {-rc, 0};
        memcpy(args->structureOutput, &out, sizeof out);
    }
    return rc ? kIOReturnError : kIOReturnSuccess;
}

IOReturn PianoFastrpcUserClient::methodSetOption(PianoFastrpcUserClient *, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcSimpleIn)) return kIOReturnBadArgument;
    const PfUcSimpleIn *in = static_cast<const PfUcSimpleIn *>(args->structureInput);
    const int rc = pf_uc_set_option(in->a, in->b);
    if (args->structureOutput && args->structureOutputSize >= sizeof(PfUcSimpleOut)) {
        const PfUcSimpleOut out = {-rc, 0};
        memcpy(args->structureOutput, &out, sizeof out);
    }
    return rc ? kIOReturnError : kIOReturnSuccess;
}

IOReturn PianoFastrpcUserClient::methodGetInfo(PianoFastrpcUserClient *, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcSimpleIn)) return kIOReturnBadArgument;
    const PfUcSimpleIn *in = static_cast<const PfUcSimpleIn *>(args->structureInput);
    PfUcSimpleOut out = {0, 0};
    const int rc = pf_uc_get_info(in->a, &out.value);
    out.rc = -rc;
    if (args->structureOutput && args->structureOutputSize >= sizeof out)
        memcpy(args->structureOutput, &out, sizeof out);
    return rc ? kIOReturnError : kIOReturnSuccess;
}

// MEM_MAP / MEM_UNMAP (the mainline ioctl structures over a pool buffer handle). The reply carries rc, the
// transport's errno negated, and for the map the DSP's status when it refused; vaddrout is the DSP's address.
IOReturn PianoFastrpcUserClient::methodMemMap(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcMemMapIn)) return kIOReturnBadArgument;
    const PfUcMemMapIn *in = static_cast<const PfUcMemMapIn *>(args->structureInput);
    PfUcMemMapOut out = {0, 0, 0};
    int32_t dsp = 0;
    const int rc = pf_uc_memmap(self, in->fd, in->flags, in->offset, in->length, &out.vaddrout, &dsp);
    out.rc = -rc;
    out.dsp = (uint32_t)dsp;
    if (args->structureOutput && args->structureOutputSize >= sizeof out)
        memcpy(args->structureOutput, &out, sizeof out);
    return rc == ETIMEDOUT ? kIOReturnTimeout : rc ? kIOReturnError : kIOReturnSuccess;
}

IOReturn PianoFastrpcUserClient::methodMemUnmap(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(PfUcMemUnmapIn)) return kIOReturnBadArgument;
    const PfUcMemUnmapIn *in = static_cast<const PfUcMemUnmapIn *>(args->structureInput);
    int32_t dsp = 0;
    const int rc = pf_uc_memunmap(self, in->fd, in->vaddrout, &dsp);
    if (args->structureOutput && args->structureOutputSize >= sizeof(PfUcSimpleOut)) {
        const PfUcSimpleOut out = {-rc, (uint32_t)dsp};
        memcpy(args->structureOutput, &out, sizeof out);
    }
    return rc == ETIMEDOUT ? kIOReturnTimeout : rc ? kIOReturnError : kIOReturnSuccess;
}

const IOExternalMethodDispatch PianoFastrpcUserClient::sMethods[PF_UC_METHOD_COUNT] = {
    {reinterpret_cast<IOExternalMethodAction>(&methodInvoke), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcInvokeOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodAlloc), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcAllocOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodFree), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodMmap), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcMmapOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodMunmap), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodSetOption), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodGetInfo), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
    {nullptr, 0, 0, 0, 0},   // 7: reserved (externalMethod answers kIOReturnUnsupported before the table)
    {reinterpret_cast<IOExternalMethodAction>(&methodMemMap), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcMemMapOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodMemUnmap), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
};

PianoFastrpcUserClient *PianoFastrpcUserClient::withTask(task_t task) {
    PianoFastrpcUserClient *client = OSTypeAlloc(PianoFastrpcUserClient);
    if (!client || !client->initWithTask(task, nullptr, 0, nullptr)) {
        if (client) client->release();
        return nullptr;
    }
    return client;
}

bool PianoFastrpcUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type) {
    // The inherited four-argument initializer calls this overload virtually.
    if (!IOUserClient::initWithTask(owningTask, securityToken, type)) return false;
    // No IOKit default locking (XNU turns it on unless this is false: is_io_service_open_extended reads it after
    // newUserClient). Under it every external method runs under the client's read lock and IOConnectMapMemory64
    // and the client's death take its write lock, so the wait form (a dspqueue receive thread parked for the
    // queue's life) held the reader forever: pad2 12-19 RAM boot 3, the probe's main thread sat in
    // is_io_connect_map_memory_into_task -> lck_rw_lock_exclusive behind the parked wait_signal, and SIGKILL never
    // ended the process. This client serialises itself: every method, clientMemoryForType and clientClose take
    // gUserLock, the wait form only for its staging.
    setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);
    fTask = owningTask;
    fScratch = IOMallocData(sizeof(PfUcScratch));
    fWaitScratch = IOMallocData(sizeof(PfUcScratch));
    if (!fScratch || !fWaitScratch) return false;
    return true;
}

IOReturn PianoFastrpcUserClient::clientClose() {
    // Ends this client's wait-form invoke between its slices (the DSP's request stays its own to answer late).
    __atomic_store_n(&fAbort, 1u, __ATOMIC_RELEASE);
    IOLock *lock = pf_uc_lock();
    IOLockLock(lock);
    fClosed = true;
    closeRemote();
    pf_uc_release_buffers(this);
    IOLockUnlock(lock);
    // Only this connection ends. The provider owns the shared PD and listener.
    terminate();
    return kIOReturnSuccess;
}
// The client's leftovers on the shared PD, closed for it (under gUserLock, like an ordinary invoke): for each dspqueue_rpc
// handle cancel_wait_signal and destroy_queue per queue, then the remotectl close of every open handle. A client that
// closed everything itself has nothing recorded. Each call is bounded by the ordinary invoke's limit; a failure is
// counted and the rest still runs.
namespace {
struct PfCloseScratch {   // closeRemote's working set, off the kext's 384-byte frames
    PfUcRemoteTrack::Step steps[PF_UC_TRACK_HANDLES * 2 + PF_UC_TRACK_QUEUES];
    PfWireArg wire[3];
    PfKernArg args[3];
    uint32_t primIn[2];
    uint32_t closeErr;
    uint64_t id;
    uint8_t dlerr[256];
};
}

void PianoFastrpcUserClient::closeRemote() {
    if (!fRemote.nHandles && !fRemote.dropped) return;
    uint32_t handles = 0, queues = 0, failures = fRemote.dropped;
    PfCloseScratch *const w = static_cast<PfCloseScratch *>(IOMallocData(sizeof(PfCloseScratch)));
    if (!w) {
        pf_uc_count_remote_close(0, 0, failures + fRemote.nHandles);
        fRemote = {};
        return;
    }
    const uint32_t n = fRemote.plan(w->steps, sizeof w->steps / sizeof w->steps[0]);
    for (uint32_t s = 0; s < n; ++s) {
        const PfUcRemoteTrack::Step &step = w->steps[s];
        int32_t retval = 0;
        int rc = 0;
        w->closeErr = 0;
        if (step.kind == PfUcRemoteTrack::CANCEL) {
            rc = pf_uc_invoke(step.handle, pf_sc(7, 0, 0), nullptr, 0, w->wire, &retval, PF_UC_INVOKE_MS, nullptr);
        } else if (step.kind == PfUcRemoteTrack::DESTROY) {
            w->id = step.id;
            w->args[0] = {reinterpret_cast<uint8_t *>(&w->id), sizeof w->id, 0, 0, 0};
            rc = pf_uc_invoke(step.handle, pf_sc(4, 1, 0), w->args, 1, w->wire, &retval, PF_UC_INVOKE_MS, nullptr);
            if (!rc && !retval) ++queues;
        } else {
            w->primIn[0] = step.handle;
            w->primIn[1] = sizeof w->dlerr;
            w->args[0] = {reinterpret_cast<uint8_t *>(w->primIn), sizeof w->primIn, 0, 0, 0};
            w->args[1] = {reinterpret_cast<uint8_t *>(&w->closeErr), sizeof w->closeErr, 0, 0, 1};
            w->args[2] = {w->dlerr, sizeof w->dlerr, 0, 0, 1};
            rc = pf_uc_invoke(0, pf_sc(1, 1, 2), w->args, 3, w->wire, &retval, PF_UC_INVOKE_MS, nullptr);
            if (!rc && !retval && !w->closeErr) ++handles;
        }
        if (rc || retval || w->closeErr) ++failures;
    }
    IOFreeData(w, sizeof(PfCloseScratch));
    fRemote = {};
    pf_uc_count_remote_close(handles, queues, failures);
}
bool PianoFastrpcUserClient::start(IOService *provider) {return IOUserClient::start(provider);}
void PianoFastrpcUserClient::stop(IOService *provider) {IOUserClient::stop(provider);}
void PianoFastrpcUserClient::free() {
    if (fScratch) {
        IOFreeData(fScratch, sizeof(PfUcScratch));
        fScratch = nullptr;
    }
    if (fWaitScratch) {
        IOFreeData(fWaitScratch, sizeof(PfUcScratch));
        fWaitScratch = nullptr;
    }
    IOUserClient::free();
}

IOReturn PianoFastrpcUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                                IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
    static_assert(sizeof sMethods / sizeof sMethods[0] == PF_UC_METHOD_COUNT, "one table entry per selector");
    const IOExternalMethodDispatch *method = pf_uc_dispatch_entry(sMethods, PF_UC_METHOD_COUNT, selector);
    if (!method || !method->function) return kIOReturnUnsupported;
    const uint32_t replyBytes = method->checkStructureOutputSize;
    if (!arguments->structureOutput || arguments->structureOutputSize < replyBytes) return kIOReturnBadArgument;
    arguments->structureOutputSize = replyBytes;
    // An invoke with the wait option takes the user lock for its staging only (methodInvokeWait); every other
    // call holds it for its whole length, as before.
    if (selector == PF_UC_SEL_INVOKE) {
        const PfUcInvokeIn *in = nullptr;
        PfUcInvokeOpt opt = {};
        bool wait = false;
        if (parseInvoke(arguments, in, &opt, wait) == kIOReturnSuccess && wait)
            return methodInvokeWait(this, nullptr, arguments);
    }
    IOLock *lock = pf_uc_lock();
    IOLockLock(lock);
    const IOReturn result = fClosed ? kIOReturnNotOpen :
        IOUserClient::externalMethod(selector, arguments, const_cast<IOExternalMethodDispatch *>(method),
                                     target ? target : this, reference);
    IOLockUnlock(lock);
    return result;
}

// Return the owning DMA descriptor so CPU mappings keep the pages wired until unmapped.
IOReturn PianoFastrpcUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    IOLock *lock = pf_uc_lock();
    IOLockLock(lock);
    IOMemoryDescriptor *descriptor = fClosed ? nullptr : pf_uc_buffer_memory(this, (int32_t)type);
    IOLockUnlock(lock);
    if (!descriptor) return kIOReturnBadArgument;
    if (options) *options = kIOMapWriteCombineCache;
    *memory = descriptor;
    return kIOReturnSuccess;
}

OSDefineMetaClassAndStructors(PianoFastrpcUserClient, IOUserClient)
