// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// As much of IOKit, and of our own locks, pins and rails, as PianoFingerprint.cpp uses, for the host test.
#pragma once
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef int IOReturn;
typedef uint32_t IOOptionBits;
typedef uint32_t UInt32;
typedef uint64_t IOPhysicalAddress, IOVirtualAddress, IOByteCount;
typedef int task_t;
typedef int wait_result_t;
typedef int kern_return_t;
typedef struct thread *thread_t;
#define TASK_NULL 0
#define PAGE_SIZE 16384u
enum : IOReturn {
    kIOReturnSuccess = 0, kIOReturnError = 0x2bc, kIOReturnNoMemory, kIOReturnNoResources, kIOReturnBadArgument, kIOReturnUnsupported, kIOReturnNotOpen,
    kIOReturnNotReady, kIOReturnIOError, kIOReturnAborted, kIOReturnBusy, kIOReturnNotPermitted, kIOReturnNotFound, kIOReturnNoSpace
};
enum : IOOptionBits { kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 16, kIOMemoryKernelUserShared = 32, kIOMapInhibitCache = 1, kIOMapWriteCombineCache = 4 };
enum { kIOMemoryMapperNone = 0 };
#define kIOClientPrivilegeAdministrator "root"
constexpr task_t kernel_task = 1;

inline long gMemories, gLocks;   // alive, to find leaks
void hostLog(const char *format, ...);
#define IOLog hostLog

struct IOLock { int held; };
inline IOLock *IOLockAlloc() { ++gLocks; return new IOLock{0}; }
inline void IOLockFree(IOLock *l) { --gLocks; delete l; }
inline void IOLockLock(IOLock *l) { if (l->held++) { fprintf(stderr, "a lock is taken twice\n"); abort(); } }
inline void IOLockUnlock(IOLock *l) { if (--l->held) { fprintf(stderr, "a free lock is given back\n"); abort(); } }
inline void IOSleep(unsigned) {}
inline void IODelay(unsigned) {}
inline void *IOMallocData(size_t n) { return malloc(n); }
inline void IOFreeData(void *p, size_t) { free(p); }
inline uint64_t gNowNs = 1000000000ull;
inline uint64_t mach_absolute_time() { return gNowNs; }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }
#define OSDeclareDefaultStructors(c) public: c() = default; virtual ~c() = default; private:
#define OSDefineMetaClassAndStructors(c, b)
#define OSDynamicCast(t, o) dynamic_cast<t *>(o)

struct OSObject {
    int refs = 1;
    virtual ~OSObject() = default;
    void retain() { ++refs; }
    void release() { if (!--refs) delete this; }
};
struct OSDictionary : OSObject {};
struct OSIterator : OSObject { virtual OSObject *getNextObject() = 0; };

