/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// The host side of PianoFastrpcProcess.cpp: XNU's locks, sleeps and threads over the C++ library, and the DSP's buffers over
// host memory. Everything is real concurrency; the kernel's times run kSpeed times faster. What the kernel would not
// forgive is a broken rule here (procshim::rule), and procshim keeps count of what is still allocated.
#ifndef PIANO_FASTRPC_TEST_PROCESS_SHIM_H
#define PIANO_FASTRPC_TEST_PROCESS_SHIM_H
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <vector>
#include <sys/errno.h>
#include <sys/mman.h>
#include "../PianoFastrpcPool.h"
#include "../PianoFastrpcPlan.h"

namespace procshim {
using Clock = std::chrono::steady_clock;
constexpr unsigned kSpeed = 20;                      // 10 s of the kernel's are 500 ms here
inline std::atomic<unsigned> errors;
inline void rule(bool kept, const char *what) {if (!kept) {++errors; printf("process shim: %s\n", what);}}

// ---- the calling thread and its process ----
struct Task {std::atomic<bool> exiting{false};};
struct Thread {
    Task *task = nullptr;
    std::atomic<bool> aborted{false};
};
inline thread_local Thread ownThread;
inline thread_local Thread *current = &ownThread;    // a test's user thread points this at an object the test can abort
inline std::atomic<int> kernelThreads;
inline std::atomic<bool> refuseThreads;

// ---- memory ----
inline std::atomic<int64_t> objects;                 // live IOMalloc* allocations
inline std::atomic<int> failIn;                      // the n-th allocation from now fails, 0: none
inline std::atomic<bool> noMemory;                   // every allocation fails
inline bool fails() {
    if (noMemory) return true;
    int n = failIn.load();
    while (n > 0) if (failIn.compare_exchange_weak(n, n - 1)) return n == 1;
    return false;
}
// A thread that waits for this event gets the processor back only when the case lets it go (5 s at most: no case hangs).
inline std::atomic<const void *> lateEvent{nullptr};
inline std::atomic<bool> lateHeld{false};
struct Lock;
inline Lock *strict;                                 // the driver's one lock under which nothing may be sent, allocated or freed
inline thread_local std::set<Lock *> held;
inline void mayBlock(const char *what) {rule(!strict || !held.count(strict), what);}

struct Lock {
    std::mutex mutex;
    std::condition_variable changed;
    std::map<const void *, uint64_t> wakeups;        // by event
};
}  // namespace procshim

typedef procshim::Lock IOLock;
typedef uint64_t IOByteCount;
typedef uint32_t IOOptionBits;
typedef int wait_result_t, kern_return_t;
typedef procshim::Thread *thread_t;
typedef procshim::Task *proc_t;
enum {THREAD_UNINT, THREAD_INTERRUPTIBLE, THREAD_ABORTSAFE};
enum {THREAD_AWAKENED, THREAD_TIMED_OUT, THREAD_INTERRUPTED};
enum {KERN_SUCCESS, KERN_FAILURE = 5};
enum {kMillisecondScale = 1000000};

