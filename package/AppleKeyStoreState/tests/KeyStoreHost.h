// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// The host double AppleKeyStoreState's tests compile the driver against (host_build.py makes every kernel header it includes this
// file). The IOKit part is AppleKeyStoreState 58e5461's, the kernel services, volume and directory reads are adapted from
// onepluspad-2pro-macos's KeyStoreHostFixture.h (UPSTREAM), with its credential manager. Everything in it is made up: tasks, accounts, time and files.
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>
#undef assert   // checks stay on in every build
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #e), abort()))

using UInt32 = uint32_t;
using IOByteCount = size_t;
using vm_size_t = size_t;
using IOReturn = int32_t;
using user_addr_t = uint64_t;
using user_size_t = uint64_t;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = (IOReturn)0xe00002bc, kIOReturnNoMemory = (IOReturn)0xe00002bd;
constexpr IOReturn kIOReturnNotPrivileged = (IOReturn)0xe00002c1, kIOReturnBadArgument = (IOReturn)0xe00002c2;
constexpr IOReturn kIOReturnUnsupported = (IOReturn)0xe00002c7, kIOReturnIOError = (IOReturn)0xe00002ca;
constexpr IOReturn kIOReturnVMError = (IOReturn)0xe00002c8, kIOReturnNotReady = (IOReturn)0xe00002d8;
constexpr IOReturn kIOReturnNoSpace = (IOReturn)0xe00002db, kIOReturnNotPermitted = (IOReturn)0xe00002e2;
constexpr IOReturn kIOReturnNotFound = (IOReturn)0xe00002f0;
constexpr const char *kIOClientPrivilegeAdministrator = "root";

// --- the calling task ---
struct MockTask { std::set<std::string> entitlements; bool administrator = false; };
using task_t = MockTask *;
inline thread_local uint32_t gCallerUid = 0;                // the credential's uid, read when a client opens
inline thread_local uint32_t gSessionUid = 0xffffffff;      // the audit session's user, read when it calls
inline uint32_t kauth_getuid() { return gCallerUid; }
inline void proc_selfname(char *name, int size) { snprintf(name, (size_t)size, "fixture"); }
inline int proc_selfpid() { return 1; }
inline void read_random(void *out, unsigned n) { arc4random_buf(out, n); }
inline bool gCopyFails = false;
inline int copyin(user_addr_t from, void *to, size_t n) {
    if (!from || gCopyFails) return 14;
    memcpy(to, (const void *)(uintptr_t)from, n);
    return 0;
}

// --- memory, locks, time ---
inline std::atomic<long> gAllocated{0};
inline void *IOMallocZero(size_t n) { ++gAllocated; return calloc(1, n); }
inline void IOFree(void *p, size_t) { if (p) --gAllocated; free(p); }
inline void *IOMallocData(size_t n) { ++gAllocated; return malloc(n); }
inline std::vector<std::string> gSecretTexts;   // passwords no returned memory may still hold
inline void IOFreeData(void *p, size_t n) {
    for (const std::string &secret : gSecretTexts) assert(std::string_view((const char *)p, p ? n : 0).find(secret) == std::string::npos);
    if (p) --gAllocated;
    free(p);
}
struct IOLock { std::mutex mutex; };
inline IOLock *IOLockAlloc() { ++gAllocated; return new IOLock; }
inline void IOLockFree(IOLock *l) { --gAllocated; delete l; }
inline void IOLockLock(IOLock *l) { l->mutex.lock(); }
inline thread_local std::function<void()> gNextUnlock;   // another thread that gets the lock the next time it is free
inline void IOLockUnlock(IOLock *l) {
    l->mutex.unlock();
    if (const auto other = std::exchange(gNextUnlock, nullptr)) other();
}
constexpr uint64_t NSEC_PER_SEC = 1000000000;
inline std::atomic<uint64_t> gContinuous{1000}, gAbsolute{1000};   // ns; the absolute clock stops in sleep
inline uint64_t mach_continuous_time() { return gContinuous; }
inline uint64_t mach_absolute_time() { return gAbsolute; }
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
struct thread_call { thread_call_func_t function; void *owner; bool pending; uint64_t deadline; };
using thread_call_t = thread_call *;
inline std::mutex gCallMutex;
inline std::set<thread_call_t> gCalls;
inline thread_call_t thread_call_allocate(thread_call_func_t function, void *owner) {
    std::lock_guard<std::mutex> guard(gCallMutex);
    return *gCalls.insert(new thread_call{function, owner, false, 0}).first;
}
inline bool thread_call_enter1_delayed(thread_call_t call, void *, uint64_t deadline) {
    std::lock_guard<std::mutex> guard(gCallMutex);
    const bool was = call->pending;
    call->pending = true;
    call->deadline = deadline;
    return was;
}
inline bool thread_call_cancel_wait(thread_call_t call) {
    std::lock_guard<std::mutex> guard(gCallMutex);
    const bool was = call->pending;
    call->pending = false;
    return was;
}
inline bool thread_call_free(thread_call_t call) {
    std::lock_guard<std::mutex> guard(gCallMutex);
    assert(!call->pending);
    gCalls.erase(call);
    delete call;
    return true;
}
// Time passes; timers whose absolute deadline has come run.
inline void pass(uint64_t seconds, bool asleep = false) {
    gContinuous += seconds * NSEC_PER_SEC;
    if (!asleep) gAbsolute += seconds * NSEC_PER_SEC;
    for (;;) {
        thread_call_t due = nullptr;
        {
            std::lock_guard<std::mutex> guard(gCallMutex);
            for (thread_call_t call : gCalls) if (call->pending && call->deadline <= gAbsolute) due = call;
            if (due) due->pending = false;
        }
        if (!due) return;
        due->function(due->owner, nullptr);
    }
}
inline std::mutex gLogMutex;
inline std::string gLog;
inline void IOLog(const char *format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    std::lock_guard<std::mutex> guard(gLogMutex);
    gLog += line;
}

