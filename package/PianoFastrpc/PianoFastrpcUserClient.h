// SPDX-License-Identifier: BSD-2-Clause-Patent
// The user client's surface (the NPU lane's S3): the mainline ioctl semantics as external methods. One selector
// per ioctl; the structures carry the same fields (the dma-buf fd is a pool buffer handle, see
// PianoFastrpcUser.h). clientMemoryForType(handle) maps a pool buffer into the caller (rpcmem's mmap).
// Selectors 8 and 9 are the mem_map / mem_unmap ioctls (a buffer registered with the DSP under its handle number),
// and an invoke may carry the wait option (cdsprpc_darwin.h's PfDspInvokeOpt, after its args): it then waits
// without the shared user lock and, when asked, without a limit.
#ifndef PIANO_FASTRPC_USERCLIENT_H
#define PIANO_FASTRPC_USERCLIENT_H
#include <IOKit/IOUserClient.h>
#include "PianoFastrpcUser.h"

class PianoFastrpcUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoFastrpcUserClient)
public:
    static PianoFastrpcUserClient *withTask(task_t task);
    using IOUserClient::initWithTask;
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) override;
    IOReturn clientClose() override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;

private:
    task_t fTask;
    bool fClosed = false;
    // The invoke's staging (kern/bounces/wire arrays), heap-owned per client: initWithTask allocates it,
    // free() releases it, and every method runs under gUserLock, so one scratch serves them all. The arrays
    // stay off the 16 KiB kernel stack (the pad2 fastrpc-probe calculator overflowed it through methodInvoke).
    void *fScratch = nullptr;
    // The wait-form invoke's own staging: it runs outside gUserLock while it sleeps, so it never shares fScratch.
    // Any number in flight per client (fWaits, under gUserLock): the first stages in this scratch, the others in
    // their own. fAbort, read between the wait slices, ends them when the client closes; the owner's death
    // (an interrupted slice) ends them before that.
    void *fWaitScratch = nullptr;
    PfUcWaitSlots fWaits = {false, 0};
    // The remote handles and dspqueue queues this client opened on the shared PD and has not closed (under gUserLock);
    // clientClose closes them on the DSP for it (closeRemote).
    PfUcRemoteTrack fRemote = {};
    bool closeRemote();
    volatile uint32_t fAbort = 0;
    static const IOExternalMethodDispatch sMethods[PF_UC_METHOD_COUNT];
    static IOReturn methodInvoke(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodInvokeWait(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodAlloc(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodFree(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodMmap(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodMunmap(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodSetOption(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodGetInfo(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodMemMap(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodMemUnmap(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
};

#endif