inline IOLock *IOLockAlloc() {return procshim::fails() ? nullptr : new IOLock;}
inline void IOLockFree(IOLock *lock) {delete lock;}
inline void IOLockLock(IOLock *lock) {
    procshim::rule(!procshim::held.count(lock), "a lock is taken twice");
    // The order is: a client's lock, then the driver's.
    procshim::rule(!procshim::strict || !procshim::held.count(procshim::strict), "a lock is taken under the innermost one");
    lock->mutex.lock();
    procshim::held.insert(lock);
}
inline void IOLockUnlock(IOLock *lock) {
    procshim::rule(procshim::held.erase(lock) == 1, "a lock is released that is not held");
    lock->mutex.unlock();
}
inline void IOLockWakeup(IOLock *lock, const void *event, bool) {
    procshim::rule(procshim::held.count(lock), "a wakeup without the lock");
    ++lock->wakeups[event];
    lock->changed.notify_all();
}
// deadline 0: none. An abort is looked for every millisecond, which is what an interruptible sleep amounts to.
inline int procshim_sleep(IOLock *lock, const void *event, uint64_t deadline, int interruptible) {
    using namespace procshim;
    rule(held.erase(lock) == 1, "a sleep without the lock");
    rule(held.empty() || interruptible == THREAD_UNINT || held.size() == 1, "sleeps with other locks held");
    std::unique_lock<std::mutex> guard(lock->mutex, std::adopt_lock);
    const uint64_t before = lock->wakeups[event];
    const auto end = Clock::time_point(std::chrono::nanoseconds(deadline));
    int result = THREAD_AWAKENED;
    for (;;) {
        if (lock->wakeups[event] != before) break;
        if (interruptible != THREAD_UNINT && current->aborted) {result = THREAD_INTERRUPTED; break;}
        const auto now = Clock::now();
        if (deadline && now >= end) {result = THREAD_TIMED_OUT; break;}
        auto until = now + (interruptible == THREAD_UNINT ? std::chrono::milliseconds(200) : std::chrono::milliseconds(1));
        if (deadline && end < until) until = end;
        lock->changed.wait_until(guard, until);
    }
    if (event == lateEvent) {
        guard.unlock();
        for (int ms = 0; lateHeld && ms < 5000; ++ms) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        guard.lock();
    }
    guard.release();
    held.insert(lock);
    return result;
}
inline thread_local std::atomic<bool> *observeSleep;
inline int IOLockSleep(IOLock *lock, const void *event, int interruptible) {
    if (observeSleep) *observeSleep = true;
    return procshim_sleep(lock, event, 0, interruptible);
}
inline int IOLockSleepDeadline(IOLock *lock, const void *event, uint64_t deadline, int interruptible) {
    return procshim_sleep(lock, event, deadline, interruptible);
}
inline uint64_t mach_absolute_time() {
    return (uint64_t)std::chrono::nanoseconds(procshim::Clock::now().time_since_epoch()).count();
}
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {*ns = t;}
inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline) {
    *deadline = mach_absolute_time() + (uint64_t)interval * scale / procshim::kSpeed;
}
inline void IOSleep(unsigned milliseconds) {
    procshim::mayBlock("sleeps under the innermost lock");
    std::this_thread::sleep_for(std::chrono::microseconds(milliseconds * 1000 / procshim::kSpeed));
}

inline thread_t current_thread() {return procshim::current;}
inline proc_t current_proc() {return procshim::current->task;}
inline bool thread_should_abort(thread_t thread) {return thread->aborted;}
inline bool proc_exiting(proc_t task) {return task && task->exiting;}
inline void thread_set_thread_name(thread_t, const char *) {}
inline void thread_deallocate(thread_t) {}
inline kern_return_t kernel_thread_start(void (*function)(void *, wait_result_t), void *context, thread_t *thread) {
    procshim::mayBlock("starts a thread under the innermost lock");
    if (procshim::refuseThreads || procshim::fails()) return KERN_FAILURE;
    ++procshim::kernelThreads;
    *thread = nullptr;
    std::thread([=] {function(context, 0); --procshim::kernelThreads;}).detach();
    return KERN_SUCCESS;
}

inline void *procshim_alloc(size_t bytes) {
    procshim::mayBlock("allocates under the innermost lock");
    if (procshim::fails()) return nullptr;
    ++procshim::objects;
    return calloc(1, bytes);
}
inline void procshim_free(void *memory) {
    procshim::mayBlock("frees under the innermost lock");
    if (memory) --procshim::objects;
    free(memory);
}
#define IOMallocType(type) procshim_alloc(sizeof(type))
#define IOFreeType(object, type) do {type *&erased = object; procshim_free(erased); erased = nullptr;} while (0)   // as XNU's
#define IOMallocData(bytes) procshim_alloc(bytes)
#define IOFreeData(memory, bytes) procshim_free(memory)
// The driver's barrier before a message is sent and after its answer: a case can hold the next one there.
inline thread_local unsigned barriers;
inline std::mutex barrierLock;
inline std::function<void()> atBarrier;
static inline void dmaBarrier() {
    ++barriers;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    std::function<void()> held;
    {std::lock_guard<std::mutex> guard(barrierLock); held.swap(atBarrier);}
    if (held) held();
}

