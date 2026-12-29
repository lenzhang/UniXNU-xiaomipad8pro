// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>

using IOReturn = int;
enum {
    kIOReturnSuccess, kIOReturnNotReady, kIOReturnExclusiveAccess, kIOReturnBusy, kIOReturnAborted,
    kIOReturnTimeout, kIOReturnNoMemory, kIOReturnNotFound, kIOReturnBadArgument, kIOReturnUnsupported, kIOReturnNoResources,
    kIOReturnNotWritable
};
enum IODirection : unsigned { kIODirectionNone = 0, kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3 };
enum { kIOMapAnywhere = 1 };
constexpr uint64_t PAGE_MASK = 16383;

struct Task {
    std::atomic<int> refs{1};
};
using task_t = Task *;
inline thread_local task_t taskInCall;
inline task_t current_task() { return taskInCall; }
inline void task_reference(task_t task) { ++task->refs; }
inline void task_deallocate(task_t task) { assert(--task->refs > 0); }

class OSObject {
public:
    std::atomic<int> refs{1};
    virtual ~OSObject() = default;
    void retain() { ++refs; }
    void release() { if (--refs == 0) delete this; }
};
#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (false)

class IOMemoryDescriptor;
class IOMemoryMap : public OSObject {
public:
    IOMemoryDescriptor *memory;
    uint64_t length;
    IOMemoryMap(IOMemoryDescriptor *, uint64_t);
    ~IOMemoryMap() override;
    unsigned long long getVirtualAddress() const { return 0x4000; }
    uint64_t getLength() const { return length; }
    IOMemoryDescriptor *getMemoryDescriptor() const { return memory; }
};
class IOMemoryDescriptor : public OSObject {
public:
    std::atomic<int> pins{0};
    std::atomic<int> maps{0};
    std::function<void()> beforeMap;
    bool rejectMap = false;
    // XNU's IOGeneralMemoryDescriptor::wireVirtual rule: a first prepare of kIODirectionOut marks the memory "prepared read only"
    // until its last complete; every later prepare that may write (kIODirectionNone: the memory's own direction; In; InOut) is
    // refused with kIOReturnNotWritable and the "IOMemoryDescriptor ... prepared read only" report. writable = false: memory that
    // cannot be wired for writing at all (an own-direction or In/InOut prepare fails while unwired).
    IODirection ownDirection = kIODirectionInOut;
    bool writable = true;
    bool readOnly = false;
    unsigned refusals = 0;
    unsigned mismatches = 0;
    unsigned preparesOut = 0, completesOut = 0;
    unsigned prepared[4] = {}, completed[4] = {};
    IODirection getDirection() const { return ownDirection; }
    IOReturn prepare(IODirection direction = kIODirectionNone)
    {
        const IODirection effective = direction == kIODirectionNone ? ownDirection : direction;
        if (!pins) {
            if (effective != kIODirectionOut && !writable)
                return kIOReturnNotWritable;
            readOnly = effective == kIODirectionOut;
        } else if (readOnly && effective != kIODirectionOut) {
            ++refusals;
            return kIOReturnNotWritable;
        }
        ++pins;
        ++prepared[unsigned(direction) & 3u];
        if (direction == kIODirectionOut)
            ++preparesOut;
        return kIOReturnSuccess;
    }
    void complete(IODirection direction = kIODirectionNone)
    {
        assert(pins > 0);
        const unsigned slot = unsigned(direction) & 3u;
        if (!prepared[slot])
            ++mismatches;
        else
            --prepared[slot];
        ++completed[slot];
        if (direction == kIODirectionOut)
            ++completesOut;
        if (--pins == 0)
            readOnly = false;
    }
    IOMemoryMap *createMappingInTask(task_t, uint64_t, int, uint64_t, uint64_t bytes)
    {
        ++maps;
        if (beforeMap) beforeMap();
        return rejectMap ? nullptr : new IOMemoryMap(this, bytes);
    }
};
inline IOMemoryMap::IOMemoryMap(IOMemoryDescriptor *descriptor, uint64_t bytes) : memory(descriptor), length(bytes)
{
    memory->retain();
}
inline IOMemoryMap::~IOMemoryMap() { memory->release(); }

class IOInterruptEventSource : public OSObject {
public:
    std::atomic<unsigned> interrupts{0};
    void interruptOccurred(void *, void *, int) { ++interrupts; }
};

class IOWorkLoop : public OSObject {
    std::mutex gate;
public:
    IOReturn runAction(IOReturn (*action)(OSObject *, void *, void *, void *, void *), OSObject *owner, void *arg)
    {
        const std::lock_guard lock(gate);
        return action(owner, arg, nullptr, nullptr, nullptr);
    }
};

struct IOLock {
    std::mutex mutex;
    std::condition_variable changed;
};
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *lock) { delete lock; }
inline void IOLockLock(IOLock *lock) { lock->mutex.lock(); }
inline void IOLockUnlock(IOLock *lock) { lock->mutex.unlock(); }
inline void IOLockWakeup(IOLock *lock, void *, bool) { lock->changed.notify_all(); }

using wait_result_t = int;
enum { THREAD_AWAKENED, THREAD_TIMED_OUT, THREAD_INTERRUPTED, THREAD_ABORTSAFE, THREAD_UNINT };
constexpr uint32_t kMillisecondScale = 1000000;
using Clock = std::chrono::steady_clock;
inline uint64_t mach_absolute_time()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
inline uint64_t mach_continuous_time() { return mach_absolute_time(); }
inline void clock_interval_to_deadline(uint32_t value, uint32_t scale, uint64_t *out)
{
    *out = mach_absolute_time() + uint64_t(value) * scale;
}
inline void nanoseconds_to_absolutetime(uint64_t value, uint64_t *out) { *out = value; }
inline void absolutetime_to_nanoseconds(uint64_t value, uint64_t *out) { *out = value; }
inline wait_result_t IOLockSleep(IOLock *lock, void *, unsigned)
{
    std::unique_lock guard(lock->mutex, std::adopt_lock);
    lock->changed.wait(guard);
    guard.release();
    return THREAD_AWAKENED;
}
inline wait_result_t IOLockSleepDeadline(IOLock *lock, void *, uint64_t deadline, unsigned)
{
    std::unique_lock guard(lock->mutex, std::adopt_lock);
    const auto at = Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(deadline)));
    const auto result = lock->changed.wait_until(guard, at);
    guard.release();
    return result == std::cv_status::timeout ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}

using kern_return_t = int;
struct kmod_info_t {};
constexpr int KERN_SUCCESS = 0;
constexpr int OID_AUTO = 0;
constexpr int CTLTYPE_STRING = 1, CTLFLAG_RD = 2, CTLFLAG_LOCKED = 4, CTLFLAG_OID2 = 8;
constexpr int SYSCTL_OID_VERSION = 1;
struct sysctl_req { std::string value; };
struct sysctl_oid {
    void *oid_parent;
    int oid_number, oid_kind;
    const char *oid_name;
    int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *);
    const char *oid_fmt, *oid_descr;
    int oid_version;
};
inline sysctl_oid *registeredOid;
inline void sysctl_register_oid(sysctl_oid *oid) { registeredOid = oid; }
inline void sysctl_unregister_oid(sysctl_oid *) { registeredOid = nullptr; }
inline int SYSCTL_OUT(sysctl_req *req, const char *buf, size_t size)
{
    req->value.assign(buf, size - 1);
    return 0;
}
#define SYSCTL_DECL(name) int sysctl_##name##_children