struct IOMemoryMap : OSObject {
    uint8_t *va; explicit IOMemoryMap(uint8_t *p) : va(p) {}
    IOVirtualAddress getVirtualAddress() { return reinterpret_cast<IOVirtualAddress>(va); }
};
// Made-up physical addresses, from 1 GiB up; the pins' pages are ordinary memory. Nothing is at the low pool's address.
struct IOMemoryDescriptor : OSObject {
    uint8_t *bytes = nullptr; uint64_t pa = 0, size = 0; bool owns = false;
    IOMemoryDescriptor() { ++gMemories; }
    ~IOMemoryDescriptor() override { --gMemories; if (owns) free(bytes); }
    static IOMemoryDescriptor *withPhysicalAddress(uint64_t pa, uint64_t size, IOOptionBits)
    {
        if (pa == 0xa3400000ull) return nullptr;
        auto *m = new IOMemoryDescriptor; m->bytes = static_cast<uint8_t *>(calloc(1, size)); m->pa = pa; m->size = size; m->owns = true;
        return m;
    }
    IOMemoryMap *map(IOOptionBits) { return new IOMemoryMap(bytes); }
    IOReturn prepare() { return 0; }
    IOReturn complete() { return 0; }
    uint64_t getPhysicalSegment(uint64_t, IOByteCount *length, IOOptionBits) { *length = size; return pa; }
};
inline uint64_t gNextPa = 0x40000000ull;
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
    static IOBufferMemoryDescriptor *make(uint64_t size)
    {
        auto *m = new IOBufferMemoryDescriptor; m->bytes = static_cast<uint8_t *>(calloc(1, size)); m->size = size; m->owns = true;
        m->pa = gNextPa; gNextPa += (size + 0xffffull) & ~0xffffull;
        return m;
    }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits, uint64_t size, uint64_t) { return make(size); }
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits, uint64_t size, uint64_t) { return make(size); }
    void *getBytesNoCopy() { return bytes; }
    uint64_t getCapacity() { return size; }
};
struct IOSubMemoryDescriptor : IOMemoryDescriptor {
    static IOSubMemoryDescriptor *withSubRange(IOMemoryDescriptor *of, uint64_t at, uint64_t size, IOOptionBits)
    {
        auto *m = new IOSubMemoryDescriptor; m->bytes = of->bytes + at; m->pa = of->pa + at; m->size = size;
        return m;
    }
};
typedef IOReturn (*IOWorkLoopAction)(OSObject *, void *, void *, void *, void *);
struct IOWorkLoop { IOReturn runAction(IOWorkLoopAction f, OSObject *t, void *a) { return f(t, a, nullptr, nullptr, nullptr); } };
inline bool gMemoryHeld;   // what ioreg shows
struct IOService : OSObject {
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    void registerService() {}
    void setProperty(const char *, const char *) {}
    void setProperty(const char *name, bool v) { if (!strcmp(name, "memory-held")) gMemoryHeld = v; }
    void setProperty(const char *, unsigned long long, unsigned) {}
    IOWorkLoop *getWorkLoop() { static IOWorkLoop w; return &w; }
    static OSDictionary *serviceMatching(const char *) { return new OSDictionary; }
    static OSIterator *getMatchingServices(OSDictionary *);
    bool terminate() { return true; }
};
struct HostServices : OSIterator { OSObject *getNextObject() override { static IOService one; return &one; } };
inline OSIterator *IOService::getMatchingServices(OSDictionary *) { return new HostServices; }
struct IOExternalMethodDispatch;
struct IOExternalMethodArguments {
    const uint64_t *scalarInput; uint32_t scalarInputCount;
    const void *structureInput; uint32_t structureInputSize;
    uint64_t *scalarOutput; uint32_t scalarOutputCount;
    void *structureOutput; uint32_t structureOutputSize;
};
struct IOUserClient : IOService {
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    virtual IOReturn clientClose() { return 0; }
    virtual IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) { return 0; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) { return 0; }
    static IOReturn clientHasPrivilege(void *, const char *) { return 0; }
};

// PianoRpmhVote.h, PianoScmLock.h, PianoScmBridge.h, PianoIrq.h, CmdDb.h
struct piano_rpmh_cmd { uint32_t address, data, wait; };
inline bool gRail;
inline int pianoRpmhVote(const piano_rpmh_cmd *c, uint32_t n) { gRail = c[n - 1].data != 0; return 0; }
inline const char *pianoRpmhResult(int) { return ""; }
struct HostScmLock { int lock; bool held; };
#define PIANO_SCM_KERNEL_LOCK(name, tag, label) static HostScmLock name
inline void piano_scm_kernel_take(HostScmLock *l) { if (l->held) abort(); l->held = true; }
inline int piano_scm_kernel_try(HostScmLock *l) { return l->held ? 0 : (l->held = true); }
inline void piano_scm_kernel_give(HostScmLock *l) { if (!l->held) abort(); l->held = false; }
inline void piano_scm_lock_beat(int *) {}
namespace pianokeyboard { inline int cmdDbFind(const uint8_t *, size_t, const char *, uint32_t *a) { *a = 0x40000; return 0; } }
namespace pianoirq {
struct Waiter { uint32_t n = 0; void kick() { ++n; } uint32_t now() const { return n; } };
namespace tlmm {
constexpr uint32_t kCtl = 0, kIo = 4, kBase = 0xf100000, kStride = 0x1000;
constexpr bool reserved(unsigned) { return false; }
enum class Trigger { rising };
inline uint32_t gEdges;
struct Pin {
    bool on;
    bool open(const char *, unsigned, uintptr_t, Trigger, char *, size_t, bool) { return on = true; }
    bool live() const { return on; }
    uint32_t gen() const { return gEdges; }
    bool latched() const { return false; }
    void clear() {} void arm() {} void mask() {}
    bool wait(uint32_t, uint32_t, const Waiter &, uint32_t) { return false; }
};
}  // namespace tlmm
}  // namespace pianoirq