// ---- the DSP's memory ----
using task_t = procshim::Task *;
using IODirection = unsigned;
using IOReturn = int;
enum {kIODirectionIn = 1, kIODirectionOut = 2, kIOReturnSuccess = 0, kIOReturnTimeout = -1};
namespace procshim {
inline std::atomic<int> userDescriptors, prepared;
inline std::atomic<uint64_t> readBytes, writtenBytes;
inline thread_local IODirection shortCopy, failPrepare;
inline thread_local std::function<void()> onPrepare;
}
class IOMemoryDescriptor {
    void *address = nullptr;
    IOByteCount length = 0;
    IODirection direction = 0;
    bool wired = false;
    std::atomic<int> references{1};
public:
    virtual ~IOMemoryDescriptor() {
        procshim::rule(!wired, "user pages left prepared");
        if (address) --procshim::userDescriptors;
    }
    static IOMemoryDescriptor *withAddressRange(uint64_t user, uint64_t bytes, IODirection dir, task_t task) {
        procshim::rule(task && task == procshim::current->task, "wrong user task");
        procshim::rule(procshim::held.empty(), "user access while locked");
        if (!user) return nullptr;
        auto *md = new IOMemoryDescriptor;
        md->address = reinterpret_cast<void *>(user);
        md->length = bytes;
        md->direction = dir;
        ++procshim::userDescriptors;
        return md;
    }
    IOReturn prepare(IODirection dir) {
        procshim::rule(dir == direction && !wired, "bad prepare");
        if (procshim::onPrepare) procshim::onPrepare();
        if (dir == procshim::failPrepare) return kIOReturnTimeout;
        ++procshim::prepared;
        wired = true;
        return 0;
    }
    void complete(IODirection dir) {
        procshim::rule(dir == direction && wired, "bad complete");
        --procshim::prepared;
        wired = false;
    }
    IOByteCount readBytes(IOByteCount off, void *slot, IOByteCount bytes) {
        procshim::rule(!off && length == bytes && wired && direction == kIODirectionOut, "bad read");
        bytes -= direction == procshim::shortCopy;
        memcpy(slot, address, bytes);
        procshim::readBytes += bytes;
        return bytes;
    }
    IOByteCount writeBytes(IOByteCount off, const void *slot, IOByteCount bytes) {
        procshim::rule(!off && length == bytes && wired && direction == kIODirectionIn, "bad write");
        bytes -= direction == procshim::shortCopy;
        memcpy(address, slot, bytes);
        procshim::writtenBytes += bytes;
        return bytes;
    }
    virtual uint8_t *pages() {return nullptr;}       // what a program sees that maps it
    void retain() {procshim::rule(references++ > 0, "a dead descriptor is retained");}
    void release() {
        procshim::mayBlock("releases memory under the innermost lock");
        const int left = --references;
        procshim::rule(left >= 0, "a descriptor is released too often");
        if (!left) delete this;
    }
};
class PfBufferMemory;
namespace procshim {
inline std::atomic<bool> largePages;                 // buffers of 2 MiB or more get 2 MiB pieces: a program maps a view of them
inline std::atomic<int> views;                       // live ones
// What the DSP can reach: every live buffer by its bank and address. The DSP's accesses hold this lock, so none sees
// half a free. Each compute-cb bank has its own 3.5 GiB space and address space, as the kernel's.
struct Memory {
    std::mutex mutex;
    std::array<std::map<uint64_t, PfBufferMemory *>, PF_CLIENTS> at;
    std::array<PfIova, PF_CLIENTS> spaces;
    uint64_t bytes = 0, high = 0;
    std::atomic<unsigned> noAddress{0};              // refusals for want of a run, PfDmaFacts' no_address
    std::atomic<unsigned> faults{0};                 // the DSP reached for memory that is not there
    std::atomic<bool> unconfirmed{false};            // the SMMU does not confirm the next unmap
};
inline Memory memory;
inline std::atomic<unsigned> banks{PF_CLIENTS};
inline int bankOfSid(uint32_t sid) {
    for (unsigned b = 0; b < PF_CLIENTS; ++b) if (pf_compute_cb(b)->reg == sid) return (int)b;
    return -1;
}
}  // namespace procshim
inline unsigned pf_dma_bank_count() {return procshim::banks;}
void pf_dma_unconfirmed();
namespace procshim {
inline std::atomic<int> readImports;                 // live ones: their pages are wired
inline std::mutex importLock;
inline std::function<void()> atImport;               // called while the next import is being wired
}
// A caller's range that the DSP may only read: what it sees is what the one clean at the import published.
class PfReadImport {
    std::atomic<int> references{1};
public:
    uint8_t *host = nullptr;
    std::vector<uint8_t> dram;
    static int make(task_t task, uint64_t address, uint64_t bytes, bool (*stop)(), PfReadImport **out) {
        procshim::rule(procshim::held.empty(), "wires an import with a lock held");
        if (!task || !address || (address & 0xfff) || !bytes || (bytes & 0xfff)) return EINVAL;
        std::function<void()> hook;
        {std::lock_guard<std::mutex> guard(procshim::importLock); hook.swap(procshim::atImport);}
        if (hook) hook();
        if (stop()) return EINTR;
        if (procshim::fails()) return ENOMEM;
        auto *import = new PfReadImport;
        import->host = reinterpret_cast<uint8_t *>(address);
        import->dram.assign(import->host, import->host + bytes);
        ++procshim::readImports;
        *out = import;
        return 0;
    }
    uint64_t bytes() const {return dram.size();}
    uint32_t largeBlocks() const {return 0;}
    uint32_t tablePages() const {return pf_iova_blocks(dram.size());}
    void retain() {procshim::rule(references++ > 0, "a dead import is retained");}
    void release() {
        procshim::mayBlock("unwires an import under the innermost lock");
        if (--references) return;
        // A close holds its client's lock. Two are a client's and its import set's, which every sibling needs.
        procshim::rule(procshim::held.size() < 2, "unwires an import under its set's lock");
        --procshim::readImports;
        delete this;
    }
};
class PfBufferMemory : public IOMemoryDescriptor {
    uint64_t size = 0;
    PfReadImport *source = nullptr;                  // a window of it
    uint64_t sourceOffset = 0;
    bool viewed = false;
    bool ownsHost = true;
    bool pieces = false;                             // host is from mmap(): zero, and paid for only where it is touched
    std::vector<uint8_t> dram;  // a non-coherent DSP sees only what cleanForDsp published
public:
    std::atomic<bool> holdInvalidate{false}, invalidating{false};
    std::atomic<unsigned> cleans{0}, invalidations{0};
    bool isImport() const {return !ownsHost;}
    const PfReadImport *shows() const {return source;}
    IOMemoryDescriptor *cpuView();
    uint8_t *pages() override {return host;}
    uint8_t *device() {return source ? source->dram.data() + sourceOffset : ownsHost ? host : dram.data();}
    void cleanForDsp() {
        if (ownsHost) return;
        procshim::mayBlock("clean under process lock");
        std::lock_guard<std::mutex> guard(procshim::memory.mutex);
        memcpy(device(), host, size);
        ++cleans;
    }
    void invalidateForCpu() {
        if (ownsHost) return;
        procshim::mayBlock("invalidate under process lock");
        invalidating = true;
        while (holdInvalidate) std::this_thread::yield();
        std::lock_guard<std::mutex> guard(procshim::memory.mutex);
        memcpy(host, device(), size);
        ++invalidations;
    }
    uint8_t *host = nullptr;
    uint64_t iova = 0;
    unsigned bank = 0;
    uint64_t bytes() const {return size;}
    uint64_t dsp() const {return pf_dsp_addr(pf_compute_cb(bank)->reg, iova);}
    void *getBytesNoCopy() {return viewed ? host : nullptr;}
    bool ordinary = false;                   // what the driver asked for
    static PfBufferMemory *make(uint64_t requested, bool kernelView = false, unsigned bank = 0, bool ordinary = false) {
        procshim::mayBlock("allocates DSP memory under the innermost lock");
        const uint64_t bytes = pf_dma_allocation_bytes(requested);
        if (!bytes || bank >= PF_CLIENTS || procshim::fails()) return nullptr;
        uint64_t iova;
        {
            std::lock_guard<std::mutex> guard(procshim::memory.mutex);
            iova = pf_iova_alloc(&procshim::memory.spaces[bank], bytes);
        }
        if (!iova) {++procshim::memory.noAddress; return nullptr;}
        auto *m = new PfBufferMemory;
        m->iova = iova;
        m->bank = bank;
        m->size = bytes;
        m->viewed = kernelView;
        m->ordinary = ordinary;
        m->pieces = procshim::largePages && !kernelView && !ordinary && bytes >= PF_IOVA_BLOCK;
        if (m->pieces) {
            void *const at = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (at == MAP_FAILED) abort();
            m->host = static_cast<uint8_t *>(at);
        } else {
            if (posix_memalign(reinterpret_cast<void **>(&m->host), 4096, bytes)) abort();
            memset(m->host, 0, bytes);
        }
        std::lock_guard<std::mutex> guard(procshim::memory.mutex);
        procshim::memory.at[bank][m->iova] = m;
        procshim::memory.bytes += bytes;
        if (procshim::memory.bytes > procshim::memory.high) procshim::memory.high = procshim::memory.bytes;
        return m;
    }
    // The caller's own pages, no copy: host points at the caller's page-aligned range.
    static PfBufferMemory *import(task_t task, uint64_t address, uint64_t bytes, unsigned bank = 0) {
        procshim::mayBlock("imports DSP memory under the innermost lock");
        if (!task || !address || (address & 0xfff) || !bytes || (bytes & 0xfff) || bank >= PF_CLIENTS ||
            procshim::fails()) return nullptr;
        const uint64_t size = pf_dma_allocation_bytes(bytes);
        uint64_t iova;
        {
            std::lock_guard<std::mutex> guard(procshim::memory.mutex);
            iova = pf_iova_alloc(&procshim::memory.spaces[bank], size);
        }
        if (!iova) {++procshim::memory.noAddress; return nullptr;}
        auto *m = new PfBufferMemory;
        m->iova = iova;
        m->bank = bank;
        m->size = size;
        m->viewed = false;
        m->ownsHost = false;
        m->host = reinterpret_cast<uint8_t *>(address);
        m->dram.resize(size);
        m->cleanForDsp();
        std::lock_guard<std::mutex> guard(procshim::memory.mutex);
        procshim::memory.at[bank][m->iova] = m;
        procshim::memory.bytes += size;
        if (procshim::memory.bytes > procshim::memory.high) procshim::memory.high = procshim::memory.bytes;
        return m;
    }
    static int window(PfReadImport *from, uint64_t offset, uint64_t bytes, unsigned bank, PfBufferMemory **out) {
        procshim::mayBlock("maps a window under the innermost lock");
        if (!bytes || ((offset | bytes) & 0xfff) || offset > from->bytes() || bytes > from->bytes() - offset) return EINVAL;
        if (procshim::fails()) return ENOMEM;
        std::lock_guard<std::mutex> guard(procshim::memory.mutex);
        const uint64_t iova = pf_iova_alloc(&procshim::memory.spaces[bank], bytes);
        if (!iova) {++procshim::memory.noAddress; return ENOSPC;}
        auto *m = new PfBufferMemory;
        from->retain();
        m->source = from;
        m->sourceOffset = offset;
        m->iova = iova;
        m->bank = bank;
        m->size = bytes;
        procshim::memory.at[bank][iova] = m;
        procshim::memory.bytes += bytes;
        *out = m;
        return 0;
    }
    ~PfBufferMemory() override {
        {
            std::lock_guard<std::mutex> guard(procshim::memory.mutex);
            procshim::memory.at[bank].erase(iova);
            pf_iova_free(&procshim::memory.spaces[bank], iova, size);
            procshim::memory.bytes -= size;
        }
        if (source) source->release();                  // after the addresses are gone
        else if (pieces) munmap(host, size);
        else if (ownsHost) free(host);
        if (procshim::memory.unconfirmed.exchange(false)) pf_dma_unconfirmed();
    }
};
// A descriptor over the pieces. As the kernel's, every call makes another, and it holds the buffer.
class PfBufferView : public IOMemoryDescriptor {
    PfBufferMemory *const buffer;
public:
    explicit PfBufferView(PfBufferMemory *of) : buffer(of) {of->retain(); ++procshim::views;}
    ~PfBufferView() override {--procshim::views; buffer->release();}
    uint8_t *pages() override {return buffer->host;}
};
inline IOMemoryDescriptor *PfBufferMemory::cpuView() {
    procshim::mayBlock("makes a view under the innermost lock");
    if (!pieces) {retain(); return this;}
    return procshim::fails() ? nullptr : new PfBufferView(this);
}
namespace procshim {inline std::atomic<unsigned> faultChecks{0};}
inline void pf_dma_check_fault() {++procshim::faultChecks;}

