// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoFastrpcUserClient.cpp: the userland entry (the NPU lane's S3). The mainline ioctl semantics, selector per
// ioctl; the user memory of inline args is bounced through IOMemoryDescriptors of the calling task; a pool buffer
// is mapped with IOConnectMapMemory64(type = handle) through clientMemoryForType. Everything below runs on the
// caller's thread; the kernel side (PianoFastrpc.cpp's pf_uc_*) serialises the invokes.
#include "PianoFastrpcUserClient.h"
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <string.h>
#include "PianoFastrpcUser.h"
#include "PianoFastrpcPlan.h"
#include "PianoFastrpcWire.h"

IOLock *pf_uc_lock();

// The invoke's staging: what methodInvoke prepares and pf_uc_invoke marshals. Heap-owned per client
// (fScratch, allocated by initWithTask, released by free); every method runs under gUserLock, so the
// arrays are never shared and never sit on the 16 KiB kernel stack (the pad2 fastrpc-probe calculator
// overflowed the stack through methodInvoke's kern[32] + bounces[32] on top of the IOKit dispatch).
struct PfUcScratch {
    PfKernArg kern[32];
    void *bounces[32];
    PfWireArg wire[32];
};

// The method structures (selector order): Invoke, AllocDmaBuf, FreeDmaBuf, Mmap, Munmap, SetOption, GetInfo.
// Each selector reads its defined structure prefix and allows trailing input metadata.

struct PfUcArg {uint64_t ptr; uint64_t length; int32_t fd; uint32_t attr;};
struct PfUcInvokeIn {          // struct fastrpc_invoke + the args array, flattened
    uint32_t handle;
    uint32_t sc;
    uint32_t n;
    uint32_t pad;
    PfUcArg args[32];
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

IOReturn PianoFastrpcUserClient::methodInvoke(PianoFastrpcUserClient *self, void *, IOExternalMethodArguments *args) {
    constexpr size_t headerBytes = offsetof(PfUcInvokeIn, args);
    if (!args->structureInput || args->structureInputSize < headerBytes) return kIOReturnBadArgument;
    const PfUcInvokeIn *in = static_cast<const PfUcInvokeIn *>(args->structureInput);
    if (in->n > 32 || args->structureInputSize < headerBytes + in->n * sizeof(PfUcArg)) return kIOReturnBadArgument;
    PfUcInvokeOut out = {0, 0};
    PfUcScratch *const scratch = static_cast<PfUcScratch *>(self->fScratch);
    memset(scratch, 0, sizeof *scratch);
    PfKernArg *const kern = scratch->kern;
    void **const bounces = scratch->bounces;
    int rc = 0;
    uint64_t inlineBytes = 0;
    const uint32_t inputs = (in->sc >> 16) & 0xffu;
    const uint32_t outputs = (in->sc >> 8) & 0xffu;
    if (inputs + outputs != in->n) return kIOReturnBadArgument;
    for (uint32_t i = 0; i < in->n; ++i) {
        const PfUcArg &arg = in->args[i];
        const bool output = i >= inputs;
        if (arg.fd > 0) {
            uint64_t dsp = 0;
            if ((rc = pf_uc_buffer_arg(self, arg.fd, arg.length, &dsp))) break;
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
            rc = ucErr(bounce(self->fTask, arg.ptr, (uint32_t)arg.length, kern[i].bounce, BounceCopy::FromUser));
            if (rc) break;
        }
    }
    if (!rc) rc = pf_uc_invoke(in->handle, in->sc, kern, in->n, scratch->wire, &out.retval);
    if (!rc) {
        for (uint32_t i = 0; i < in->n && !rc; ++i) {
            if (kern[i].mapped || !kern[i].output || !kern[i].bounce) continue;
            rc = ucErr(bounce(self->fTask, in->args[i].ptr, (uint32_t)in->args[i].length, kern[i].bounce,
                              BounceCopy::ToUser));
        }
    }
    for (uint32_t i = 0; i < 32; ++i)
        if (bounces[i]) IOFreeData(bounces[i], kern[i].length);
    out.retval = rc ? -rc : out.retval;
    if (args->structureOutput && args->structureOutputSize >= sizeof out)
        memcpy(args->structureOutput, &out, sizeof out);
    return rc == ETIMEDOUT ? kIOReturnTimeout : rc ? kIOReturnError : kIOReturnSuccess;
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

const IOExternalMethodDispatch PianoFastrpcUserClient::sMethods[7] = {
    {reinterpret_cast<IOExternalMethodAction>(&methodInvoke), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcInvokeOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodAlloc), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcAllocOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodFree), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodMmap), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcMmapOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodMunmap), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodSetOption), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
    {reinterpret_cast<IOExternalMethodAction>(&methodGetInfo), 0, kIOUCVariableStructureSize, 0, sizeof(PfUcSimpleOut)},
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
    fTask = owningTask;
    fScratch = IOMallocData(sizeof(PfUcScratch));
    if (!fScratch) return false;
    return true;
}

IOReturn PianoFastrpcUserClient::clientClose() {
    IOLock *lock = pf_uc_lock();
    IOLockLock(lock);
    fClosed = true;
    pf_uc_release_buffers(this);
    IOLockUnlock(lock);
    // Only this connection ends. The provider owns the shared PD and listener.
    terminate();
    return kIOReturnSuccess;
}
bool PianoFastrpcUserClient::start(IOService *provider) {return IOUserClient::start(provider);}
void PianoFastrpcUserClient::stop(IOService *provider) {IOUserClient::stop(provider);}
void PianoFastrpcUserClient::free() {
    if (fScratch) {
        IOFreeData(fScratch, sizeof(PfUcScratch));
        fScratch = nullptr;
    }
    IOUserClient::free();
}

IOReturn PianoFastrpcUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                                IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
    if (selector >= sizeof sMethods / sizeof sMethods[0]) return kIOReturnUnsupported;
    const uint32_t replyBytes = sMethods[selector].checkStructureOutputSize;
    if (!arguments->structureOutput || arguments->structureOutputSize < replyBytes) return kIOReturnBadArgument;
    arguments->structureOutputSize = replyBytes;
    IOLock *lock = pf_uc_lock();
    IOLockLock(lock);
    const IOReturn result = fClosed ? kIOReturnNotOpen :
        IOUserClient::externalMethod(selector, arguments, const_cast<IOExternalMethodDispatch *>(sMethods),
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
