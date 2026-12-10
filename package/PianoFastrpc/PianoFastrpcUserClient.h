// SPDX-License-Identifier: BSD-2-Clause-Patent
// The user client's surface (the NPU lane's S3): the mainline ioctl semantics as external methods. One selector
// per ioctl; the structures carry the same fields (the dma-buf fd is a pool buffer handle, see
// PianoFastrpcUser.h). clientMemoryForType(handle) maps a pool buffer into the caller (rpcmem's mmap).
#ifndef PIANO_FASTRPC_USERCLIENT_H
#define PIANO_FASTRPC_USERCLIENT_H
#include <IOKit/IOUserClient.h>

class PianoFastrpcUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoFastrpcUserClient)
public:
    static PianoFastrpcUserClient *withTask(task_t task);
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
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
    static const IOExternalMethodDispatch sMethods[7];
    static IOReturn methodInvoke(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodAlloc(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodFree(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodMmap(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodMunmap(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodSetOption(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
    static IOReturn methodGetInfo(PianoFastrpcUserClient *self, void *ref, IOExternalMethodArguments *args);
};

#endif