namespace procshim {
inline uint64_t memoryBytes() {
    std::lock_guard<std::mutex> guard(memory.mutex);
    return memory.bytes;
}
// One access of the DSP. False, and a fault, when a byte of it is not mapped.
template<class Copy> bool dspAccess(uint64_t address, uint64_t bytes, bool store, Copy copy) {
    if (!bytes) return true;
    const uint64_t iova = address & 0xffffffffu;
    const int bank = bankOfSid((uint32_t)(address >> 32));
    std::lock_guard<std::mutex> guard(memory.mutex);
    if (bank < 0) {++memory.faults; return false;}
    auto &at = memory.at[bank];
    auto it = at.upper_bound(iova);
    if (it == at.begin() || (--it, iova - it->first >= it->second->bytes()) ||
        bytes > it->second->bytes() - (iova - it->first) || (store && it->second->shows())) {
        ++memory.faults;
        return false;
    }
    copy(it->second->device() + (iova - it->first));
    return true;
}
inline bool dspRead(uint64_t address, void *to, uint64_t bytes) {
    return dspAccess(address, bytes, false, [&](uint8_t *host) {memcpy(to, host, bytes);});
}
inline bool dspWrite(uint64_t address, const void *from, uint64_t bytes) {
    return dspAccess(address, bytes, true, [&](uint8_t *host) {memcpy(host, from, bytes);});
}
}  // namespace procshim
#endif