// --- IOKit ---
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
class OSObject {
public:
    virtual ~OSObject() = default;
    virtual void free() { delete this; }
    virtual void release() { free(); }
};
class OSBoolean final : public OSObject { public: void release() override {} };
inline OSBoolean gTrue;
constexpr OSObject *kOSBooleanTrue = &gTrue;
class OSDictionary : public OSObject { public: std::string matches; };
class OSData final : public OSObject {
public:
    std::vector<uint8_t> bytes;
    void release() override {}
    unsigned getLength() const { return (unsigned)bytes.size(); }
    const void *getBytesNoCopy() const { return bytes.data(); }
};
inline OSData gChipId;
struct IORegistryPlane {};
inline const IORegistryPlane *gIODTPlane = nullptr;
class IORegistryEntry : public OSObject {
public:
    static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *) {
        return strcmp(path, "/chosen") ? nullptr : new IORegistryEntry;
    }
    OSObject *getProperty(const char *key) { return !strcmp(key, "unique-chip-id") && gChipId.getLength() ? &gChipId : nullptr; }
};
inline std::map<std::string, unsigned> gBootArguments;
inline bool PE_parse_boot_argn(const char *name, void *value, int size) {
    auto found = gBootArguments.find(name);
    if (found == gBootArguments.end()) return false;
    memcpy(value, &found->second, (size_t)size);
    return true;
}
enum IODirection { kIODirectionNone = 0, kIODirectionIn = 1, kIODirectionOut = 2 };
// UniXNU-piano: the caller's memory for inputs and outputs above 4096 bytes (XNU's is_io_connect_method, unprepared). The copies work
// only on prepared (wired) memory and never past the end, as IOMemoryDescriptor.h requires; prepare/complete are counted.
class IOMemoryDescriptor {
public:
    uint8_t bytes[0x8000]; size_t length = 512;
    IODirection direction = kIODirectionIn;   // the caller's output
    int wired = 0, prepares = 0, completes = 0;
    IOReturn prepareResult = kIOReturnSuccess;
    bool shortCopy = false;
    void *memory = nullptr;   // what a map of withAddress's descriptor reaches
    static IOMemoryDescriptor *withAddress(void *address, IOByteCount n, IODirection direction) {
        ++gAllocated;
        auto *made = new IOMemoryDescriptor;
        assert(n <= sizeof made->bytes);
        memcpy(made->bytes, address, n);
        made->length = n;
        made->direction = direction;
        made->memory = address;
        return made;
    }
    void release() { --gAllocated; delete this; }
    size_t getLength() const { return length; }
    IOReturn prepare(IODirection asked) {
        assert(asked == direction);
        ++prepares;
        if (prepareResult != kIOReturnSuccess) return prepareResult;
        ++wired;
        return kIOReturnSuccess;
    }
    IOReturn complete(IODirection asked) {
        assert(asked == direction && wired > 0);
        --wired; ++completes;
        return kIOReturnSuccess;
    }
    IOByteCount writeBytes(IOByteCount offset, const void *p, IOByteCount n) {
        if (!wired || offset > length || n > length - offset) return 0;
        if (shortCopy && n) --n;
        memcpy(bytes + offset, p, n);
        return n;
    }
    IOByteCount readBytes(IOByteCount offset, void *p, IOByteCount n) {
        if (!wired || offset > length || n > length - offset) return 0;
        if (shortCopy && n) --n;
        memcpy(p, bytes + offset, n);
        return n;
    }
};
struct IOExternalMethodArguments {
    const uint64_t *scalarInput; uint32_t scalarInputCount; uint64_t *scalarOutput; uint32_t scalarOutputCount;
    void *structureOutput; uint32_t structureOutputSize;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr; uint32_t structureOutputDescriptorSize = 0;
    const void *structureInput = nullptr; uint32_t structureInputSize = 0;
    IOMemoryDescriptor *structureInputDescriptor = nullptr;
};
struct IOExternalMethodDispatch {};
class IOService;
class IOUserClient : public OSObject {
public:
    bool terminated = false, started = false;
    static OSObject *copyClientEntitlement(task_t task, const char *name) {
        return task->entitlements.count(name) ? kOSBooleanTrue : nullptr;
    }
    static IOReturn clientHasPrivilege(void *security, const char *privilege) {
        const auto *task = static_cast<const MockTask *>(security);
        return task && task->administrator && !strcmp(privilege, kIOClientPrivilegeAdministrator) ? kIOReturnSuccess : kIOReturnNotPrivileged;
    }
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    virtual bool start(IOService *) { started = true; return true; }
    void terminate() { terminated = true; }
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch * = nullptr,
                                    OSObject * = nullptr, void * = nullptr) = 0;
};
class OSIterator : public OSObject {
public:
    OSObject *next = nullptr;
    OSObject *getNextObject() { return std::exchange(next, nullptr); }
    void free() override { --gAllocated; delete this; }
};
class IOService : public OSObject {
public:
    std::atomic<int> references{1};
    void retain() { ++references; }
    void release() override { if (!--references) free(); }
    static OSDictionary *serviceMatching(const char *name) { auto *d = new OSDictionary; d->matches = name; return d; }
    static OSIterator *getMatchingServices(OSDictionary *matching);
    virtual IOReturn callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
    bool baseOK = true;
    unsigned properties = 0, failProperty = 0, publications = 0, stops = 0;
    std::mutex messageMutex;
    std::vector<UInt32> messages;   // to interested clients (MKBEventsRegister); each names the session keybag
    virtual IOReturn messageClients(UInt32 type, void *argument = nullptr, vm_size_t size = 0) {
        int32_t handle = 0;
        assert(argument && size == sizeof handle);
        memcpy(&handle, argument, sizeof handle);
        assert(handle == -3);
        std::lock_guard<std::mutex> guard(messageMutex);
        messages.push_back(type);
        return kIOReturnSuccess;
    }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return baseOK; }
    virtual void stop(IOService *) { ++stops; }
    bool setProperty(const char *, bool) { return ++properties != failProperty; }
    void registerService() { ++publications; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnUnsupported; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) { return kIOReturnUnsupported; }
};
// --- the credential manager: records the commands it gets, gives the passwords its contexts hold (kCmdContextGetData) and says which
// credentials they hold ---
struct AcmCall { std::string function; std::vector<uint8_t> command, context; };
class MockCredentialManager final : public IOService {
public:
    bool present = true;
    std::vector<AcmCall> calls;
    size_t failsAt = 0;   // the command, counted from 1, that is refused
    std::map<std::string, std::map<uint32_t, std::string>> contexts;   // by handle, the data by type
    IOReturn callPlatformFunction(const char *function, bool wait, void *in, void *out, void *outLength, void *context) override {
        const auto *command = static_cast<const IOMemoryDescriptor *>(in);
        const auto *reply = static_cast<const IOMemoryDescriptor *>(out);
        auto *replyBytes = static_cast<uint32_t *>(outLength);
        assert(wait && command->direction == kIODirectionOut && *replyBytes == (reply ? reply->length : 0));
        const auto *c = static_cast<const uint8_t *>(context);
        calls.push_back({function, {command->bytes, command->bytes + command->length}, {c, c + 32}});
        if (calls.size() == failsAt) return -6;
        if (command->bytes[4] == 4) {   // whether a context holds a credential of a type
            assert(reply && reply->direction == kIODirectionIn && command->length == 32 && reply->length >= 4);
            uint32_t type, purpose;
            memcpy(&type, command->bytes + 24, 4);
            memcpy(&purpose, command->bytes + 28, 4);
            assert(!purpose);
            const auto held = contexts.find(std::string((const char *)command->bytes + 8, 16));
            const uint32_t found = held != contexts.end() && held->second.count(type);
            memcpy(reply->memory, &found, 4);
            *replyBytes = 4;
            return kIOReturnSuccess;
        }
        if (command->bytes[4] != 0x29) { assert(!reply); return kIOReturnSuccess; }
        assert(reply && reply->direction == kIODirectionIn && command->length == 33);
        const auto held = contexts.find(std::string((const char *)command->bytes + 8, 16));
        if (held == contexts.end()) return -7;
        uint32_t type;
        memcpy(&type, command->bytes + 24, 4);
        const std::string data = held->second[type];
        if (data.size() > *replyBytes) return -3;
        memcpy(reply->memory, data.data(), data.size());
        *replyBytes = (uint32_t)data.size();   // absent data is a success without bytes
        return kIOReturnSuccess;
    }
};
inline MockCredentialManager gCredentialManager;
inline OSIterator *IOService::getMatchingServices(OSDictionary *matching) {
    ++gAllocated;
    auto *found = new OSIterator;
    if (matching->matches == "AppleCredentialManager" && gCredentialManager.present) found->next = &gCredentialManager;
    return found;
}

// --- com.apple.kec.corecrypto: this system's own libcorecrypto, which exports the same functions ---
extern "C" struct ccrng_state *ccrng(int *error);

// --- libkern's SHA-512 ---
constexpr size_t SHA512_DIGEST_LENGTH = CC_SHA512_DIGEST_LENGTH, SHA512_BLOCK_LENGTH = CC_SHA512_BLOCK_BYTES;
using SHA512_CTX = CC_SHA512_CTX;
inline void SHA512_Init(SHA512_CTX *ctx) { CC_SHA512_Init(ctx); }
inline void SHA512_Update(SHA512_CTX *ctx, const void *data, size_t n) { CC_SHA512_Update(ctx, data, (CC_LONG)n); }
inline void SHA512_Final(void *digest, SHA512_CTX *ctx) { CC_SHA512_Final(static_cast<unsigned char *>(digest), ctx); }

// --- the volume ---
struct MockFile { std::vector<uint8_t> bytes; uint32_t uid = 0, mode = 0600; bool directory = false; };
struct Volume {
    std::recursive_mutex mutex;
    std::map<std::string, MockFile> files;
    // A write stops after this many bytes and the caller never learns more: the power went.
    long writeStopsAfter = -1;
    bool syncFails = false, openFails = false;
    size_t entriesPerRead = 1000;
    int opened = 0;
};
inline Volume gVolume;
struct vfs_context { bool kernel; };
using vfs_context_t = vfs_context *;
struct vnode { std::string path; };
using vnode_t = vnode *;
using kauth_cred_t = void *;
using proc_t = void *;
inline bool gPlatformBinary = true;   // whether the calling process is part of the system
inline proc_t current_proc() { return &gPlatformBinary; }
inline int csproc_get_platform_binary(proc_t process) { return process == &gPlatformBinary && gPlatformBinary; }
using errno_t = int;
#define NULLVP nullptr
constexpr int FREAD = 1, FWRITE = 2, O_CREAT = 0x200, VNODE_LOOKUP_NOFOLLOW = 1, UIO_SYSSPACE = 2, IO_NOAUTH = 0x8000;
enum uio_rw { UIO_READ, UIO_WRITE };
#ifndef CAST_USER_ADDR_T
#define CAST_USER_ADDR_T(p) ((user_addr_t)(uintptr_t)(p))
#endif
inline vfs_context gKernelContext{true};
inline vfs_context_t vfs_context_kernel() { return &gKernelContext; }
inline vfs_context_t vfs_context_create(vfs_context_t) { return new vfs_context{false}; }
inline int vfs_context_rele(vfs_context_t ctx) { delete ctx; return 0; }
inline kauth_cred_t vfs_context_ucred(vfs_context_t) { return nullptr; }
inline proc_t vfs_context_proc(vfs_context_t) { return nullptr; }
struct audit_token_t { unsigned val[8]; };
inline int vfs_context_copy_audit_token(vfs_context_t, audit_token_t *token) { *token = {{gSessionUid}}; return 0; }
inline int vnode_open(const char *path, int mode, int permissions, int, vnode_t *out, vfs_context_t ctx) {
    std::lock_guard<std::recursive_mutex> guard(gVolume.mutex);
    if (!ctx->kernel || gVolume.openFails) return 1;
    if (!gVolume.files.count(path)) {
        if (!(mode & O_CREAT)) return 2;
        gVolume.files[path] = MockFile{{}, 0, (uint32_t)permissions, false};
    }
    ++gVolume.opened;
    *out = new vnode{path};
    return 0;
}
inline int vnode_close(vnode_t vp, int, vfs_context_t) {
    std::lock_guard<std::recursive_mutex> guard(gVolume.mutex);
    --gVolume.opened;
    delete vp;
    return 0;
}
inline bool vnode_isreg(vnode_t vp) { std::lock_guard<std::recursive_mutex> guard(gVolume.mutex); return !gVolume.files.at(vp->path).directory; }
inline bool vnode_isdir(vnode_t vp) { std::lock_guard<std::recursive_mutex> guard(gVolume.mutex); return gVolume.files.at(vp->path).directory; }
struct vnode_attr { uint32_t va_uid, va_mode; uint64_t va_data_size; };
#define VATTR_INIT(va) (*(va) = vnode_attr{})
#define VATTR_WANTED(va, field) ((void)(va))
#define VATTR_IS_SUPPORTED(va, field) ((void)(va), true)
inline int vnode_getattr(vnode_t vp, vnode_attr *va, vfs_context_t) {
    std::lock_guard<std::recursive_mutex> guard(gVolume.mutex);
    const MockFile &file = gVolume.files.at(vp->path);
    *va = {file.uid, file.mode, file.bytes.size()};
    return 0;
}
inline int VNOP_FSYNC(vnode_t, int wait, vfs_context_t) { assert(wait == 1); return gVolume.syncFails ? 5 : 0; }
inline int vn_rdwr(uio_rw direction, vnode_t vp, char *base, int length, off_t offset, int, int, kauth_cred_t, int *left, proc_t) {
    std::lock_guard<std::recursive_mutex> guard(gVolume.mutex);
    std::vector<uint8_t> &bytes = gVolume.files.at(vp->path).bytes;
    size_t n = (size_t)length, at = (size_t)offset;
    if (direction == UIO_WRITE) {
        if (gVolume.writeStopsAfter >= 0 && (size_t)gVolume.writeStopsAfter < n) n = (size_t)gVolume.writeStopsAfter;
        if (n && bytes.size() < at + n) bytes.resize(at + n);
        if (n) memcpy(bytes.data() + at, base, n);
    } else {
        if (at > bytes.size()) at = bytes.size();
        if (n > bytes.size() - at) n = bytes.size() - at;
        if (n) memcpy(base, bytes.data() + at, n);
    }
    *left = length - (int)n;
    return 0;
}
struct uio { off_t offset; char *base; size_t left; };
using uio_t = uio *;
inline uio_t uio_create(int, off_t offset, int, int) { return new uio{offset, nullptr, 0}; }
inline int uio_addiov(uio_t u, user_addr_t base, user_size_t n) { u->base = (char *)(uintptr_t)base; u->left = n; return 0; }
inline off_t uio_offset(uio_t u) { return u->offset; }
inline int64_t uio_resid(uio_t u) { return (int64_t)u->left; }
inline void uio_free(uio_t u) { delete u; }
// Entries as the kernel's struct dirent lays them out; the offset counts entries.
inline int VNOP_READDIR(vnode_t dir, uio_t u, int, int *eof, int *count, vfs_context_t) {
    std::lock_guard<std::recursive_mutex> guard(gVolume.mutex);
    std::vector<std::string> names;
    const std::string prefix = dir->path + "/";
    for (const auto &[path, file] : gVolume.files)
        if (!path.compare(0, prefix.size(), prefix) && path.find('/', prefix.size()) == std::string::npos) names.push_back(path.substr(prefix.size()));
    size_t index = (size_t)u->offset, written = 0;
    *count = 0;
    while (index < names.size() && written < gVolume.entriesPerRead) {
        const std::string &name = names[index];
        const size_t length = (8 + name.size() + 1 + 3) & ~(size_t)3;
        if (length > u->left) break;
        memset(u->base, 0, length);
        const uint16_t record = (uint16_t)length;
        memcpy(u->base + 4, &record, 2);
        u->base[7] = (char)name.size();
        memcpy(u->base + 8, name.data(), name.size());
        u->base += length;
        u->left -= length;
        ++index; ++written; ++*count;
    }
    u->offset = (off_t)index;
    *eof = index >= names.size();
    return 0;
}
